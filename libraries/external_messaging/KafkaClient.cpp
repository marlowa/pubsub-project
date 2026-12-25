// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <array>
#include <cstdint>
#include <memory>
#include <string>
#include <tuple>
#include <utility>

#include <fmt/format.h>
#include <librdkafka/rdkafka.h>

#include <external_messaging/KafkaDeleter.hpp>
#include <external_messaging/KafkaProperties.hpp>
#include <external_messaging/WakeUpDescriptor.hpp>

#include <external_messaging/KafkaClient.hpp>

namespace external_messaging {

namespace {

// Every topic has one partition (docs/pubsub/oar_external_stream.md, section 9).
constexpr int32_t only_partition = 0;

using ErrorText = std::array<char, 512>;

} // un-named namespace

KafkaClient::~KafkaClient() {
    if (reading_) {
        rd_kafka_consume_stop(topic_, only_partition);
    }
    if (topic_ != nullptr) {
        rd_kafka_topic_destroy(topic_);
    }
    rd_kafka_queue_io_event_enable(queue_.get(), -1, nullptr, 0);
    // librdkafka requires everything of the client's to be freed before the client is.
    queue_.reset();
    rd_kafka_destroy(client_);
}

KafkaClient::KafkaClient(rd_kafka_t* client, std::shared_ptr<WakeUpDescriptor> wake_up)
    : wake_up_(std::move(wake_up)), client_(client), queue_(rd_kafka_queue_get_main(client)) {
    rd_kafka_set_log_queue(client_, queue_.get());
    constexpr uint64_t one = 1;
    rd_kafka_queue_io_event_enable(queue_.get(), wake_up_->get(), &one, sizeof(one));
    // Something may have arrived before the line above, and librdkafka reports only what arrives in an empty queue.
    wake_up_->signal();
}

std::tuple<std::unique_ptr<KafkaClient>, std::string> KafkaClient::create(Role role, const KafkaProperties& properties,
                                                                          std::shared_ptr<WakeUpDescriptor> wake_up) {
    std::unique_ptr<rd_kafka_conf_t, KafkaDeleter> configuration(rd_kafka_conf_new());
    ErrorText error{};
    const auto set = [&configuration, &error](const std::string& name, const std::string& value) {
        return rd_kafka_conf_set(configuration.get(), name.c_str(), value.c_str(), error.data(), error.size()) == RD_KAFKA_CONF_OK;
    };
    for (const auto& [name, value] : properties) {
        if (!set(name, value)) {
            return {nullptr, fmt::format("librdkafka refused the property {}: {}", name, error.data())};
        }
    }
    // What librdkafka logs arrives on the queue with everything else, instead of being written to stderr.
    if (!set("log.queue", "true")) {
        return {nullptr, error.data()};
    }
    const int events = RD_KAFKA_EVENT_ERROR | RD_KAFKA_EVENT_LOG | RD_KAFKA_EVENT_STATS | (role == Role::Producer ? RD_KAFKA_EVENT_DR : RD_KAFKA_EVENT_FETCH);
    rd_kafka_conf_set_events(configuration.get(), events);

    rd_kafka_t* client = rd_kafka_new(role == Role::Producer ? RD_KAFKA_PRODUCER : RD_KAFKA_CONSUMER, configuration.get(), error.data(), error.size());
    if (client == nullptr) {
        return {nullptr, fmt::format("librdkafka could not make a client: {}", error.data())};
    }
    // The client has taken the configuration. release() returns the pointer just handed to librdkafka, which is not needed.
    configuration.release(); // NOLINT(bugprone-unused-return-value) -- librdkafka owns the configuration now
    return {std::unique_ptr<KafkaClient>(new KafkaClient(client, std::move(wake_up))), ""};
}

std::string KafkaClient::read_last_message(const std::string& topic) {
    topic_ = rd_kafka_topic_new(client_, topic.c_str(), nullptr);
    // The partition is named directly, and no position is saved, so Kafka is told of no consumer group and no permission for one
    // is needed.
    if (topic_ == nullptr || rd_kafka_consume_start_queue(topic_, only_partition, RD_KAFKA_OFFSET_TAIL(1), queue_.get()) != 0) {
        return rd_kafka_err2str(rd_kafka_last_error());
    }
    reading_ = true;
    // librdkafka does not say so when Kafka refuses to let a topic be read: it goes on asking. Kafka's answer to this is passed on.
    const char* name = topic.c_str();
    rd_kafka_TopicCollection_t* topics = rd_kafka_TopicCollection_of_topic_names(&name, 1);
    rd_kafka_DescribeTopics(client_, topics, nullptr, queue_.get());
    rd_kafka_TopicCollection_destroy(topics);
    return "";
}

std::string KafkaClient::watch(const std::string& topic) {
    topic_ = rd_kafka_topic_new(client_, topic.c_str(), nullptr);
    return topic_ == nullptr ? rd_kafka_err2str(rd_kafka_last_error()) : "";
}

void KafkaClient::discard_messages() {
    mark_broken();
    rd_kafka_purge(client_, RD_KAFKA_PURGE_F_QUEUE | RD_KAFKA_PURGE_F_INFLIGHT | RD_KAFKA_PURGE_F_NON_BLOCKING);
}

std::string KafkaClient::fatal_error() const {
    ErrorText error{};
    if (rd_kafka_fatal_error(client_, error.data(), error.size()) == RD_KAFKA_RESP_ERR_NO_ERROR) {
        return "";
    }
    return error.data();
}

} // namespaces

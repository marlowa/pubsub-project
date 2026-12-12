// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include "TopicReader.hpp"

#include <chrono>
#include <cstdint>
#include <memory>
#include <stdexcept>
#include <string>
#include <tuple>

#include <librdkafka/rdkafkacpp.h>

#include "KafkaConfiguration.hpp"
#include "TestSettings.hpp"

namespace kafka_client_test {

namespace {

constexpr int32_t only_partition = 0;

int64_t event_number(RdKafka::Message& message) {
    RdKafka::Headers* headers = message.headers();
    if (headers == nullptr) {
        throw std::runtime_error("an event has no headers");
    }
    const RdKafka::Headers::Header header = headers->get_last(sequence_number_header);
    if (header.err() != RdKafka::ERR_NO_ERROR) {
        throw std::runtime_error("an event has no sequence number");
    }
    return std::stoll(std::string(static_cast<const char*>(header.value()), header.value_size()));
}

} // un-named namespace

TopicReader::TopicReader(const TestSettings& settings) : settings_(settings) {}

std::unique_ptr<RdKafka::KafkaConsumer> TopicReader::make_consumer() const {
    const std::unique_ptr<RdKafka::Conf> configuration = make_kafka_configuration({{"bootstrap.servers", settings_.brokers},
                                                                                   {"group.id", "kafka_client_test"},
                                                                                   {"enable.auto.commit", "false"},
                                                                                   {"enable.partition.eof", "true"},
                                                                                   {"auto.offset.reset", "error"}});
    std::string error;
    std::unique_ptr<RdKafka::KafkaConsumer> consumer(RdKafka::KafkaConsumer::create(configuration.get(), error));
    if (consumer == nullptr) {
        throw std::runtime_error(error);
    }
    return consumer;
}

std::tuple<int64_t, std::string> TopicReader::last_stored_event(std::chrono::milliseconds limit) const {
    const auto deadline = std::chrono::steady_clock::now() + limit;
    const std::unique_ptr<RdKafka::KafkaConsumer> consumer = make_consumer();
    int64_t first_offset = 0;
    int64_t end_offset = 0;
    const RdKafka::ErrorCode answer =
        consumer->query_watermark_offsets(settings_.topic, only_partition, &first_offset, &end_offset, static_cast<int>(limit.count()));
    if (answer != RdKafka::ERR_NO_ERROR) {
        return {0, RdKafka::err2str(answer)};
    }
    if (first_offset == end_offset) {
        return {0, std::string()};
    }

    const std::unique_ptr<RdKafka::TopicPartition> position(RdKafka::TopicPartition::create(settings_.topic, only_partition, end_offset - 1));
    const RdKafka::ErrorCode assigned = consumer->assign({position.get()});
    if (assigned != RdKafka::ERR_NO_ERROR) {
        return {0, RdKafka::err2str(assigned)};
    }
    std::string reason = "Kafka did not send the last event in time";
    while (std::chrono::steady_clock::now() < deadline) {
        constexpr int wait_milliseconds = 100;
        const std::unique_ptr<RdKafka::Message> message(consumer->consume(wait_milliseconds));
        if (message->err() == RdKafka::ERR_NO_ERROR) {
            return {event_number(*message), std::string()};
        }
        if (message->err() != RdKafka::ERR__TIMED_OUT) {
            reason = message->errstr();
        }
    }
    return {0, reason};
}

std::tuple<TopicReader::Contents, std::string> TopicReader::read_whole_topic() const {
    Contents contents;
    const std::unique_ptr<RdKafka::KafkaConsumer> consumer = make_consumer();
    const std::unique_ptr<RdKafka::TopicPartition> beginning(
        RdKafka::TopicPartition::create(settings_.topic, only_partition, RdKafka::Topic::OFFSET_BEGINNING));
    const RdKafka::ErrorCode assigned = consumer->assign({beginning.get()});
    if (assigned != RdKafka::ERR_NO_ERROR) {
        return {contents, RdKafka::err2str(assigned)};
    }

    int64_t highest = 0;
    while (true) {
        constexpr int wait_milliseconds = 20'000;
        const std::unique_ptr<RdKafka::Message> message(consumer->consume(wait_milliseconds));
        if (message->err() == RdKafka::ERR__PARTITION_EOF) {
            break;
        }
        if (message->err() != RdKafka::ERR_NO_ERROR) {
            return {contents, message->errstr()};
        }
        ++contents.stored;
        const int64_t number = event_number(*message);
        if (number <= highest) {
            ++contents.repeats;
            continue;
        }
        if (number != highest + 1) {
            ++contents.gaps;
            contents.lost += number - highest - 1;
        }
        highest = number;
    }
    contents.lost += settings_.count - highest;
    return {contents, std::string()};
}

} // namespaces

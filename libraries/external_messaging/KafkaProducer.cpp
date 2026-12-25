// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <sys/types.h>
#include <tuple>
#include <utility>
#include <vector>

#include <fmt/format.h>
#include <librdkafka/rdkafka.h>

#include <external_messaging/KafkaProducer.hpp>

#include <external_messaging/BorrowedAffinity.hpp>
#include <external_messaging/ExternalMessage.hpp>
#include <external_messaging/KafkaClient.hpp>
#include <external_messaging/KafkaConnectionConfiguration.hpp>
#include <external_messaging/KafkaDeleter.hpp>
#include <external_messaging/KafkaMessagePosition.hpp>
#include <external_messaging/KafkaProperties.hpp>
#include <external_messaging/KafkaReportThread.hpp>
#include <external_messaging/KafkaRequest.hpp>
#include <external_messaging/ProducerReportSender.hpp>
#include <external_messaging/PublishOutcome.hpp>
#include <external_messaging/RegisteredSchema.hpp>
#include <pubsub_itc_fw/PreconditionAssertion.hpp>

namespace external_messaging {

namespace {

// What the schema registries' own serializers put in front of a payload: a byte of 0, and then the number the registry gave to the
// schema, with its most significant byte first (docs/pubsub/oar_external_stream.md, section 8.2).
constexpr size_t schema_prefix_size = 5;

void write_schema_prefix(int32_t registry_id, std::vector<uint8_t>& buffer) {
    const auto id = static_cast<uint32_t>(registry_id);
    buffer.push_back(0);
    for (const int shift : {24, 16, 8, 0}) {
        buffer.push_back(static_cast<uint8_t>(id >> shift));
    }
}

} // un-named namespace

KafkaProducer::~KafkaProducer() {
    let_go_of_client();
}

KafkaProducer::KafkaProducer(KafkaConnectionConfiguration connection, KafkaProperties producer_properties, KafkaProperties watching_properties,
                             std::shared_ptr<KafkaReportThread> report_thread, ProducerReportSender sender, std::string producer_identity)
    : connection_(std::move(connection))
    , producer_properties_(std::move(producer_properties))
    , watching_properties_(std::move(watching_properties))
    , report_thread_(std::move(report_thread))
    , sender_(sender)
    , producer_identity_(std::move(producer_identity)) {}

void KafkaProducer::let_go_of_client() {
    if (publishing_ && client_ != nullptr) {
        client_->discard_messages();
    }
}

void KafkaProducer::make_client() {
    std::unique_ptr<KafkaClient> client;
    {
        const BorrowedAffinity background_cores(report_thread_->get_pthread_id());
        std::tie(client, no_client_reason_) = publishing_ ? KafkaClient::create(KafkaClient::Role::Producer, producer_properties_, report_thread_->wake_up())
                                                          : KafkaClient::create(KafkaClient::Role::Reader, watching_properties_, report_thread_->wake_up());
    }
    // The report thread holds the old client too, until it takes the request made below, so the old client is never destroyed here.
    client_ = std::move(client);
    messages_accepted_ = 0;
}

void KafkaProducer::collect_from_client() {
    auto request = std::make_unique<KafkaRequest>();
    request->kind = KafkaRequest::Kind::CollectReports;
    request->producer_number = producer_number_;
    request->client = client_;
    request->sender = std::make_unique<ProducerReportSender>(sender_);
    report_thread_->ask(std::move(request));
}

std::tuple<PublishOutcome, std::string> KafkaProducer::publish(const ExternalMessage& message) {
    if (!publishing_) {
        throw pubsub_itc_fw::PreconditionAssertion("KafkaProducer: a message was given to it when no producer had been started", __FILE__, __LINE__);
    }
    if (client_ == nullptr) {
        return {PublishOutcome::ProducerBroken, no_client_reason_};
    }
    if (client_->is_broken()) {
        return {PublishOutcome::ProducerBroken, "an earlier message failed, and the producer has not been started again"};
    }
    payload_buffer_.clear();
    payload_buffer_.reserve(schema_prefix_size + message.payload_size);
    write_schema_prefix(registry_id_of(message.schema_name, message.schema_version), payload_buffer_);
    payload_buffer_.insert(payload_buffer_.end(), message.payload, message.payload + message.payload_size);

    const std::string topic = full_name(message.topic);
    const fmt::format_int trading_day(message.trading_day);
    const fmt::format_int seq_no(message.seq_no);
    // The header functions take lengths as ssize_t, and -1 for a name that ends with a zero byte.
    std::unique_ptr<rd_kafka_headers_t, KafkaDeleter> headers(rd_kafka_headers_new(3));
    rd_kafka_header_add(headers.get(), KafkaMessagePosition::trading_day_header, -1, trading_day.data(), static_cast<ssize_t>(trading_day.size()));
    rd_kafka_header_add(headers.get(), KafkaMessagePosition::seq_no_header, -1, seq_no.data(), static_cast<ssize_t>(seq_no.size()));
    rd_kafka_header_add(headers.get(), KafkaMessagePosition::producer_identity_header, -1, producer_identity_.data(),
                        static_cast<ssize_t>(producer_identity_.size()));

    std::array<rd_kafka_vu_t, 6> arguments{};
    arguments[0].vtype = RD_KAFKA_VTYPE_TOPIC;
    arguments[0].u.cstr = topic.c_str();
    arguments[1].vtype = RD_KAFKA_VTYPE_MSGFLAGS;
    arguments[1].u.i = RD_KAFKA_MSG_F_COPY;
    arguments[2].vtype = RD_KAFKA_VTYPE_KEY;
    // librdkafka copies the key and does not change it.
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-const-cast) -- the pointer librdkafka takes is not const
    arguments[2].u.mem.ptr = const_cast<char*>(message.key.data());
    arguments[2].u.mem.size = message.key.size();
    arguments[3].vtype = RD_KAFKA_VTYPE_VALUE;
    arguments[3].u.mem.ptr = payload_buffer_.data();
    arguments[3].u.mem.size = payload_buffer_.size();
    arguments[4].vtype = RD_KAFKA_VTYPE_HEADERS;
    arguments[4].u.headers = headers.get();
    arguments[5].vtype = RD_KAFKA_VTYPE_OPAQUE;
    // librdkafka hands this pointer back with the delivery report; it carries the message's number, not an address.
    arguments[5].u.ptr = reinterpret_cast<void*>(static_cast<intptr_t>(messages_accepted_ + 1)); // NOLINT(performance-no-int-to-ptr)

    const std::unique_ptr<rd_kafka_error_t, KafkaDeleter> error(rd_kafka_produceva(client_->get(), arguments.data(), arguments.size()));
    if (error != nullptr) {
        return outcome_of(rd_kafka_error_code(error.get()), rd_kafka_error_string(error.get()));
    }
    // librdkafka has taken the headers. release() returns the pointer just handed to librdkafka, which is not needed.
    headers.release(); // NOLINT(bugprone-unused-return-value) -- librdkafka owns the headers now
    ++messages_accepted_;
    return {PublishOutcome::Accepted, ""};
}

std::tuple<PublishOutcome, std::string> KafkaProducer::outcome_of(rd_kafka_resp_err_t error, const std::string& description) const {
    switch (error) {
        case RD_KAFKA_RESP_ERR__QUEUE_FULL:
            return {PublishOutcome::QueueFull, description};
        case RD_KAFKA_RESP_ERR_MSG_SIZE_TOO_LARGE:
            return {PublishOutcome::TooLarge, description};
        case RD_KAFKA_RESP_ERR__UNKNOWN_TOPIC:
        case RD_KAFKA_RESP_ERR__UNKNOWN_PARTITION:
            return {PublishOutcome::UnknownTopic, description};
        default:
            break;
    }
    const std::string fatal_error = client_->fatal_error();
    return {PublishOutcome::ProducerBroken, fatal_error.empty() ? description : fatal_error};
}

void KafkaProducer::request_last_stored_event(DeclaredTopic topic) {
    if (client_ == nullptr) {
        make_client();
        collect_from_client();
    }
    auto request = std::make_unique<KafkaRequest>();
    request->kind = KafkaRequest::Kind::FindLastStoredEvent;
    request->producer_number = producer_number_;
    request->topic = full_name(topic);
    request->problem = no_client_reason_;
    report_thread_->ask(std::move(request));
}

int64_t KafkaProducer::start_producer() {
    let_go_of_client();
    publishing_ = true;
    ++producer_number_;
    make_client();
    collect_from_client();
    return producer_number_;
}

int64_t KafkaProducer::only_read(DeclaredTopic topic) {
    let_go_of_client();
    publishing_ = false;
    ++producer_number_;
    make_client();
    if (client_ != nullptr) {
        no_client_reason_ = client_->watch(full_name(topic));
    }
    collect_from_client();
    return producer_number_;
}

std::string KafkaProducer::full_name(DeclaredTopic topic) const {
    return fmt::format("{}{}", connection_.topic_prefix, topic.name());
}

int32_t KafkaProducer::registry_id_of(std::string_view schema_name, int32_t schema_version) const {
    const auto schema = std::find_if(connection_.schemas.begin(), connection_.schemas.end(), [schema_name, schema_version](const RegisteredSchema& registered) {
        return registered.message_type == schema_name && registered.version == schema_version;
    });
    if (schema == connection_.schemas.end()) {
        // The configuration loader has checked that every schema the program writes is there.
        throw pubsub_itc_fw::PreconditionAssertion(fmt::format("KafkaProducer: no registry number for version {} of {}", schema_version, schema_name), __FILE__,
                                                   __LINE__);
    }
    return schema->registry_id;
}

} // namespaces

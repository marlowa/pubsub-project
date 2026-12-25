// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <cstddef>
#include <cstdint>
#include <memory>
#include <tuple>
#include <utility>
#include <vector>

#include <fmt/format.h>
#include <librdkafka/rdkafka.h>

#include <external_messaging/KafkaReportThread.hpp>

#include <external_messaging/KafkaClient.hpp>
#include <external_messaging/KafkaMessagePosition.hpp>
#include <external_messaging/KafkaProperties.hpp>
#include <external_messaging/KafkaRequest.hpp>
#include <external_messaging/KafkaStatistics.hpp>
#include <external_messaging/KafkaWakeUpHandler.hpp>
#include <external_messaging/ProducerReport.hpp>
#include <external_messaging/WakeUpDescriptor.hpp>
#include <pubsub_itc_fw/AllocatorConfiguration.hpp>
#include <pubsub_itc_fw/ApplicationThread.hpp>
#include <pubsub_itc_fw/ApplicationThreadConfiguration.hpp>
#include <pubsub_itc_fw/EventMessage.hpp>
#include <pubsub_itc_fw/FwLogLevel.hpp>
#include <pubsub_itc_fw/LoggingMacros.hpp>
#include <pubsub_itc_fw/QueueConfiguration.hpp>
#include <pubsub_itc_fw/QuillLogger.hpp>
#include <pubsub_itc_fw/Reactor.hpp>
#include <pubsub_itc_fw/ThreadID.hpp>
#include <pubsub_itc_fw/TimerID.hpp>
#include <pubsub_itc_fw/TimerType.hpp>

namespace external_messaging {

namespace {

using pubsub_itc_fw::FwLogLevel;

// In case a wake-up is ever missed, and to notice that looking for the last event has taken too long.
constexpr auto collect_interval = std::chrono::milliseconds{100};

pubsub_itc_fw::QueueConfiguration make_queue_config() {
    pubsub_itc_fw::QueueConfiguration configuration{};
    configuration.low_watermark = 1;
    configuration.high_watermark = 64;
    return configuration;
}

pubsub_itc_fw::AllocatorConfiguration make_allocator_config(pubsub_itc_fw::QuillLogger& logger) {
    pubsub_itc_fw::AllocatorConfiguration configuration{};
    configuration.pool_name = "KafkaReportPool";
    configuration.objects_per_pool = 1024;
    configuration.initial_pools = 1;
    configuration.handler_for_pool_exhausted = [&logger](void* /*context*/, int objects_per_pool) {
        PUBSUB_LOG(logger, FwLogLevel::Error, "KafkaReportPool exhausted: chaining new pool slab ({} objects)", objects_per_pool);
    };
    return configuration;
}

pubsub_itc_fw::ApplicationThreadConfiguration make_thread_config() {
    pubsub_itc_fw::ApplicationThreadConfiguration configuration;
    configuration.stays_on_background_cores = true;
    return configuration;
}

// Whether trying again cannot help until somebody changes something in Kafka, so that there is no reason to wait longer.
bool is_answer(rd_kafka_resp_err_t error) {
    switch (error) {
        case RD_KAFKA_RESP_ERR__UNKNOWN_TOPIC:
        case RD_KAFKA_RESP_ERR__UNKNOWN_PARTITION:
        case RD_KAFKA_RESP_ERR_UNKNOWN_TOPIC_OR_PART:
        case RD_KAFKA_RESP_ERR_TOPIC_AUTHORIZATION_FAILED:
        case RD_KAFKA_RESP_ERR__AUTHENTICATION:
            return true;
        default:
            return false;
    }
}

} // un-named namespace

std::shared_ptr<KafkaReportThread> KafkaReportThread::add_to(pubsub_itc_fw::QuillLogger& logger, pubsub_itc_fw::Reactor& reactor,
                                                             pubsub_itc_fw::ThreadID thread_id, KafkaProperties reader_properties) {
    auto wake_up = std::make_shared<WakeUpDescriptor>();
    auto thread = ApplicationThread::create<KafkaReportThread>(logger, reactor, thread_id, std::move(reader_properties), wake_up);
    reactor.register_thread(thread);
    reactor.register_handler(std::make_unique<KafkaWakeUpHandler>(reactor, thread_id, std::move(wake_up)));
    return thread;
}

KafkaReportThread::KafkaReportThread(ConstructorToken token, pubsub_itc_fw::QuillLogger& logger, pubsub_itc_fw::Reactor& reactor,
                                     pubsub_itc_fw::ThreadID thread_id, KafkaProperties reader_properties, std::shared_ptr<WakeUpDescriptor> wake_up)
    : ApplicationThread(token, logger, reactor, "KafkaReportThread", thread_id, make_queue_config(), make_allocator_config(logger), make_thread_config())
    , reader_properties_(std::move(reader_properties))
    , wake_up_(std::move(wake_up)) {
    // One report thread serves every producer a process makes, so the gauge is registered once.
    machines_connected_gauge_ = get_reactor().metrics().register_gauge(
        "kafka_report_thread", "external_messaging_machines_connected",
        "How many of the Kafka cluster's machines the client is connected to. librdkafka connects only to the machines it has work for, "
        "so with one partition the normal figure is 1");
}

void KafkaReportThread::ask(std::unique_ptr<KafkaRequest> request) {
    requests_.add(std::move(request));
    wake_up_->signal();
}

void KafkaReportThread::on_app_ready_event() {
    start_timer(create_timer(pubsub_itc_fw::TimerType(pubsub_itc_fw::TimerType::Recurring)), collect_interval);
}

void KafkaReportThread::on_termination_event([[maybe_unused]] const std::string& reason) {
    reader_.reset();
    client_.reset();
}

// The only message this thread is sent is the one that says there is something to collect.
void KafkaReportThread::on_itc_message([[maybe_unused]] const pubsub_itc_fw::EventMessage& message) {
    collect();
}

void KafkaReportThread::on_timer_event([[maybe_unused]] pubsub_itc_fw::TimerID id) {
    collect();
}

void KafkaReportThread::collect() {
    take_requests();
    if (client_ != nullptr) {
        while (const KafkaClient::Event event = client_->next_event()) {
            on_client_event(*event);
        }
    }
    while (reader_ != nullptr && !last_event_reported_) {
        const KafkaClient::Event event = reader_->next_event();
        if (event == nullptr) {
            break;
        }
        on_reader_event(*event);
    }
    if (reader_ != nullptr && !last_event_reported_ && Clock::now() > give_up_reading_at_) {
        report_last_event_unknown(
            fmt::format("Kafka did not answer within {} seconds{}{}", last_event_time_limit.count(), reader_error_.empty() ? "" : ": ", reader_error_));
    }
    if (last_event_reported_) {
        // Not before this, because the event that held the answer belongs to the reader, and has to be freed first.
        reader_.reset();
    }
}

void KafkaReportThread::take_requests() {
    for (const std::unique_ptr<KafkaRequest>& request : requests_.take_all()) {
        switch (request->kind) {
            case KafkaRequest::Kind::CollectReports:
                collect_from(*request);
                break;
            case KafkaRequest::Kind::FindLastStoredEvent:
                look_for_last_event(*request);
                break;
        }
    }
}

void KafkaReportThread::collect_from(KafkaRequest& request) {
    reader_.reset();
    client_ = std::move(request.client);
    sender_ = std::move(request.sender);
    producer_number_ = request.producer_number;
    messages_confirmed_ = 0;
    connection_reported_ = ConnectionReported::Nothing;
    last_error_.clear();
}

void KafkaReportThread::look_for_last_event(const KafkaRequest& request) {
    reader_.reset();
    reader_error_.clear();
    last_event_reported_ = false;
    topic_being_read_ = request.topic;
    if (!request.problem.empty()) {
        report_last_event_unknown(request.problem);
        return;
    }
    auto [reader, problem] = KafkaClient::create(KafkaClient::Role::Reader, reader_properties_, wake_up_);
    if (reader != nullptr) {
        problem = reader->read_last_message(topic_being_read_);
    }
    if (!problem.empty()) {
        report_last_event_unknown(problem);
        return;
    }
    reader_ = std::move(reader);
    give_up_reading_at_ = Clock::now() + last_event_time_limit;
}

void KafkaReportThread::on_client_event(rd_kafka_event_t& event) {
    switch (rd_kafka_event_type(&event)) {
        case RD_KAFKA_EVENT_DR:
            on_delivery_reports(event);
            break;
        case RD_KAFKA_EVENT_STATS:
            on_statistics(rd_kafka_event_stats(&event));
            break;
        case RD_KAFKA_EVENT_ERROR:
            last_error_ = rd_kafka_event_error_string(&event);
            PUBSUB_LOG(get_logger(), FwLogLevel::Info, "KafkaReportThread: librdkafka says: {}", last_error_);
            break;
        case RD_KAFKA_EVENT_LOG:
            log_from_kafka(event);
            break;
        default:
            break;
    }
}

void KafkaReportThread::on_delivery_reports(rd_kafka_event_t& event) {
    if (client_->is_broken()) {
        // The producer has been replaced, or a message has failed. Nothing more is to be believed of it.
        return;
    }
    std::vector<const rd_kafka_message_t*> messages(rd_kafka_event_message_count(&event));
    messages.resize(rd_kafka_event_message_array(&event, messages.data(), messages.size()));
    const rd_kafka_message_t* last_stored = nullptr;
    const rd_kafka_message_t* not_stored = nullptr;
    for (const rd_kafka_message_t* message : messages) {
        // The producer numbers its messages from 1 in the order they were given to it. One confirmation covers every message before
        // it, so a confirmation out of order cannot be passed on.
        const auto number = static_cast<int64_t>(reinterpret_cast<intptr_t>(message->_private));
        if (message->err != RD_KAFKA_RESP_ERR_NO_ERROR || number != messages_confirmed_ + 1) {
            not_stored = message;
            break;
        }
        ++messages_confirmed_;
        last_stored = message;
    }
    if (last_stored != nullptr) {
        std::unique_ptr<ProducerReport> report = make_report(ProducerReport::Kind::ConfirmedThrough);
        // The producer wrote the headers itself, so they can be read.
        const KafkaMessagePosition position = std::get<0>(KafkaMessagePosition::read_from(*last_stored));
        report->trading_day = position.trading_day;
        report->seq_no = position.seq_no;
        report->messages_confirmed = messages_confirmed_;
        sender_->send(std::move(report));
    }
    if (not_stored != nullptr) {
        on_not_stored(*not_stored);
    }
}

void KafkaReportThread::on_not_stored(const rd_kafka_message_t& message) {
    client_->mark_broken();
    std::unique_ptr<ProducerReport> report = make_report(ProducerReport::Kind::Failed);
    const KafkaMessagePosition position = std::get<0>(KafkaMessagePosition::read_from(message));
    report->trading_day = position.trading_day;
    report->seq_no = position.seq_no;
    const std::string fatal_error = client_->fatal_error();
    if (message.err == RD_KAFKA_RESP_ERR_NO_ERROR) {
        report->reason = "Kafka confirmed messages out of order, which it does when a topic has more than one partition";
    } else {
        // Not rd_kafka_message_errstr(), which gives the payload as the text of the error whenever there is a payload, and every payload
        // starts with a byte of 0, which ends the text before it starts.
        report->reason = fmt::format("{}{}{}", rd_kafka_err2str(message.err), fatal_error.empty() ? "" : "; ", fatal_error);
    }
    sender_->send(std::move(report));
}

void KafkaReportThread::on_statistics(const std::string& statistics) {
    machines_connected_gauge_.set(static_cast<double>(count_machines_connected(statistics)));
    // The statistics are JSON, written by librdkafka with no spaces. Only a broker has a state of "UP".
    const bool connected = statistics.find(R"("state":"UP")") != std::string::npos;
    if (connected && connection_reported_ != ConnectionReported::Connected) {
        connection_reported_ = ConnectionReported::Connected;
        last_error_.clear();
        sender_->send(make_report(ProducerReport::Kind::Connected));
    } else if (!connected && connection_reported_ != ConnectionReported::Disconnected && !last_error_.empty()) {
        connection_reported_ = ConnectionReported::Disconnected;
        std::unique_ptr<ProducerReport> report = make_report(ProducerReport::Kind::Disconnected);
        report->reason = last_error_;
        sender_->send(std::move(report));
    }
}

void KafkaReportThread::on_reader_event(rd_kafka_event_t& event) {
    switch (rd_kafka_event_type(&event)) {
        case RD_KAFKA_EVENT_FETCH: {
            const rd_kafka_message_t* message = rd_kafka_event_message_next(&event);
            if (message == nullptr) {
                break;
            }
            if (message->err != RD_KAFKA_RESP_ERR_NO_ERROR) {
                on_reader_error(message->err, rd_kafka_message_errstr(message));
            } else {
                on_last_message(*message);
            }
            break;
        }
        case RD_KAFKA_EVENT_DESCRIBETOPICS_RESULT:
            on_topic_described(event);
            break;
        case RD_KAFKA_EVENT_ERROR:
            on_reader_error(rd_kafka_event_error(&event), rd_kafka_event_error_string(&event));
            break;
        case RD_KAFKA_EVENT_LOG:
            log_from_kafka(event);
            break;
        default:
            break;
    }
}

void KafkaReportThread::on_reader_error(rd_kafka_resp_err_t error, const std::string& description) {
    if (error == RD_KAFKA_RESP_ERR__PARTITION_EOF) {
        // The end arrived before any message, so there is none.
        finish_looking(make_report(ProducerReport::Kind::NoEventStored));
        return;
    }
    reader_error_ = description;
    if (is_answer(error)) {
        report_last_event_unknown(description);
    }
}

void KafkaReportThread::on_topic_described(rd_kafka_event_t& event) {
    if (rd_kafka_event_error(&event) != RD_KAFKA_RESP_ERR_NO_ERROR) {
        // Kafka could not be asked, so nothing is known about the topic.
        reader_error_ = rd_kafka_event_error_string(&event);
        return;
    }
    size_t count = 0;
    const rd_kafka_TopicDescription_t** descriptions = rd_kafka_DescribeTopics_result_topics(rd_kafka_event_DescribeTopics_result(&event), &count);
    for (size_t index = 0; index < count; ++index) {
        const rd_kafka_error_t* error = rd_kafka_TopicDescription_error(descriptions[index]);
        const rd_kafka_resp_err_t code = rd_kafka_error_code(error);
        if (code == RD_KAFKA_RESP_ERR_TOPIC_AUTHORIZATION_FAILED) {
            on_reader_error(code, fmt::format("{} (Kafka says this too of a topic that does not exist, to a user with no permission for it)",
                                              rd_kafka_error_string(error)));
        } else if (code != RD_KAFKA_RESP_ERR_NO_ERROR) {
            on_reader_error(code, rd_kafka_error_string(error));
        }
    }
}

void KafkaReportThread::on_last_message(const rd_kafka_message_t& message) {
    const auto [position, problem] = KafkaMessagePosition::read_from(message);
    if (!problem.empty()) {
        report_last_event_unknown(fmt::format("the last message on the topic is not one of this program's: {}", problem));
        return;
    }
    std::unique_ptr<ProducerReport> report = make_report(ProducerReport::Kind::LastStoredEvent);
    report->trading_day = position.trading_day;
    report->seq_no = position.seq_no;
    finish_looking(std::move(report));
}

void KafkaReportThread::finish_looking(std::unique_ptr<ProducerReport> answer) {
    sender_->send(std::move(answer));
    last_event_reported_ = true;
}

void KafkaReportThread::report_last_event_unknown(const std::string& reason) {
    std::unique_ptr<ProducerReport> report = make_report(ProducerReport::Kind::LastStoredEventUnknown);
    report->reason = fmt::format("topic {}: {}", topic_being_read_, reason);
    finish_looking(std::move(report));
}

void KafkaReportThread::log_from_kafka(rd_kafka_event_t& event) {
    const char* facility = nullptr;
    const char* text = nullptr;
    int syslog_level = 0;
    if (rd_kafka_event_log(&event, &facility, &text, &syslog_level) != 0) {
        return;
    }
    // Whether Kafka can be reached is reported to the thread that publishes, which says so at the right level. librdkafka repeats
    // the details at every attempt to connect.
    constexpr int syslog_debug = 7;
    if (syslog_level >= syslog_debug) {
        PUBSUB_LOG(get_logger(), FwLogLevel::Debug, "librdkafka: {}: {}", facility, text);
    } else {
        PUBSUB_LOG(get_logger(), FwLogLevel::Info, "librdkafka: {}: {}", facility, text);
    }
}

std::unique_ptr<ProducerReport> KafkaReportThread::make_report(ProducerReport::Kind kind) const {
    auto report = std::make_unique<ProducerReport>();
    report->kind = kind;
    report->producer_number = producer_number_;
    return report;
}

} // namespaces

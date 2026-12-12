// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include "EventPublisher.hpp"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <memory>
#include <stdexcept>
#include <string>
#include <thread>

#include <fmt/format.h>

#include <librdkafka/rdkafkacpp.h>

#include "DeliveryReports.hpp"
#include "KafkaConfiguration.hpp"
#include "TestSettings.hpp"

namespace kafka_client_test {

namespace {

constexpr int32_t only_partition = 0;

// Larger than the limit on a batch's size the test sets on its topic, and smaller than librdkafka's own limit, so that
// librdkafka sends the event and Kafka refuses it.
constexpr int64_t oversized_event_size = 400'000;

} // un-named namespace

EventPublisher::EventPublisher(const TestSettings& settings) : settings_(settings), reader_(settings) {}

void EventPublisher::run() {
    int64_t last_stored = wait_for_position();
    first_position_ = last_stored;
    while (last_stored < settings_.count) {
        const std::string failure = publish_with_one_producer(last_stored);
        if (!failure.empty()) {
            ++producers_replaced_;
            fmt::print(stderr, "producer closed at event {}: {}\n", next_number_ - 1, failure);
            std::this_thread::sleep_for(settings_.retry_delay);
        }
        last_stored = wait_for_position();
    }
}

int64_t EventPublisher::wait_for_position() const {
    // No answer from Kafka is not the same as an empty topic. Taking the first for the second would publish everything again.
    while (true) {
        const auto [number, error] = reader_.last_stored_event(std::chrono::seconds(5));
        if (error.empty()) {
            return number;
        }
        std::this_thread::sleep_for(settings_.retry_delay);
    }
}

std::string EventPublisher::publish_with_one_producer(int64_t last_stored) {
    DeliveryReports reports(last_stored);
    const std::unique_ptr<RdKafka::Conf> configuration = make_kafka_configuration({{"bootstrap.servers", settings_.brokers},
                                                                                   {"acks", "-1"},
                                                                                   {"enable.idempotence", "true"},
                                                                                   {"enable.gapless.guarantee", settings_.enable_gapless_guarantee},
                                                                                   {"max.in.flight.requests.per.connection", settings_.max_in_flight},
                                                                                   {"message.timeout.ms", std::to_string(settings_.library_limit.count())},
                                                                                   {"linger.ms", settings_.linger_ms},
                                                                                   {"batch.num.messages", settings_.batch_num_messages},
                                                                                   {"batch.size", settings_.batch_size}});
    std::string error;
    if (configuration->set("dr_cb", &reports, error) != RdKafka::Conf::CONF_OK) {
        throw std::runtime_error(error);
    }
    const std::unique_ptr<RdKafka::Producer> producer(RdKafka::Producer::create(configuration.get(), error));
    if (producer == nullptr) {
        throw std::runtime_error(error);
    }

    next_number_ = last_stored + 1;
    unconfirmed_.clear();
    std::string failure;
    while (failure.empty() && reports.last_confirmed() < settings_.count) {
        failure = hand_over_events_due(*producer, reports);
        producer->poll(1);
        if (failure.empty()) {
            failure = find_failure(*producer, reports);
        }
    }
    if (failure.empty()) {
        return failure;
    }

    // librdkafka's own threads go on sending during this delay, as they would while a busy or paused recorder has yet to react.
    std::this_thread::sleep_for(settings_.reaction_delay);
    const RdKafka::ErrorCode purged = producer->purge(RdKafka::Producer::PURGE_QUEUE | RdKafka::Producer::PURGE_INFLIGHT);
    if (purged != RdKafka::ERR_NO_ERROR) {
        throw std::runtime_error(RdKafka::err2str(purged));
    }
    // After a purge, flush() only serves the reports on the events that were discarded.
    constexpr int flush_milliseconds = 200;
    const RdKafka::ErrorCode flushed = producer->flush(flush_milliseconds);
    if (flushed != RdKafka::ERR_NO_ERROR) {
        failure += "; some discarded events were not reported in time";
    }
    return failure;
}

std::string EventPublisher::hand_over_events_due(RdKafka::Producer& producer, const DeliveryReports& reports) {
    // Stands for the recorder's high watermark, above which it stops reading. It is below librdkafka's own limit.
    constexpr int64_t most_unconfirmed = 50'000;
    const int64_t last_due = last_event_due();
    while (next_number_ <= last_due && next_number_ - reports.last_confirmed() < most_unconfirmed) {
        const int64_t size = next_number_ == settings_.oversized_event ? oversized_event_size : settings_.event_size;
        std::string body(static_cast<size_t>(size), 'x');
        std::unique_ptr<RdKafka::Headers> headers(RdKafka::Headers::create());
        const RdKafka::ErrorCode added = headers->add(sequence_number_header, std::to_string(next_number_));
        if (added != RdKafka::ERR_NO_ERROR) {
            return RdKafka::err2str(added);
        }
        const RdKafka::ErrorCode handed_over = producer.produce(settings_.topic, only_partition, RdKafka::Producer::RK_MSG_COPY, body.data(), body.size(),
                                                                nullptr, 0, 0, headers.get(), reinterpret_cast<void*>(static_cast<intptr_t>(next_number_)));
        if (handed_over == RdKafka::ERR__QUEUE_FULL) {
            return std::string();
        }
        if (handed_over != RdKafka::ERR_NO_ERROR) {
            return RdKafka::err2str(handed_over);
        }
        // produce() takes ownership of the headers when it succeeds.
        headers.release();
        unconfirmed_.push_back(UnconfirmedEvent{next_number_, std::chrono::steady_clock::now()});
        ++next_number_;
    }
    return std::string();
}

std::string EventPublisher::find_failure(RdKafka::Producer& producer, const DeliveryReports& reports) {
    while (!unconfirmed_.empty() && unconfirmed_.front().number <= reports.last_confirmed()) {
        unconfirmed_.pop_front();
    }
    std::string description;
    if (producer.fatal_error(description) != RdKafka::ERR_NO_ERROR) {
        return "fatal error: " + description;
    }
    if (!reports.failure().empty()) {
        return reports.failure();
    }
    const bool limit_passed =
        settings_.own_limit.count() != 0 && !unconfirmed_.empty() && std::chrono::steady_clock::now() - unconfirmed_.front().handed_over > settings_.own_limit;
    return limit_passed ? "the oldest unconfirmed event passed the limit of time" : std::string();
}

int64_t EventPublisher::last_event_due() const {
    const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - started_);
    return std::min(settings_.count, first_position_ + 1 + elapsed.count() * settings_.rate / 1000);
}

} // namespaces

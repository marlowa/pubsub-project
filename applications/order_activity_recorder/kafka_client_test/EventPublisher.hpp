#pragma once

// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <chrono>
#include <cstdint>
#include <deque>
#include <memory>
#include <string>

#include <librdkafka/rdkafkacpp.h>

#include "DeliveryReports.hpp"
#include "TestSettings.hpp"
#include "TopicReader.hpp"

namespace kafka_client_test {

/**
 * @brief Publishes numbered events as the order activity recorder is designed to.
 *
 * The events are numbered from 1 and published in order at a steady rate. Whenever a publish fails, or the oldest
 * unconfirmed event has waited longer than the limit of time, the producer is closed, the last event Kafka has stored is
 * read back, and a new producer resumes with the event after it.
 */
class EventPublisher {
  public:
    /**
     * @brief Makes a publisher of the events the settings describe.
     * @param[in] settings The run's settings. They must outlive the publisher.
     */
    explicit EventPublisher(const TestSettings& settings);

    /**
     * @brief Publishes until every event is confirmed, however many producers that takes.
     */
    void run();

    /**
     * @brief How many times a failure made the publisher replace its producer.
     */
    [[nodiscard]] int64_t producers_replaced() const {
        return producers_replaced_;
    }

  private:
    struct UnconfirmedEvent {
        int64_t number{0};
        std::chrono::steady_clock::time_point handed_over;
    };

    [[nodiscard]] int64_t wait_for_position() const;
    [[nodiscard]] std::string publish_with_one_producer(int64_t last_stored);
    [[nodiscard]] std::string hand_over_events_due(RdKafka::Producer& producer, const DeliveryReports& reports);
    [[nodiscard]] std::string find_failure(RdKafka::Producer& producer, const DeliveryReports& reports);
    [[nodiscard]] int64_t last_event_due() const;

    const TestSettings& settings_;
    TopicReader reader_;
    std::chrono::steady_clock::time_point started_{std::chrono::steady_clock::now()};
    int64_t first_position_{0};
    int64_t next_number_{1};
    int64_t producers_replaced_{0};
    std::deque<UnconfirmedEvent> unconfirmed_;
};

} // namespaces

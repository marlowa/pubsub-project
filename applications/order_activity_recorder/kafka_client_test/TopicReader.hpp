#pragma once

// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <chrono>
#include <cstdint>
#include <memory>
#include <string>
#include <tuple>

#include <librdkafka/rdkafkacpp.h>

#include "TestSettings.hpp"

namespace kafka_client_test {

/**
 * @brief Reads the events back from the topic, as the recorder does to find its position and as a consumer does.
 */
class TopicReader {
  public:
    /**
     * @brief What reading the whole topic found.
     */
    struct Contents {
        int64_t stored{0};
        int64_t repeats{0};
        int64_t lost{0};
        int64_t gaps{0};
    };

    /**
     * @brief Makes a reader of the topic the settings name.
     * @param[in] settings The run's settings. They must outlive the reader.
     */
    explicit TopicReader(const TestSettings& settings);

    /**
     * @brief Finds the number of the last event Kafka has stored.
     * @param[in] limit How long to wait for Kafka to answer.
     * @return The number, or 0 if the topic holds no event, and an empty string. If Kafka gave no answer the string is the reason and the number means nothing.
     */
    [[nodiscard]] std::tuple<int64_t, std::string> last_stored_event(std::chrono::milliseconds limit) const;

    /**
     * @brief Reads the whole topic as a consumer does, remembering only the highest number seen.
     *
     * An event numbered at or below the highest is a repeat. A number that is skipped is an event lost, even if it
     * appears later, because a consumer would then discard it as a repeat.
     *
     * @return What was found, and an empty string, or the reason the topic could not be read.
     */
    [[nodiscard]] std::tuple<Contents, std::string> read_whole_topic() const;

  private:
    [[nodiscard]] std::unique_ptr<RdKafka::KafkaConsumer> make_consumer() const;

    const TestSettings& settings_;
};

} // namespaces

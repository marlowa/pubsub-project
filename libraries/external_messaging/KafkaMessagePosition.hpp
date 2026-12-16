#pragma once

// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <cstdint>
#include <string>
#include <tuple>

#include <librdkafka/rdkafka.h>

namespace external_messaging {

/// The record that a message in Kafka came from, which travels in the message's headers (docs/pubsub/oar_external_stream.md, section 8.2).
struct KafkaMessagePosition {
    static constexpr const char* trading_day_header = "trading_day";
    static constexpr const char* seq_no_header = "seq_no";
    static constexpr const char* producer_identity_header = "producer_identity";

    int32_t trading_day{0};
    int64_t seq_no{0};

    /**
     * @param[in] message A message read from Kafka, or one that a producer has been told about.
     * @return The position, and what went wrong, or nothing.
     */
    [[nodiscard]] static std::tuple<KafkaMessagePosition, std::string> read_from(const rd_kafka_message_t& message);
};

} // namespaces

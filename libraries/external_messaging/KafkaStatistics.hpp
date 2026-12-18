#pragma once

// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <string_view>

namespace external_messaging {

/**
 * @brief How many of the Kafka cluster's machines a client is connected to, read from the statistics librdkafka gives it.
 *
 * librdkafka writes its statistics as JSON, with one entry for each broker it knows of. Each entry gives the broker's source
 * and then its state, in that order: `"source":"learned", "state":"UP"`. A broker the client learned of from the cluster is
 * one of the cluster's machines; the others are the addresses it was given to start from ("configured"), and brokers of its
 * own ("internal" and "logical"), which are not machines. A machine counts as connected when its state is "UP".
 *
 * librdkafka connects only to the machines it has something to send to or read from, which for a topic with one partition is
 * the machine that leads that partition. So one machine connected is the normal figure, however many the cluster has.
 *
 * @param[in] statistics The statistics, as librdkafka gives them.
 * @return The number of machines connected.
 */
[[nodiscard]] inline int count_machines_connected(std::string_view statistics) {
    constexpr std::string_view source_key = "\"source\":\"";
    constexpr std::string_view state_key = "\"state\":\"";
    int connected = 0;
    for (size_t position = statistics.find(source_key); position != std::string_view::npos; position = statistics.find(source_key, position)) {
        position += source_key.size();
        const size_t source_end = statistics.find('"', position);
        if (source_end == std::string_view::npos) {
            break;
        }
        const std::string_view source = statistics.substr(position, source_end - position);
        const size_t state_start = statistics.find(state_key, source_end);
        if (state_start == std::string_view::npos) {
            break;
        }
        const size_t state_position = state_start + state_key.size();
        const size_t state_end = statistics.find('"', state_position);
        if (state_end == std::string_view::npos) {
            break;
        }
        if (source == "learned" && statistics.substr(state_position, state_end - state_position) == "UP") {
            ++connected;
        }
        position = state_end;
    }
    return connected;
}

} // namespaces

#pragma once

// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <string>
#include <utility>
#include <vector>

#include <external_messaging/KafkaConnectionConfiguration.hpp>

namespace external_messaging {

/// librdkafka's properties, each a name and a value. Why each has its value is in docs/pubsub/oar_external_stream.md, section 10.6.
using KafkaProperties = std::vector<std::pair<std::string, std::string>>;

/**
 * @param[in] connection How to reach Kafka.
 * @param[in] client_id  What the brokers' logs call this program.
 * @return The properties of the client that publishes.
 */
[[nodiscard]] KafkaProperties make_producer_properties(const KafkaConnectionConfiguration& connection, const std::string& client_id);

/**
 * @param[in] connection How to reach Kafka.
 * @param[in] client_id  What the brokers' logs call this program.
 * @return The properties of the client that reads the last event stored on a topic.
 */
[[nodiscard]] KafkaProperties make_reader_properties(const KafkaConnectionConfiguration& connection, const std::string& client_id);

/**
 * @param[in] connection How to reach Kafka.
 * @param[in] client_id  What the brokers' logs call this program.
 * @return The properties of the client that a program which is not publishing keeps connected, to learn whether it could publish.
 */
[[nodiscard]] KafkaProperties make_watching_properties(const KafkaConnectionConfiguration& connection, const std::string& client_id);

} // namespaces

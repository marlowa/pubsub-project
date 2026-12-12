#pragma once

// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <map>
#include <memory>
#include <string>

#include <librdkafka/rdkafkacpp.h>

namespace kafka_client_test {

/** @brief The name of the header that carries each event's number. */
constexpr const char* sequence_number_header = "seq_no";

/**
 * @brief Makes a librdkafka configuration from property names and values.
 * @param[in] properties The properties to set, by librdkafka's own names for them.
 * @return The configuration. Throws std::runtime_error with librdkafka's explanation if it refuses a property.
 */
[[nodiscard]] std::unique_ptr<RdKafka::Conf> make_kafka_configuration(const std::map<std::string, std::string>& properties);

} // namespaces

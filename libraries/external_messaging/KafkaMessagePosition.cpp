// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <charconv>
#include <cstddef>
#include <string>
#include <system_error>
#include <tuple>

#include <fmt/format.h>
#include <librdkafka/rdkafka.h>

#include <external_messaging/KafkaMessagePosition.hpp>

namespace external_messaging {

namespace {

// Reads a header that holds a whole number above 0, in decimal digits. Returns what went wrong, or nothing.
template <typename Number> std::string read_number(const rd_kafka_headers_t* headers, const char* name, Number& number) {
    const void* value = nullptr;
    size_t size = 0;
    if (rd_kafka_header_get_last(headers, name, &value, &size) != RD_KAFKA_RESP_ERR_NO_ERROR || value == nullptr) {
        return fmt::format("it has no header named {}", name);
    }
    const char* text = static_cast<const char*>(value);
    const auto [end, error] = std::from_chars(text, text + size, number);
    if (error != std::errc{} || end != text + size || number <= 0) {
        return fmt::format("its header named {} does not hold a number above 0", name);
    }
    return "";
}

} // un-named namespace

std::tuple<KafkaMessagePosition, std::string> KafkaMessagePosition::read_from(const rd_kafka_message_t& message) {
    KafkaMessagePosition position;
    rd_kafka_headers_t* headers = nullptr;
    if (rd_kafka_message_headers(&message, &headers) != RD_KAFKA_RESP_ERR_NO_ERROR) {
        return {position, "it has no headers"};
    }
    std::string problem = read_number(headers, trading_day_header, position.trading_day);
    if (problem.empty()) {
        problem = read_number(headers, seq_no_header, position.seq_no);
    }
    return {position, problem};
}

} // namespaces

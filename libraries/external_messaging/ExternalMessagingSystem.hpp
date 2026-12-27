#pragma once

// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <cstdint>
#include <string_view>

namespace external_messaging {

/// The messaging systems outside the venue that this library can be built to use.
enum class ExternalMessagingSystem : uint8_t {
    Test, ///< The implementation for tests (TestMessagingSystem). Always built.
    Kafka ///< Apache Kafka, through librdkafka.
};

/// The name that chooses the system in a configuration file.
[[nodiscard]] inline std::string_view to_string(ExternalMessagingSystem system) {
    switch (system) {
        case ExternalMessagingSystem::Test:
            return "test";
        case ExternalMessagingSystem::Kafka:
            return "kafka";
    }
    return "<unknown>";
}

} // namespaces

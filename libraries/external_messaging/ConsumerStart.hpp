#pragma once

// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <cstdint>
#include <string_view>

namespace external_messaging {

/// Where a consumer starts when the external messaging system holds no position for it.
enum class ConsumerStart : uint8_t {
    Oldest, ///< At the oldest event still held.
    Newest  ///< After the newest event.
};

/// The name that chooses it in a configuration file.
[[nodiscard]] inline std::string_view to_string(ConsumerStart start) {
    switch (start) {
        case ConsumerStart::Oldest:
            return "oldest";
        case ConsumerStart::Newest:
            return "newest";
    }
    return "<unknown>";
}

} // namespaces

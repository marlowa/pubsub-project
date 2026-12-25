#pragma once

// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <cstdint>
#include <optional>
#include <string_view>

namespace pubsub_itc_fw {

/**
 * @brief Identifies a byte position within a segmented WAL.
 *
 * Used as the anchor between WalReader (replay) and WalWriter (write
 * resumption), and stored in application snapshots so that WAL replay
 * can begin at the snapshot anchor rather than from segment 0.
 */
struct WalPosition {
    uint64_t segment{0}; ///< Zero-based segment file index.
    uint64_t offset{0};  ///< Byte offset within that segment.
};

/// Whether position @p first comes before position @p second in the WAL.
[[nodiscard]] inline bool is_before(const WalPosition& first, const WalPosition& second) {
    return first.segment < second.segment || (first.segment == second.segment && first.offset < second.offset);
}

/**
 * @brief Reads the segment number out of the name of a WAL segment file.
 *
 * A segment file is named `wal_` followed by exactly six decimal digits and then `.log`, for example
 * `wal_000042.log`. Any other name, including one that merely begins like a segment's, such as
 * `wal_000042.log.old`, is not a segment.
 *
 * @param[in] name A file name, without its directory.
 * @return The segment number, or nothing when @p name is not the name of a segment file.
 */
[[nodiscard]] inline std::optional<uint64_t> segment_number_from_file_name(std::string_view name) {
    constexpr std::string_view prefix = "wal_";
    constexpr std::string_view suffix = ".log";
    constexpr size_t digits = 6;
    if (name.size() != prefix.size() + digits + suffix.size() || name.substr(0, prefix.size()) != prefix || name.substr(prefix.size() + digits) != suffix) {
        return std::nullopt;
    }
    // Six decimal digits cannot overflow the number.
    uint64_t number = 0;
    for (const char digit : name.substr(prefix.size(), digits)) {
        if (digit < '0' || digit > '9') {
            return std::nullopt;
        }
        number = number * 10 + static_cast<uint64_t>(digit - '0');
    }
    return number;
}

} // namespaces

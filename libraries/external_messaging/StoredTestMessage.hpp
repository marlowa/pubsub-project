#pragma once

// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <cstdint>
#include <string>
#include <tuple>
#include <vector>

namespace external_messaging {

/// A message as TestMessagingSystem keeps it.
struct StoredTestMessage {
    std::string producer_identity;
    std::string topic;
    std::string key;
    std::vector<uint8_t> payload;
    std::string schema_name;
    int32_t schema_version{0};
    int32_t trading_day{0};
    int64_t seq_no{0};

    /// Whether the two are the same in every field, as a message published twice must be.
    bool operator==(const StoredTestMessage& other) const {
        return std::tie(producer_identity, topic, key, payload, schema_name, schema_version, trading_day, seq_no) ==
               std::tie(other.producer_identity, other.topic, other.key, other.payload, other.schema_name, other.schema_version, other.trading_day,
                        other.seq_no);
    }
};

} // namespaces

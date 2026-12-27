#pragma once

// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <cstdint>
#include <string>
#include <vector>

namespace order_activity_recorder {

/// A record of the execution_reports topic after OrderEventEncoder has read it. It owns what it holds, so it can be kept after
/// the record has gone.
struct EncodedRecord {
    enum class Contents : uint8_t {
        Event,        ///< There is an event to publish.
        NothingToSay, ///< The report changed no order, so no event is published for it.
        Unreadable    ///< The record does not decode as an execution report.
    };

    int64_t seq_no{0};
    Contents contents{Contents::Unreadable};
    /// The instrument, which is the key the event is published under.
    std::string symbol;
    /// The event in Avro's binary encoding.
    std::vector<uint8_t> payload;
};

} // namespaces

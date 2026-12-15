#pragma once

// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <cstddef>
#include <cstdint>
#include <string_view>

#include <external_messaging/DeclaredTopic.hpp>

namespace external_messaging {

/// One message to publish (docs/pubsub/oar_external_stream.md, section 3.2). The producer copies what it keeps.
struct ExternalMessage {
    DeclaredTopic topic;
    /// Messages with the same key are kept in order by the external messaging system.
    std::string_view key;
    /// The message in Avro's binary encoding, with nothing added in front of it.
    const uint8_t* payload{nullptr};
    size_t payload_size{0};
    /// The schema the payload was encoded with, and its version.
    std::string_view schema_name;
    int32_t schema_version{0};
    /// The record the message came from. Sequence numbers start again each trading day, so both are needed.
    int32_t trading_day{0};
    int64_t seq_no{0};
};

} // namespaces

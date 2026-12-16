#pragma once

// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <cstdint>
#include <string_view>

#include <external_messaging/DeclaredTopic.hpp>

namespace external_messaging {

/// A topic that a program's code produces to or consumes from, with the message type it is built to write or read.
struct ProgramTopic {
    DeclaredTopic topic;
    std::string_view message_type;
    int32_t schema_version{0};
    /// The text of the Avro schema of that version.
    std::string_view avro_schema{};
};

} // namespaces

#pragma once

// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <cstdint>
#include <string>

namespace external_messaging {

/// The number the schema registry gave to one version of a message type's schema. The deploy step writes it.
struct RegisteredSchema {
    std::string message_type;
    int32_t version{0};
    int32_t registry_id{0};
};

} // namespaces

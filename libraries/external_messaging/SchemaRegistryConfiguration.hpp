#pragma once

// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <chrono>
#include <string>

namespace external_messaging {

/// How a program reaches the schema registry: the [external_messaging.kafka.registry] section.
struct SchemaRegistryConfiguration {
    std::string url;
    std::string trusted_certificates_file;
    std::string username;
    std::string password;
    std::chrono::milliseconds startup_check_timeout{0};
};

} // namespaces

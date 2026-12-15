#pragma once

// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <string>
#include <vector>

#include <external_messaging/KafkaAuthentication.hpp>
#include <external_messaging/RegisteredSchema.hpp>
#include <external_messaging/SchemaRegistryConfiguration.hpp>

namespace external_messaging {

/// How a program reaches Kafka: the [external_messaging.kafka] section.
struct KafkaConnectionConfiguration {
    /// Each is "host:port".
    std::vector<std::string> bootstrap_servers;
    /// A topic's full name is this followed by its declared name.
    std::string topic_prefix;
    std::string trusted_certificates_file;
    KafkaAuthentication authentication{KafkaAuthentication::ScramSha512};
    /// For ScramSha512 only.
    std::string username;
    std::string password;
    /// For TlsCertificate only.
    std::string client_certificate_file;
    std::string client_key_file;
    bool compress_events{true};
    SchemaRegistryConfiguration registry;
    /// One for each message type the program writes.
    std::vector<RegisteredSchema> schemas;
};

} // namespaces

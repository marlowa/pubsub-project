#pragma once

// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <cstdint>
#include <string_view>

namespace external_messaging {

/// How a program proves to Kafka who it is.
enum class KafkaAuthentication : uint8_t {
    ScramSha512,    ///< With a user name and password.
    TlsCertificate, ///< With a client certificate.
    Kerberos        ///< With a Kerberos ticket. Only where the CMake option ENABLE_KAFKA_KERBEROS is on.
};

/// The name that chooses it in a configuration file.
[[nodiscard]] inline std::string_view to_string(KafkaAuthentication authentication) {
    switch (authentication) {
        case KafkaAuthentication::ScramSha512:
            return "scram_sha_512";
        case KafkaAuthentication::TlsCertificate:
            return "tls_certificate";
        case KafkaAuthentication::Kerberos:
            return "kerberos";
    }
    return "<unknown>";
}

} // namespaces

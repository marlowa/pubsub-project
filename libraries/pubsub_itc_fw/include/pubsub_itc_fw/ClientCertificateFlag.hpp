#pragma once

// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <cstdint>

namespace pubsub_itc_fw {

/** @ingroup utilities_subsystem */

/**
 * @brief Typed flag saying whether a TLS listener refuses a client that presents no certificate.
 *
 * Passed to TlsContext::create_server() and held by TlsListenerConfiguration, so that a call site says which it
 * means. It matters only when the listener names a certificate authority; without one, clients are not asked for
 * a certificate at all.
 *
 * ClientCertificateRequired: the handshake fails unless the client presents a certificate that the authority
 * signed. A listener whose clients can change what the venue does, such as halting trading or setting a member's
 * password, uses this.
 *
 * ClientCertificateOptional: a client may present no certificate; one that it does present must have been signed
 * by the authority.
 */
class ClientCertificateFlag {
  public:
    enum ClientCertificateFlagTag : uint8_t { ClientCertificateOptional = 0, ClientCertificateRequired = 1 };

    explicit ClientCertificateFlag(ClientCertificateFlagTag value) : value_{value} {}

    [[nodiscard]] bool is_equal(const ClientCertificateFlag& rhs) const {
        return value_ == rhs.value_;
    }

    [[nodiscard]] bool is_equal(const ClientCertificateFlagTag& rhs) const {
        return value_ == rhs;
    }

    [[nodiscard]] ClientCertificateFlagTag value() const {
        return value_;
    }

  private:
    ClientCertificateFlagTag value_;
};

inline bool operator==(const ClientCertificateFlag& lhs, const ClientCertificateFlag& rhs) {
    return lhs.is_equal(rhs);
}

inline bool operator==(const ClientCertificateFlag& lhs, const ClientCertificateFlag::ClientCertificateFlagTag& rhs) {
    return lhs.is_equal(rhs);
}

inline bool operator==(const ClientCertificateFlag::ClientCertificateFlagTag& lhs, const ClientCertificateFlag& rhs) {
    return rhs.is_equal(lhs);
}

} // namespaces

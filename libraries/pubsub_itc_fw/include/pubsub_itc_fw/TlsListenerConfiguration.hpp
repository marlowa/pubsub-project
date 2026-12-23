#pragma once

// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <string>

#include <pubsub_itc_fw/ClientCertificateFlag.hpp>

namespace pubsub_itc_fw {

/**
 * @brief TLS configuration carried by InboundListenerConfiguration for
 *        TlsRawBytes listeners.
 *
 * When an InboundListenerConfiguration has protocol_type == TlsRawBytes,
 * the Reactor reads these fields during initialisation to construct a
 * TlsContext (loading certificates from disk once) and stores it in the
 * InboundListener. Each accepted connection then receives a per-connection
 * SSL object created from that shared TlsContext.
 */
struct TlsListenerConfiguration {
    /**
     * @brief Path to the PEM-encoded server certificate chain file.
     */
    std::string certificate_path;

    /**
     * @brief Path to the PEM-encoded private key file matching the certificate.
     */
    std::string private_key_path;

    /**
     * @brief Path to the PEM-encoded CA certificate used to verify client
     *        certificates.
     *
     * Pass an empty string to disable client certificate verification. When
     * non-empty, client_certificate says whether a client that presents no
     * certificate is refused.
     */
    std::string ca_path;

    /**
     * @brief Whether a client must present a certificate signed by the CA.
     *
     * Ignored when ca_path is empty.
     */
    ClientCertificateFlag client_certificate{ClientCertificateFlag::ClientCertificateOptional};
};

} // namespaces

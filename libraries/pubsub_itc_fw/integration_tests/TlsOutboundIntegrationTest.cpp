// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

/**
 * @file TlsOutboundIntegrationTest.cpp
 * @brief Integration tests for the outbound TLS path: reactor as TLS client.
 *
 * Test protocol framing:
 *   [ uint32_t length (big-endian) ][ payload bytes ]
 *
 * The same framing as TlsProtocolHandlerIntegrationTest is reused. The roles
 * are reversed: the reactor connects outbound to a BlockingTlsServer that runs
 * in a background thread, while TlsProtocolHandlerIntegrationTest had the
 * reactor accepting inbound connections from a blocking OpenSSL client.
 *
 * Certificates:
 *   TlsCertDirectory generates all certificate material programmatically via
 *   the OpenSSL C API (EC prime256v1 keys, SHA-256 signatures). A primary CA
 *   signs the server and client certificates. A second independent CA is
 *   generated for the handshake-failure test (wrong trust anchor).
 *
 * Server side:
 *   BlockingTlsServer wraps a standard POSIX listening socket with a blocking
 *   SSL_CTX/SSL/SSL_accept. It is always run in a background std::thread so
 *   the test thread is free to wait_for() reactor events concurrently.
 *
 * Tests:
 *
 *   OutboundTlsHandshakeAndRoundTrip
 *     Reactor connects, TLS handshake completes, reactor sends one framed
 *     message in on_connection_established, server replies, reactor decodes
 *     the reply. ConnectionLost is delivered after the server closes the socket.
 *
 *   OutboundMutualTls
 *     Same as OutboundTlsHandshakeAndRoundTrip but the server requires a client
 *     certificate. The TlsClientConfiguration carries certificate_path and
 *     private_key_path. Both sides complete the handshake.
 *
 *   OutboundTlsServerDisconnect
 *     Server accepts the TLS connection, waits 100 ms, then closes. The 100 ms
 *     gap ensures the handshake completes before the server sends close_notify,
 *     so ConnectionEstablished is delivered before ConnectionLost. The
 *     passive connector thread does not send any data.
 *
 *   OutboundTlsHandshakeFailureNoConnectionEstablished
 *     The TlsClientConfiguration references a second CA that did not sign the
 *     server certificate. TLS certificate verification fails, the reactor tears
 *     down the connection silently (no ConnectionFailed is delivered for
 *     TCP/TLS errors, only for unknown service names), and ConnectionEstablished
 *     is never delivered. After 500 ms the test confirms the reactor is still
 *     alive and connection_established remains false.
 */

#include <arpa/inet.h>
#include <asm-generic/socket.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <openssl/asn1.h>
#include <openssl/ec.h>
#include <openssl/evp.h>
#include <openssl/obj_mac.h>
#include <openssl/pem.h>
#include <openssl/ssl.h>
#include <openssl/x509.h>
#include <openssl/x509v3.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <functional>
#include <memory>
#include <string>
#include <thread>

#include <gtest/gtest.h>

#include <pubsub_itc_fw/ApplicationThread.hpp>
#include <pubsub_itc_fw/ApplicationThreadConfiguration.hpp>
#include <pubsub_itc_fw/ConnectionID.hpp>
#include <pubsub_itc_fw/EventMessage.hpp>
#include <pubsub_itc_fw/InetAddress.hpp>
#include <pubsub_itc_fw/NetworkEndpointConfiguration.hpp>
#include <pubsub_itc_fw/QuillLogger.hpp>
#include <pubsub_itc_fw/Reactor.hpp>
#include <pubsub_itc_fw/ReactorConfiguration.hpp>
#include <pubsub_itc_fw/ServiceRegistry.hpp>
#include <pubsub_itc_fw/ThreadID.hpp>
#include <pubsub_itc_fw/TlsClientConfiguration.hpp>

#include <pubsub_itc_fw/tests_common/LoggerWithSink.hpp>
#include <pubsub_itc_fw/tests_common/TestConfigurations.hpp>

#include <pubsub_itc_fw/tests_common/ScratchDirectory.hpp>

using pubsub_itc_fw::tests_common::LoggerWithSink;
using pubsub_itc_fw::tests_common::make_allocator_config;
using pubsub_itc_fw::tests_common::make_queue_config;
namespace pubsub_itc_fw::tests {

// Test protocol constants

static const std::string outbound_request_payload = "HELLO_OUTBOUND_SERVER";
static const std::string outbound_response_payload = "HELLO_OUTBOUND_CLIENT";

static constexpr int64_t outbound_tls_buffer_capacity = 65'536;
static constexpr size_t outbound_length_prefix_size = sizeof(uint32_t);

static const std::string outbound_service_name = "auth_service";

/*
Sizing for the partial-send test. The existing outbound TLS tests send a handful of
bytes, which SSL_write always takes in one go, so TlsRawBytesProtocolHandler::
continue_send() and the is_tls() branch of OutboundConnectionManager::on_write_ready()
were never reached. A payload far larger than the socket send buffer forces the write
to go partial, EPOLLOUT to be registered, and the send to be resumed.

16384 is the same send-buffer size PduProtocolHandlerIntegrationTest uses to force
blocking on the plain-PDU path, so the mechanism is already proven on this platform.
*/
static constexpr size_t outbound_large_payload_bytes = 2 * 1024 * 1024;
static constexpr int outbound_small_send_buffer_bytes = 16'384;
// The whole frame must fit one outbound slab chunk: payload plus length prefix.
static constexpr size_t outbound_large_slab_bytes = 4 * 1024 * 1024;

// The largest message the reactor sending the large payload accepts: the payload and the few bytes of length
// prefix framed around it.
static constexpr size_t outbound_largest_message_bytes = outbound_large_payload_bytes + 1024;

// Framing helpers

namespace {

std::string make_outbound_framed(const std::string& payload) {
    const uint32_t length_be = htonl(static_cast<uint32_t>(payload.size()));
    std::string frame(outbound_length_prefix_size + payload.size(), '\0');
    std::memcpy(frame.data(), &length_be, outbound_length_prefix_size);
    std::memcpy(frame.data() + outbound_length_prefix_size, payload.data(), payload.size());
    return frame;
}

std::string try_decode_outbound_framed(const uint8_t* data, int available, int64_t& bytes_consumed) {
    bytes_consumed = 0;
    if (available < static_cast<int>(outbound_length_prefix_size)) {
        return {};
    }
    uint32_t length_be = 0;
    std::memcpy(&length_be, data, outbound_length_prefix_size);
    const uint32_t payload_length = ntohl(length_be);
    const auto total = static_cast<int64_t>(outbound_length_prefix_size + payload_length);
    if (available < static_cast<int>(total)) {
        return {};
    }
    std::string payload(reinterpret_cast<const char*>(data + outbound_length_prefix_size), payload_length);
    bytes_consumed = total;
    return payload;
}

// Certificate generation helpers

EVP_PKEY* generate_outbound_ec_key() {
    EVP_PKEY_CTX* context = EVP_PKEY_CTX_new_id(EVP_PKEY_EC, nullptr);
    if (context == nullptr) {
        return nullptr;
    }
    if (EVP_PKEY_keygen_init(context) <= 0) {
        EVP_PKEY_CTX_free(context);
        return nullptr;
    }
    if (EVP_PKEY_CTX_set_ec_paramgen_curve_nid(context, NID_X9_62_prime256v1) <= 0) {
        EVP_PKEY_CTX_free(context);
        return nullptr;
    }
    EVP_PKEY* key = nullptr;
    EVP_PKEY_keygen(context, &key);
    EVP_PKEY_CTX_free(context);
    return key;
}

void add_outbound_basic_constraints(X509* x509, bool is_ca) {
    X509_EXTENSION* extension = X509V3_EXT_conf_nid(nullptr, nullptr, NID_basic_constraints, is_ca ? "critical,CA:TRUE" : "critical,CA:FALSE");
    if (extension != nullptr) {
        X509_add_ext(x509, extension, -1);
        X509_EXTENSION_free(extension);
    }
}

X509* create_outbound_self_signed_cert(EVP_PKEY* key, const char* cn, int64_t serial) {
    X509* x509 = X509_new();
    if (x509 == nullptr) {
        return nullptr;
    }
    X509_set_version(x509, 2);
    ASN1_INTEGER_set(X509_get_serialNumber(x509), serial);
    X509_gmtime_adj(X509_get_notBefore(x509), 0);
    X509_gmtime_adj(X509_get_notAfter(x509), 86'400L);
    X509_set_pubkey(x509, key);
    X509_NAME* name = X509_get_subject_name(x509);
    X509_NAME_add_entry_by_txt(name, "CN", MBSTRING_ASC, reinterpret_cast<const unsigned char*>(cn), -1, -1, 0);
    X509_set_issuer_name(x509, name);
    add_outbound_basic_constraints(x509, true);
    if (X509_sign(x509, key, EVP_sha256()) <= 0) {
        X509_free(x509);
        return nullptr;
    }
    return x509;
}

// Names the hosts the certificate is for, as a client checks: "IP:127.0.0.1" or "DNS:localhost", several separated by commas.
bool add_outbound_subject_alternative_name(X509* x509, X509* issuer_cert, const char* names) {
    X509V3_CTX context;
    X509V3_set_ctx_nodb(&context);
    X509V3_set_ctx(&context, issuer_cert, x509, nullptr, nullptr, 0);
    X509_EXTENSION* extension = X509V3_EXT_conf_nid(nullptr, &context, NID_subject_alt_name, names);
    if (extension == nullptr) {
        return false;
    }
    const bool added = X509_add_ext(x509, extension, -1) == 1;
    X509_EXTENSION_free(extension);
    return added;
}

X509* create_outbound_signed_cert(EVP_PKEY* subject_key, const char* cn, const char* subject_alternative_names, int64_t serial, X509* issuer_cert,
                                  EVP_PKEY* issuer_key) {
    X509* x509 = X509_new();
    if (x509 == nullptr) {
        return nullptr;
    }
    X509_set_version(x509, 2);
    ASN1_INTEGER_set(X509_get_serialNumber(x509), serial);
    X509_gmtime_adj(X509_get_notBefore(x509), 0);
    X509_gmtime_adj(X509_get_notAfter(x509), 86'400L);
    X509_set_pubkey(x509, subject_key);
    X509_NAME* subject_name = X509_get_subject_name(x509);
    X509_NAME_add_entry_by_txt(subject_name, "CN", MBSTRING_ASC, reinterpret_cast<const unsigned char*>(cn), -1, -1, 0);
    X509_set_issuer_name(x509, X509_get_subject_name(issuer_cert));
    add_outbound_basic_constraints(x509, false);
    if (!add_outbound_subject_alternative_name(x509, issuer_cert, subject_alternative_names)) {
        X509_free(x509);
        return nullptr;
    }
    if (X509_sign(x509, issuer_key, EVP_sha256()) <= 0) {
        X509_free(x509);
        return nullptr;
    }
    return x509;
}

bool write_outbound_cert_pem(const std::string& path, X509* cert) {
    FILE* f = fopen(path.c_str(), "w");
    if (f == nullptr) {
        return false;
    }
    const int result = PEM_write_X509(f, cert);
    const bool closed = std::fclose(f) == 0;
    return result == 1 && closed;
}

bool write_outbound_key_pem(const std::string& path, EVP_PKEY* key) {
    FILE* f = fopen(path.c_str(), "w");
    if (f == nullptr) {
        return false;
    }
    const int result = PEM_write_PrivateKey(f, key, nullptr, nullptr, 0, nullptr, nullptr);
    const bool closed = std::fclose(f) == 0;
    return result == 1 && closed;
}

} // un-named namespace

/**
 * @brief Generates all certificate material for the outbound TLS tests.
 *
 * Layout:
 *   ca.crt         -- primary CA (used by the reactor to verify the server cert)
 *   server.crt     -- CA-signed server certificate
 *   server.key     -- server private key
 *   client.crt     -- CA-signed client certificate (mutual TLS test only)
 *   client.key     -- client private key (mutual TLS test only)
 *   second_ca.crt  -- independent self-signed CA used for the handshake-failure
 *                    test; it did NOT sign the server cert so verification fails
 */
class TlsOutboundCertDirectory {
  public:
    std::string ca_cert_path;
    std::string server_cert_path;
    std::string server_key_path;
    std::string client_cert_path;
    std::string client_key_path;
    std::string second_ca_cert_path;
    // Signed by the primary CA, with the server's key, but naming a host other than the one the tests connect to.
    std::string server_named_elsewhere_cert_path;
    // Signed by the primary CA, with the server's key, naming the server by the DNS name localhost only.
    std::string server_named_localhost_cert_path;
    bool valid{false};

    ~TlsOutboundCertDirectory() {
        ::unlink(ca_cert_path.c_str());
        ::unlink(server_cert_path.c_str());
        ::unlink(server_key_path.c_str());
        ::unlink(client_cert_path.c_str());
        ::unlink(client_key_path.c_str());
        ::unlink(second_ca_cert_path.c_str());
        ::unlink(server_named_elsewhere_cert_path.c_str());
        ::unlink(server_named_localhost_cert_path.c_str());
        if (!directory_.empty()) {
            ::rmdir(directory_.c_str());
        }
    }

    TlsOutboundCertDirectory() {
        directory_ = pubsub_itc_fw::tests_common::make_scratch_directory("tls_outbound_test");

        EVP_PKEY* ca_key = generate_outbound_ec_key();
        X509* ca_cert = (ca_key != nullptr) ? create_outbound_self_signed_cert(ca_key, "Outbound Test CA", 1) : nullptr;

        EVP_PKEY* server_key = generate_outbound_ec_key();
        X509* server_cert = ((server_key != nullptr) && (ca_cert != nullptr))
                                // NOLINTNEXTLINE(readability-suspicious-call-argument) -- the certificate authority's key is the issuer key
                                ? create_outbound_signed_cert(server_key, "Outbound Test Server", "IP:127.0.0.1", 2, ca_cert, ca_key)
                                : nullptr;

        EVP_PKEY* client_key = generate_outbound_ec_key();
        X509* client_cert = ((client_key != nullptr) && (ca_cert != nullptr))
                                ? create_outbound_signed_cert(client_key, "Outbound Test Client", "DNS:outbound-test-client", 3, ca_cert, ca_key)
                                : nullptr;

        X509* server_named_elsewhere_cert =
            ((server_key != nullptr) && (ca_cert != nullptr))
                // NOLINTNEXTLINE(readability-suspicious-call-argument) -- the certificate authority's key is the issuer key
                ? create_outbound_signed_cert(server_key, "Outbound Test Server Elsewhere", "DNS:elsewhere.example", 4, ca_cert, ca_key)
                : nullptr;
        X509* server_named_localhost_cert = ((server_key != nullptr) && (ca_cert != nullptr))
                                                // NOLINTNEXTLINE(readability-suspicious-call-argument) -- the certificate authority's key is the issuer key
                                                ? create_outbound_signed_cert(server_key, "Outbound Test Server Localhost", "DNS:localhost", 5, ca_cert, ca_key)
                                                : nullptr;

        EVP_PKEY* second_ca_key = generate_outbound_ec_key();
        X509* second_ca_cert = (second_ca_key != nullptr) ? create_outbound_self_signed_cert(second_ca_key, "Outbound Second CA", 10) : nullptr;

        if ((ca_cert != nullptr) && (server_cert != nullptr) && (client_cert != nullptr) && (second_ca_cert != nullptr) &&
            (server_named_elsewhere_cert != nullptr) && (server_named_localhost_cert != nullptr)) {
            ca_cert_path = directory_ + "/ca.crt";
            server_cert_path = directory_ + "/server.crt";
            server_key_path = directory_ + "/server.key";
            client_cert_path = directory_ + "/client.crt";
            client_key_path = directory_ + "/client.key";
            second_ca_cert_path = directory_ + "/second_ca.crt";
            server_named_elsewhere_cert_path = directory_ + "/server_named_elsewhere.crt";
            server_named_localhost_cert_path = directory_ + "/server_named_localhost.crt";

            valid = write_outbound_cert_pem(ca_cert_path, ca_cert) && write_outbound_cert_pem(server_cert_path, server_cert) &&
                    write_outbound_key_pem(server_key_path, server_key) && write_outbound_cert_pem(client_cert_path, client_cert) &&
                    write_outbound_key_pem(client_key_path, client_key) && write_outbound_cert_pem(second_ca_cert_path, second_ca_cert) &&
                    write_outbound_cert_pem(server_named_elsewhere_cert_path, server_named_elsewhere_cert) &&
                    write_outbound_cert_pem(server_named_localhost_cert_path, server_named_localhost_cert);
        }

        if (second_ca_cert != nullptr) {
            X509_free(second_ca_cert);
        }
        if (server_named_elsewhere_cert != nullptr) {
            X509_free(server_named_elsewhere_cert);
        }
        if (server_named_localhost_cert != nullptr) {
            X509_free(server_named_localhost_cert);
        }
        if (second_ca_key != nullptr) {
            EVP_PKEY_free(second_ca_key);
        }
        if (client_cert != nullptr) {
            X509_free(client_cert);
        }
        if (client_key != nullptr) {
            EVP_PKEY_free(client_key);
        }
        if (server_cert != nullptr) {
            X509_free(server_cert);
        }
        if (server_key != nullptr) {
            EVP_PKEY_free(server_key);
        }
        if (ca_cert != nullptr) {
            X509_free(ca_cert);
        }
        if (ca_key != nullptr) {
            EVP_PKEY_free(ca_key);
        }
    }

    TlsOutboundCertDirectory(const TlsOutboundCertDirectory&) = delete;
    TlsOutboundCertDirectory& operator=(const TlsOutboundCertDirectory&) = delete;

  private:
    std::string directory_;
};

// BlockingTlsServer

/**
 * @brief A blocking TLS server that listens on a random port.
 *
 * Accepts one client at a time. Runs in a background thread in each test.
 * Uses SSL_set_fd (socket-BIO model) so SSL_read/SSL_write operate directly
 * on the socket fd -- the standard blocking server pattern, distinct from the
 * reactor's non-blocking memory-BIO model.
 */
class BlockingTlsServer {
  public:
    ~BlockingTlsServer() {
        close_client();
        if (listen_fd_ != -1) {
            ::close(listen_fd_);
        }
        if (context_ != nullptr) {
            SSL_CTX_free(context_);
        }
    }

    /**
     * @param[in] server_cert_path        PEM server certificate.
     * @param[in] server_key_path         PEM server private key.
     * @param[in] ca_path                 CA certificate for verifying client certs.
     *                                    Pass empty string if client certs are not required.
     * @param[in] require_client_cert     Pass true to enable mutual TLS.
     */
    BlockingTlsServer(const std::string& server_cert_path, const std::string& server_key_path, const std::string& ca_path = {},
                      bool require_client_cert = false)
        : context_(SSL_CTX_new(TLS_server_method())) {
        if (context_ == nullptr) {
            return;
        }

        SSL_CTX_set_min_proto_version(context_, TLS1_2_VERSION);
        SSL_CTX_use_certificate_chain_file(context_, server_cert_path.c_str());
        SSL_CTX_use_PrivateKey_file(context_, server_key_path.c_str(), SSL_FILETYPE_PEM);

        if (require_client_cert && !ca_path.empty()) {
            SSL_CTX_load_verify_locations(context_, ca_path.c_str(), nullptr);
            SSL_CTX_set_verify(context_, SSL_VERIFY_PEER | SSL_VERIFY_FAIL_IF_NO_PEER_CERT, nullptr);
        }

        listen_fd_ = ::socket(AF_INET, SOCK_STREAM, 0);
        if (listen_fd_ == -1) {
            return;
        }

        const int reuse = 1;
        ::setsockopt(listen_fd_, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));

        sockaddr_in address{};
        address.sin_family = AF_INET;
        address.sin_port = 0;
        address.sin_addr.s_addr = inet_addr("127.0.0.1");
        if (::bind(listen_fd_, reinterpret_cast<sockaddr*>(&address), sizeof(address)) != 0) {
            return;
        }
        if (::listen(listen_fd_, 1) != 0) {
            return;
        }

        sockaddr_in bound{};
        socklen_t bound_length = sizeof(bound);
        if (::getsockname(listen_fd_, reinterpret_cast<sockaddr*>(&bound), &bound_length) == 0) {
            port_ = ntohs(bound.sin_port);
        }

        ready_ = (port_ != 0);
    }

    BlockingTlsServer(const BlockingTlsServer&) = delete;
    BlockingTlsServer& operator=(const BlockingTlsServer&) = delete;

    [[nodiscard]] bool is_ready() const {
        return ready_;
    }
    [[nodiscard]] uint16_t port() const {
        return port_;
    }

    /**
     * @brief Waits up to 5 seconds for a client, then performs SSL_accept.
     * @return true if the handshake completed successfully.
     */
    bool accept_client() {
        struct pollfd pfd {
            listen_fd_, POLLIN, 0
        };
        if (::poll(&pfd, 1, 5000) <= 0) {
            return false;
        }

        client_fd_ = ::accept(listen_fd_, nullptr, nullptr);
        if (client_fd_ == -1) {
            return false;
        }

        timeval timeout{5, 0};
        ::setsockopt(client_fd_, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));

        ssl_ = SSL_new(context_);
        if (ssl_ == nullptr) {
            ::close(client_fd_);
            client_fd_ = -1;
            return false;
        }
        SSL_set_fd(ssl_, client_fd_);
        const bool ok = SSL_accept(ssl_) == 1;
        if (!ok) {
            SSL_free(ssl_);
            ssl_ = nullptr;
            ::close(client_fd_);
            client_fd_ = -1;
        }
        return ok;
    }

    /**
     * @brief Receives a single framed message from the connected client.
     * @return The decoded payload string, or empty string on error.
     */
    [[nodiscard]] std::string recv_framed() {
        if (ssl_ == nullptr) {
            return {};
        }
        uint32_t length_be = 0;
        if (!recv_all(&length_be, sizeof(length_be))) {
            return {};
        }
        const uint32_t payload_length = ntohl(length_be);
        std::string payload(payload_length, '\0');
        if (!recv_all(payload.data(), payload_length)) {
            return {};
        }
        return payload;
    }

    /**
     * @brief Sends a single framed message to the connected client.
     * @return true on success.
     */
    bool send_framed(const std::string& payload) {
        if (ssl_ == nullptr) {
            return false;
        }
        const uint32_t length_be = htonl(static_cast<uint32_t>(payload.size()));
        if (!send_all(&length_be, sizeof(length_be))) {
            return false;
        }
        return send_all(payload.data(), payload.size());
    }

    /**
     * @brief Drops the client connection abruptly, forcing a TCP reset.
     *
     * No close_notify and no draining: SO_LINGER with a zero timeout makes close()
     * send RST rather than FIN, so a peer with data still queued to us learns about
     * it on its next write instead of waiting for a timeout. Used to tear a
     * connection down while the far side still has an unfinished send.
     */
    void abort_client() {
        if (ssl_ != nullptr) {
            SSL_free(ssl_);
            ssl_ = nullptr;
        }
        if (client_fd_ != -1) {
            struct linger reset_on_close {};
            reset_on_close.l_onoff = 1;
            reset_on_close.l_linger = 0;
            ::setsockopt(client_fd_, SOL_SOCKET, SO_LINGER, &reset_on_close, sizeof(reset_on_close));
            ::close(client_fd_);
            client_fd_ = -1;
        }
    }

    /**
     * @brief Closes the client connection with a TLS close_notify.
     */
    void close_client() {
        if (ssl_ != nullptr) {
            SSL_shutdown(ssl_);
            SSL_free(ssl_);
            ssl_ = nullptr;
        }
        if (client_fd_ != -1) {
            ::close(client_fd_);
            client_fd_ = -1;
        }
    }

  private:
    [[nodiscard]] bool recv_all(void* destination, size_t size) {
        auto* ptr = static_cast<char*>(destination);
        size_t remaining = size;
        while (remaining > 0) {
            const int received = SSL_read(ssl_, ptr, static_cast<int>(remaining));
            if (received <= 0) {
                return false;
            }
            ptr += received;
            remaining -= static_cast<size_t>(received);
        }
        return true;
    }

    [[nodiscard]] bool send_all(const void* bytes_to_send, size_t size) {
        const auto* ptr = static_cast<const char*>(bytes_to_send);
        size_t remaining = size;
        while (remaining > 0) {
            const int sent = SSL_write(ssl_, ptr, static_cast<int>(remaining));
            if (sent <= 0) {
                return false;
            }
            ptr += sent;
            remaining -= static_cast<size_t>(sent);
        }
        return true;
    }

    SSL_CTX* context_{nullptr};
    SSL* ssl_{nullptr};
    int listen_fd_{-1};
    int client_fd_{-1};
    uint16_t port_{0};
    bool ready_{false};
};

// Reactor configuration

namespace {

ReactorConfiguration make_outbound_reactor_config() {
    ReactorConfiguration configuration{};
    configuration.inactivity_check_interval_ = std::chrono::milliseconds(100);
    configuration.init_phase_timeout_ = std::chrono::milliseconds(5000);
    configuration.shutdown_timeout_ = std::chrono::milliseconds(1000);
    configuration.connect_timeout = std::chrono::milliseconds(2000);
    return configuration;
}

ReactorConfiguration make_outbound_partial_send_reactor_config() {
    ReactorConfiguration configuration = make_outbound_reactor_config();
    configuration.socket_send_buffer_size = outbound_small_send_buffer_bytes;
    configuration.largest_message_bytes = outbound_largest_message_bytes;
    configuration.inbound_slab_size = outbound_large_slab_bytes;
    return configuration;
}

ApplicationThreadConfiguration make_large_send_thread_config() {
    ApplicationThreadConfiguration configuration{};
    configuration.outbound_slab_size = outbound_large_slab_bytes;
    configuration.inbound_decode_arena_size = outbound_largest_message_bytes;
    return configuration;
}

// A payload with position-dependent content, so a resumed send that duplicates or
// drops a chunk is detected rather than being masked by uniform bytes.
std::string make_large_outbound_payload() {
    std::string payload(outbound_large_payload_bytes, '\0');
    for (size_t index = 0; index < payload.size(); ++index) {
        payload[index] = static_cast<char>('A' + (index % 26));
    }
    return payload;
}

} // un-named namespace

// Connector thread: sends one framed request then decodes the reply.
// Used by OutboundTlsHandshakeAndRoundTrip and OutboundMutualTls.
class TlsOutboundConnectorThread : public ApplicationThread {
  public:
    TlsOutboundConnectorThread(ConstructorToken token, QuillLogger& logger, Reactor& reactor)
        : ApplicationThread(token, logger, reactor, "TlsOutboundConnectorThread", ThreadID{1}, make_queue_config(),
                            make_allocator_config("TlsOutboundConnectorPool"), ApplicationThreadConfiguration{}) {}

    std::atomic<bool> connection_established{false};
    std::atomic<bool> message_received{false};
    std::atomic<bool> connection_lost{false};
    std::string received_payload;
    ConnectionID connection_id{};

  protected:
    void on_initial_event() override {
        connect_to_service(outbound_service_name);
    }

    void on_connection_established(ConnectionID id) override {
        connection_id = id;
        connection_established.store(true, std::memory_order_release);
        const std::string frame = make_outbound_framed(outbound_request_payload);
        send_raw(connection_id, frame.data(), static_cast<uint32_t>(frame.size()));
    }

    void on_connection_lost(const ConnectionID& /*id*/, const std::string& /*reason*/) override {
        connection_lost.store(true, std::memory_order_release);
        shutdown("server disconnected");
    }

    void on_raw_socket_message(const EventMessage& message) override {
        const uint8_t* data = message.payload();
        const int available = message.payload_size();

        if (data == nullptr || available <= 0) {
            return;
        }

        if (available < last_available_) {
            bytes_decoded_ = 0;
        }
        last_available_ = available;

        const int unprocessed = available - bytes_decoded_;
        if (unprocessed <= 0) {
            return;
        }

        int64_t bytes_consumed = 0;
        const std::string payload = try_decode_outbound_framed(data + bytes_decoded_, unprocessed, bytes_consumed);
        if (bytes_consumed == 0) {
            return;
        }

        received_payload = payload;
        message_received.store(true, std::memory_order_release);

        bytes_decoded_ += static_cast<int>(bytes_consumed);
        commit_raw_bytes(connection_id, static_cast<int64_t>(bytes_decoded_));
    }

    void on_itc_message([[maybe_unused]] const EventMessage& message) override {}

  private:
    int bytes_decoded_{0};
    int last_available_{0};
};

// Passive connector thread: tracks connection events only.
// Used by OutboundTlsServerDisconnect and OutboundTlsHandshakeFailure.
class TlsOutboundPassiveConnectorThread : public ApplicationThread {
  public:
    TlsOutboundPassiveConnectorThread(ConstructorToken token, QuillLogger& logger, Reactor& reactor)
        : ApplicationThread(token, logger, reactor, "TlsOutboundPassiveConnectorThread", ThreadID{1}, make_queue_config(),
                            make_allocator_config("TlsOutboundPassivePool"), ApplicationThreadConfiguration{}) {}

    std::atomic<bool> connection_established{false};
    std::atomic<bool> connection_lost{false};
    ConnectionID connection_id{};

  protected:
    void on_initial_event() override {
        connect_to_service(outbound_service_name);
    }

    void on_connection_established(ConnectionID id) override {
        connection_id = id;
        connection_established.store(true, std::memory_order_release);
    }

    void on_connection_lost(const ConnectionID& /*id*/, const std::string& /*reason*/) override {
        connection_lost.store(true, std::memory_order_release);
        shutdown("server disconnected");
    }

    void on_raw_socket_message([[maybe_unused]] const EventMessage& message) override {}
    void on_itc_message([[maybe_unused]] const EventMessage& message) override {}
};

// Test fixture
/*
Connector thread that sends a payload too large for the socket send buffer, so the
outbound TLS write must be completed across one or more EPOLLOUT wakeups.
*/
class TlsOutboundLargeSendConnectorThread : public ApplicationThread {
  public:
    TlsOutboundLargeSendConnectorThread(ConstructorToken token, QuillLogger& logger, Reactor& reactor)
        : ApplicationThread(token, logger, reactor, "TlsOutboundLargeSendConnectorThread", ThreadID{1}, make_queue_config(),
                            make_allocator_config("TlsOutboundLargeSendPool"), make_large_send_thread_config()) {}

    std::atomic<bool> connection_established{false};
    std::atomic<bool> message_received{false};
    std::atomic<bool> connection_lost{false};
    std::string received_payload;
    std::string sent_payload;
    ConnectionID connection_id{};

  protected:
    void on_initial_event() override {
        connect_to_service(outbound_service_name);
    }

    void on_connection_established(ConnectionID id) override {
        connection_id = id;
        connection_established.store(true, std::memory_order_release);
        sent_payload = make_large_outbound_payload();
        const std::string frame = make_outbound_framed(sent_payload);
        send_raw(connection_id, frame.data(), static_cast<uint32_t>(frame.size()));
    }

    void on_connection_lost(const ConnectionID& /*id*/, const std::string& /*reason*/) override {
        connection_lost.store(true, std::memory_order_release);
        shutdown("server disconnected");
    }

    void on_raw_socket_message(const EventMessage& message) override {
        const uint8_t* data = message.payload();
        const int available = message.payload_size();
        if (data == nullptr || available <= 0) {
            return;
        }
        if (available < last_available_) {
            bytes_decoded_ = 0;
        }
        last_available_ = available;

        const int unprocessed = available - bytes_decoded_;
        if (unprocessed <= 0) {
            return;
        }

        int64_t bytes_consumed = 0;
        const std::string payload = try_decode_outbound_framed(data + bytes_decoded_, unprocessed, bytes_consumed);
        if (bytes_consumed == 0) {
            return;
        }

        received_payload = payload;
        message_received.store(true, std::memory_order_release);
        bytes_decoded_ += static_cast<int>(bytes_consumed);
        commit_raw_bytes(connection_id, static_cast<int64_t>(bytes_decoded_));
    }

    void on_itc_message([[maybe_unused]] const EventMessage& message) override {}

  private:
    int bytes_decoded_{0};
    int last_available_{0};
};

class TlsOutboundIntegrationTest : public ::testing::Test {
  protected:
    void SetUp() override {
        logger_ = std::make_unique<LoggerWithSink>();
        certs_ = std::make_unique<TlsOutboundCertDirectory>();
        ASSERT_TRUE(certs_->valid) << "Certificate generation failed -- check /tmp permissions and OpenSSL availability";
    }

    void TearDown() override {
        current_reactor_ = nullptr;
        certs_.reset();
        logger_.reset();
    }

    void set_current_reactor(Reactor& reactor) {
        current_reactor_ = &reactor;
    }

    bool wait_for(const std::function<bool()>& pred, int timeout_ms = 5000) {
        reactor_died_ = false;
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
        while (!pred()) {
            if (current_reactor_ != nullptr && current_reactor_->is_finished()) {
                reactor_died_ = true;
                return false;
            }
            if (std::chrono::steady_clock::now() > deadline) {
                return false;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        return true;
    }

    [[nodiscard]] std::string last_wait_failure_description() const {
        if (reactor_died_ && current_reactor_ != nullptr) {
            return "reactor terminated during wait; shutdown reason: " + current_reactor_->get_shutdown_reason();
        }
        return "predicate did not become true within timeout";
    }

    static void shutdown_and_join(Reactor& reactor, std::thread& reactor_thread, const std::string& reason = "test complete") {
        reactor.shutdown(reason);
        if (reactor_thread.joinable()) {
            reactor_thread.join();
        }
    }

    // The test servers listen on 127.0.0.1, so a test that reaches one as localhost needs localhost to resolve there.
    [[nodiscard]] static bool localhost_is_127_0_0_1() {
        auto [localhost_address, resolve_error] = InetAddress::create("localhost", 1);
        return localhost_address && localhost_address->get_ip_address_string() == "127.0.0.1";
    }

    // Connects to a server presenting server_cert_path, signed by the trusted authority, as host, and expects the client
    // to refuse it. The server's SSL_accept fails when the client sends its alert, which shows the client refused
    // rather than simply never got round to the handshake.
    void expect_refused_when_reached_as(const std::string& host, const std::string& server_cert_path) {
        BlockingTlsServer server(server_cert_path, certs_->server_key_path);
        ASSERT_TRUE(server.is_ready()) << "BlockingTlsServer failed to bind";

        ServiceRegistry registry;
        TlsClientConfiguration tls_config;
        tls_config.ca_path = certs_->ca_cert_path;
        tls_config.raw_buffer_capacity = outbound_tls_buffer_capacity;
        registry.add_tls(outbound_service_name, NetworkEndpointConfiguration{host, server.port()}, NetworkEndpointConfiguration{}, tls_config);

        auto reactor = std::make_unique<Reactor>(make_outbound_reactor_config(), registry, logger_->logger);
        set_current_reactor(*reactor);

        auto connector = ApplicationThread::create<TlsOutboundPassiveConnectorThread>(logger_->logger, *reactor);
        reactor->register_thread(connector);

        std::atomic<bool> server_finished_handshake{false};
        std::atomic<bool> server_completed_handshake{false};
        std::thread server_thread([&]() {
            server_completed_handshake.store(server.accept_client(), std::memory_order_release);
            server_finished_handshake.store(true, std::memory_order_release);
        });

        std::thread reactor_thread([&]() { reactor->run(); });

        EXPECT_TRUE(wait_for([&]() { return server_finished_handshake.load(std::memory_order_acquire); }))
            << "the server's side of the handshake never ended: " << last_wait_failure_description();
        EXPECT_FALSE(server_completed_handshake.load(std::memory_order_acquire))
            << "the client, reaching " << host << ", completed a handshake with a server whose certificate names another host";
        // Give the reactor time to have delivered ConnectionEstablished, had it wrongly completed the handshake.
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
        EXPECT_FALSE(connector->connection_established.load(std::memory_order_acquire))
            << "ConnectionEstablished must not be delivered when the server's certificate names another host";

        if (server_thread.joinable()) {
            server_thread.join();
        }
        shutdown_and_join(*reactor, reactor_thread);
    }

    std::unique_ptr<LoggerWithSink> logger_;
    std::unique_ptr<TlsOutboundCertDirectory> certs_;
    Reactor* current_reactor_{nullptr};
    bool reactor_died_{false};
};

// Test: happy-path outbound TLS round trip
TEST_F(TlsOutboundIntegrationTest, OutboundTlsHandshakeAndRoundTrip) {
    BlockingTlsServer server(certs_->server_cert_path, certs_->server_key_path);
    ASSERT_TRUE(server.is_ready()) << "BlockingTlsServer failed to bind";

    ServiceRegistry registry;
    TlsClientConfiguration tls_config;
    tls_config.ca_path = certs_->ca_cert_path;
    tls_config.raw_buffer_capacity = outbound_tls_buffer_capacity;
    registry.add_tls(outbound_service_name, NetworkEndpointConfiguration{"127.0.0.1", server.port()}, NetworkEndpointConfiguration{}, tls_config);

    auto reactor = std::make_unique<Reactor>(make_outbound_reactor_config(), registry, logger_->logger);
    set_current_reactor(*reactor);

    auto connector = ApplicationThread::create<TlsOutboundConnectorThread>(logger_->logger, *reactor);
    reactor->register_thread(connector);

    std::string server_received;
    std::thread server_thread([&]() {
        if (!server.accept_client()) {
            return;
        }
        server_received = server.recv_framed();
        server.send_framed(outbound_response_payload);
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        server.close_client();
    });

    std::thread reactor_thread([&]() { reactor->run(); });

    EXPECT_TRUE(wait_for([&]() { return connector->connection_established.load(std::memory_order_acquire); }))
        << "Connector: ConnectionEstablished not received: " << last_wait_failure_description();

    EXPECT_TRUE(wait_for([&]() { return connector->message_received.load(std::memory_order_acquire); }))
        << "Connector: reply not received from server: " << last_wait_failure_description();

    EXPECT_EQ(connector->received_payload, outbound_response_payload);

    EXPECT_TRUE(wait_for([&]() { return connector->connection_lost.load(std::memory_order_acquire); }))
        << "Connector: ConnectionLost not received after server closed: " << last_wait_failure_description();

    if (server_thread.joinable()) {
        server_thread.join();
    }
    EXPECT_EQ(server_received, outbound_request_payload) << "the server did not receive the request the connector sent";
    shutdown_and_join(*reactor, reactor_thread);
}

// Test: mutual TLS -- connector presents a client certificate
TEST_F(TlsOutboundIntegrationTest, OutboundMutualTls) {
    BlockingTlsServer server(certs_->server_cert_path, certs_->server_key_path, certs_->ca_cert_path, /*require_client_cert=*/true);
    ASSERT_TRUE(server.is_ready()) << "BlockingTlsServer failed to bind";

    ServiceRegistry registry;
    TlsClientConfiguration tls_config;
    tls_config.ca_path = certs_->ca_cert_path;
    tls_config.certificate_path = certs_->client_cert_path;
    tls_config.private_key_path = certs_->client_key_path;
    tls_config.raw_buffer_capacity = outbound_tls_buffer_capacity;
    registry.add_tls(outbound_service_name, NetworkEndpointConfiguration{"127.0.0.1", server.port()}, NetworkEndpointConfiguration{}, tls_config);

    auto reactor = std::make_unique<Reactor>(make_outbound_reactor_config(), registry, logger_->logger);
    set_current_reactor(*reactor);

    auto connector = ApplicationThread::create<TlsOutboundConnectorThread>(logger_->logger, *reactor);
    reactor->register_thread(connector);

    std::string server_received;
    std::thread server_thread([&]() {
        if (!server.accept_client()) {
            return;
        }
        server_received = server.recv_framed();
        server.send_framed(outbound_response_payload);
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        server.close_client();
    });

    std::thread reactor_thread([&]() { reactor->run(); });

    EXPECT_TRUE(wait_for([&]() { return connector->connection_established.load(std::memory_order_acquire); }))
        << "Connector: ConnectionEstablished not received (mutual TLS): " << last_wait_failure_description();

    EXPECT_TRUE(wait_for([&]() { return connector->message_received.load(std::memory_order_acquire); }))
        << "Connector: reply not received after mutual TLS handshake: " << last_wait_failure_description();

    EXPECT_EQ(connector->received_payload, outbound_response_payload);

    EXPECT_TRUE(wait_for([&]() { return connector->connection_lost.load(std::memory_order_acquire); }))
        << "Connector: ConnectionLost not received after server closed: " << last_wait_failure_description();

    if (server_thread.joinable()) {
        server_thread.join();
    }
    EXPECT_EQ(server_received, outbound_request_payload) << "the server did not receive the request the connector sent";
    shutdown_and_join(*reactor, reactor_thread);
}

// Test: server closes after TLS handshake -- ConnectionLost is delivered
TEST_F(TlsOutboundIntegrationTest, OutboundTlsServerDisconnect) {
    BlockingTlsServer server(certs_->server_cert_path, certs_->server_key_path);
    ASSERT_TRUE(server.is_ready()) << "BlockingTlsServer failed to bind";

    ServiceRegistry registry;
    TlsClientConfiguration tls_config;
    tls_config.ca_path = certs_->ca_cert_path;
    tls_config.raw_buffer_capacity = outbound_tls_buffer_capacity;
    registry.add_tls(outbound_service_name, NetworkEndpointConfiguration{"127.0.0.1", server.port()}, NetworkEndpointConfiguration{}, tls_config);

    auto reactor = std::make_unique<Reactor>(make_outbound_reactor_config(), registry, logger_->logger);
    set_current_reactor(*reactor);

    auto connector = ApplicationThread::create<TlsOutboundPassiveConnectorThread>(logger_->logger, *reactor);
    reactor->register_thread(connector);

    std::thread server_thread([&]() {
        if (!server.accept_client()) {
            return;
        }
        // Sleep long enough that the handshake completes and the reactor delivers
        // ConnectionEstablished before the close_notify arrives.
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        server.close_client();
    });

    std::thread reactor_thread([&]() { reactor->run(); });

    EXPECT_TRUE(wait_for([&]() { return connector->connection_established.load(std::memory_order_acquire); }))
        << "Connector: ConnectionEstablished not received before server disconnect: " << last_wait_failure_description();

    EXPECT_TRUE(wait_for([&]() { return connector->connection_lost.load(std::memory_order_acquire); }))
        << "Connector: ConnectionLost not received after server closed: " << last_wait_failure_description();

    if (server_thread.joinable()) {
        server_thread.join();
    }
    shutdown_and_join(*reactor, reactor_thread);
}

// Test: TLS handshake failure -- wrong CA, ConnectionEstablished never delivered
TEST_F(TlsOutboundIntegrationTest, OutboundTlsHandshakeFailureNoConnectionEstablished) {
    BlockingTlsServer server(certs_->server_cert_path, certs_->server_key_path);
    ASSERT_TRUE(server.is_ready()) << "BlockingTlsServer failed to bind";

    ServiceRegistry registry;
    TlsClientConfiguration tls_config;
    // Deliberately use second_ca_cert_path: this CA did not sign the server cert,
    // so TLS certificate verification fails and the handshake is aborted.
    tls_config.ca_path = certs_->second_ca_cert_path;
    tls_config.raw_buffer_capacity = outbound_tls_buffer_capacity;
    registry.add_tls(outbound_service_name, NetworkEndpointConfiguration{"127.0.0.1", server.port()}, NetworkEndpointConfiguration{}, tls_config);

    auto reactor = std::make_unique<Reactor>(make_outbound_reactor_config(), registry, logger_->logger);
    set_current_reactor(*reactor);

    auto connector = ApplicationThread::create<TlsOutboundPassiveConnectorThread>(logger_->logger, *reactor);
    reactor->register_thread(connector);

    std::thread server_thread([&]() {
        // SSL_accept will fail when the client sends a TLS alert after cert rejection.
        // The return value is intentionally ignored: the test is about the client side.
        server.accept_client();
    });

    std::thread reactor_thread([&]() { reactor->run(); });

    // Wait for the handshake to fail and the reactor to process the error.
    std::this_thread::sleep_for(std::chrono::milliseconds(500));

    EXPECT_FALSE(connector->connection_established.load(std::memory_order_acquire))
        << "ConnectionEstablished must NOT be delivered when TLS cert verification fails";

    EXPECT_FALSE(reactor->is_finished()) << "Reactor must remain alive after a TLS handshake failure (retries silently)";

    if (server_thread.joinable()) {
        server_thread.join();
    }
    shutdown_and_join(*reactor, reactor_thread);
}

/*
Test: a server whose certificate the trusted authority signed, but which names another host, is refused (BUG-0342).

The certificate names only elsewhere.example. The signature is good, so the refusal can only come from the check of the
server's name. Reached by address the client compares 127.0.0.1 with the certificate's IP address entries; reached as
localhost it compares the name with its DNS entries. Both must refuse.
*/
TEST_F(TlsOutboundIntegrationTest, AServerWhoseCertificateNamesAnotherHostIsRefusedWhenReachedByAddress) {
    expect_refused_when_reached_as("127.0.0.1", certs_->server_named_elsewhere_cert_path);
}

TEST_F(TlsOutboundIntegrationTest, AServerWhoseCertificateNamesAnotherHostIsRefusedWhenReachedByName) {
    if (!localhost_is_127_0_0_1()) {
        GTEST_SKIP() << "localhost does not resolve to 127.0.0.1 on this machine, where the test server listens";
    }
    expect_refused_when_reached_as("localhost", certs_->server_named_elsewhere_cert_path);
}

/*
Test: a server configured by a DNS name is accepted when its certificate names it by that name (BUG-0342).

The certificate names only DNS:localhost, not 127.0.0.1, so this passes only if the client gives OpenSSL the name as a
name, not as an address. It is skipped on a machine where localhost does not resolve to 127.0.0.1, where the server
listens.
*/
TEST_F(TlsOutboundIntegrationTest, AServerNamedByItsDnsNameIsAcceptedWhenItsCertificateNamesIt) {
    if (!localhost_is_127_0_0_1()) {
        GTEST_SKIP() << "localhost does not resolve to 127.0.0.1 on this machine, where the test server listens";
    }

    BlockingTlsServer server(certs_->server_named_localhost_cert_path, certs_->server_key_path);
    ASSERT_TRUE(server.is_ready()) << "BlockingTlsServer failed to bind";

    ServiceRegistry registry;
    TlsClientConfiguration tls_config;
    tls_config.ca_path = certs_->ca_cert_path;
    tls_config.raw_buffer_capacity = outbound_tls_buffer_capacity;
    registry.add_tls(outbound_service_name, NetworkEndpointConfiguration{"localhost", server.port()}, NetworkEndpointConfiguration{}, tls_config);

    auto reactor = std::make_unique<Reactor>(make_outbound_reactor_config(), registry, logger_->logger);
    set_current_reactor(*reactor);

    auto connector = ApplicationThread::create<TlsOutboundPassiveConnectorThread>(logger_->logger, *reactor);
    reactor->register_thread(connector);

    std::thread server_thread([&]() {
        if (server.accept_client()) {
            std::this_thread::sleep_for(std::chrono::milliseconds(300));
            server.close_client();
        }
    });

    std::thread reactor_thread([&]() { reactor->run(); });

    EXPECT_TRUE(wait_for([&]() { return connector->connection_established.load(std::memory_order_acquire); }))
        << "a server whose certificate names localhost was not accepted when reached as localhost: " << last_wait_failure_description();

    if (server_thread.joinable()) {
        server_thread.join();
    }
    shutdown_and_join(*reactor, reactor_thread);
}

/*
Test: an outbound TLS write larger than the socket send buffer is completed across
EPOLLOUT wakeups, with the bytes arriving intact and in order.

This is the only test in the suite that reaches TlsRawBytesProtocolHandler::
continue_send() and the is_tls() branch of OutboundConnectionManager::on_write_ready().
The plain-PDU equivalents are covered by PduProtocolHandlerIntegrationTest; the TLS
path was not, and it is the path whose sibling defect -- EPOLLOUT not registered after
flush_wbio returned EAGAIN -- once left a FIX logon hanging.

The server deliberately delays before reading. That lets the send buffer fill while
the reactor is still writing, which is what makes the partial write happen rather
than hoping the payload alone is enough. Comparing the received payload with the sent
one is the assertion that matters: it proves the resumed send reassembled the stream
correctly, not merely that the resume path executed.
*/
TEST_F(TlsOutboundIntegrationTest, OutboundTlsLargeSendCompletesAcrossWriteReadyEvents) {
    BlockingTlsServer server(certs_->server_cert_path, certs_->server_key_path);
    ASSERT_TRUE(server.is_ready()) << "BlockingTlsServer failed to bind";

    ServiceRegistry registry;
    TlsClientConfiguration tls_config;
    tls_config.ca_path = certs_->ca_cert_path;
    tls_config.raw_buffer_capacity = outbound_tls_buffer_capacity;
    registry.add_tls(outbound_service_name, NetworkEndpointConfiguration{"127.0.0.1", server.port()}, NetworkEndpointConfiguration{}, tls_config);

    auto reactor = std::make_unique<Reactor>(make_outbound_partial_send_reactor_config(), registry, logger_->logger);
    set_current_reactor(*reactor);

    auto connector = ApplicationThread::create<TlsOutboundLargeSendConnectorThread>(logger_->logger, *reactor);
    reactor->register_thread(connector);

    std::string server_received;
    std::thread server_thread([&]() {
        if (!server.accept_client()) {
            return;
        }
        // Let the connector's send buffer fill before draining anything.
        std::this_thread::sleep_for(std::chrono::milliseconds(250));
        server_received = server.recv_framed();
        server.send_framed(outbound_response_payload);
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        server.close_client();
    });

    std::thread reactor_thread([&]() { reactor->run(); });

    EXPECT_TRUE(wait_for([&]() { return connector->connection_established.load(std::memory_order_acquire); }))
        << "Connector: ConnectionEstablished not received: " << last_wait_failure_description();

    EXPECT_TRUE(wait_for([&]() { return connector->message_received.load(std::memory_order_acquire); }, 20'000))
        << "Connector: reply not received after large send: " << last_wait_failure_description();

    EXPECT_EQ(connector->received_payload, outbound_response_payload);

    EXPECT_TRUE(wait_for([&]() { return connector->connection_lost.load(std::memory_order_acquire); }))
        << "Connector: ConnectionLost not received after server closed: " << last_wait_failure_description();

    if (server_thread.joinable()) {
        server_thread.join();
    }

    // The whole point: every byte arrived, once, in order.
    EXPECT_EQ(server_received.size(), outbound_large_payload_bytes) << "server did not receive the whole payload";
    EXPECT_EQ(server_received, connector->sent_payload) << "the resumed send did not reproduce the payload byte for byte";

    shutdown_and_join(*reactor, reactor_thread);
}

/*
Test: tearing down a TLS connection while a send is still unfinished releases the
pending ciphertext.

This reaches TlsRawBytesProtocolHandler::deallocate_pending_send(), which was the last
function in the framework that no test called. It is only reachable from the branch of
OutboundConnectionManager::teardown_connection() that runs when has_pending_send() is
true and the connection is TLS -- so the connection has to die *during* a send, not
after one.

The server never reads a byte of application data, which is what makes this
deterministic rather than a race: with a 2 MB payload and a 16 KB send buffer the
connector can never finish, so pending ciphertext is guaranteed to still be queued
when the server resets the connection. The abrupt close (RST, no close_notify) is what
makes the connector notice promptly.
*/
TEST_F(TlsOutboundIntegrationTest, TlsTeardownDuringUnfinishedSendReleasesPendingCiphertext) {
    BlockingTlsServer server(certs_->server_cert_path, certs_->server_key_path);
    ASSERT_TRUE(server.is_ready()) << "BlockingTlsServer failed to bind";

    ServiceRegistry registry;
    TlsClientConfiguration tls_config;
    tls_config.ca_path = certs_->ca_cert_path;
    tls_config.raw_buffer_capacity = outbound_tls_buffer_capacity;
    registry.add_tls(outbound_service_name, NetworkEndpointConfiguration{"127.0.0.1", server.port()}, NetworkEndpointConfiguration{}, tls_config);

    auto reactor = std::make_unique<Reactor>(make_outbound_partial_send_reactor_config(), registry, logger_->logger);
    set_current_reactor(*reactor);

    auto connector = ApplicationThread::create<TlsOutboundLargeSendConnectorThread>(logger_->logger, *reactor);
    reactor->register_thread(connector);

    std::thread server_thread([&]() {
        if (!server.accept_client()) {
            return;
        }
        // Deliberately read nothing, so the connector's send cannot complete, then
        // reset the connection while its ciphertext is still queued.
        std::this_thread::sleep_for(std::chrono::milliseconds(300));
        server.abort_client();
    });

    std::thread reactor_thread([&]() { reactor->run(); });

    EXPECT_TRUE(wait_for([&]() { return connector->connection_established.load(std::memory_order_acquire); }))
        << "Connector: ConnectionEstablished not received: " << last_wait_failure_description();

    EXPECT_TRUE(wait_for([&]() { return connector->connection_lost.load(std::memory_order_acquire); }, 20'000))
        << "Connector: ConnectionLost not received after the server reset the connection: " << last_wait_failure_description();

    // The reply never comes: the server read nothing and answered nothing.
    EXPECT_FALSE(connector->message_received.load(std::memory_order_acquire));

    if (server_thread.joinable()) {
        server_thread.join();
    }
    shutdown_and_join(*reactor, reactor_thread);
}

} // namespaces

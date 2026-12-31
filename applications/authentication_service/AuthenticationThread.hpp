#pragma once

// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <cstdint> // IWYU pragma: keep
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include <pubsub_itc_fw/ApplicationThread.hpp>
#include <pubsub_itc_fw/ConnectionID.hpp>
#include <pubsub_itc_fw/CounterHandle.hpp>
#include <pubsub_itc_fw/EventMessage.hpp>
#include <pubsub_itc_fw/QuillLogger.hpp>
#include <pubsub_itc_fw/Reactor.hpp>
#include <pubsub_itc_fw/TopicSubscriberThread.hpp>

#include <AuthenticationServiceConfiguration.hpp>
#include <ScramExchanges.hpp>
#include <scram_crypto/ScramCrypto.hpp>

namespace authentication_service {

/**
 * @brief ApplicationThread subclass handling the SCRAM-SHA-256 authentication protocol
 * and TLS admin channel credential management.
 *
 * Two listener types are served by this thread:
 *
 *   PDU listener (FrameworkPdu, plain TCP) -- gateway authentication exchanges.
 *     500 AuthenticationRequest   -- received from gateway
 *     501 AuthenticationChallenge -- sent to gateway
 *     502 AuthenticationProof     -- received from gateway
 *     503 AuthenticationResult    -- sent to gateway
 *     504 AuthenticationHeartbeat -- received from gateway, at the gateway's heartbeat interval
 *     505 AuthenticationHeartbeatAnswer -- sent to gateway in reply to each heartbeat
 *
 *   TLS admin listener (TlsRawBytes) -- credential management.
 *     510 SetCredentialRequest    -- received from admin tool (plaintext password, TLS-protected)
 *     511 SetCredentialResult     -- sent to admin tool
 *     512 RemoveCredentialRequest  -- received from admin tool (remove a comp_id credential)
 *     513 RemoveCredentialResult   -- sent to admin tool
 *     514 RestoreCredentialRequest -- received from admin tool (restore pre-derived SCRAM fields)
 *     515 RestoreCredentialResult  -- sent to admin tool
 *     All PDUs use the same 24-byte framework PDU header framing over the raw byte stream.
 *
 * Threading: ThreadID 1.
 */
class AuthenticationThread : public pubsub_itc_fw::TopicSubscriberThread {
  public:
    /**
     * @param[in] token   Constructor token to force use of factory.
     * @param[in] logger  Logger instance. Must outlive this object.
     * @param[in] reactor The owning Reactor. Must outlive this object.
     * @param[in] config  Service configuration.
     */
    AuthenticationThread(pubsub_itc_fw::ApplicationThread::ConstructorToken token, pubsub_itc_fw::QuillLogger& logger, pubsub_itc_fw::Reactor& reactor,
                         const AuthenticationServiceConfiguration& config);

  protected:
    void on_started() override;
    void on_other_connection_established(pubsub_itc_fw::ConnectionID id) override;
    void on_other_connection_lost(const pubsub_itc_fw::ConnectionID& id, const std::string& reason) override;
    void on_other_framework_pdu_message(const pubsub_itc_fw::EventMessage& message) override;
    // A record of the technical_events topic: on the end-of-day end of this component's trading day, it stops for the end of
    // day (docs/venue/start_and_end_of_day.md, section 4.4, decision 10c).
    void on_pubsub_message(const pubsub_itc_fw::EventMessage& message) override;
    void on_raw_socket_message(const pubsub_itc_fw::EventMessage& message) override;
    void on_itc_message(const pubsub_itc_fw::EventMessage& message) override;

  private:
    // PDU listener handlers
    void answer_heartbeat(const pubsub_itc_fw::ConnectionID& connection_id, const pubsub_itc_fw::EventMessage& message);
    void handle_authentication_request(const pubsub_itc_fw::ConnectionID& connection_id, const pubsub_itc_fw::EventMessage& message);
    void handle_authentication_proof(const pubsub_itc_fw::ConnectionID& connection_id, const pubsub_itc_fw::EventMessage& message);

    // TLS admin channel handlers
    void handle_set_credential_request(const pubsub_itc_fw::ConnectionID& connection_id, const uint8_t* payload, uint32_t payload_size);
    void handle_remove_credential_request(const pubsub_itc_fw::ConnectionID& connection_id, const uint8_t* payload, uint32_t payload_size);
    void handle_restore_credential_request(const pubsub_itc_fw::ConnectionID& connection_id, const uint8_t* payload, uint32_t payload_size);
    void send_admin_pdu(const pubsub_itc_fw::ConnectionID& connection_id, uint16_t pdu_id, const uint8_t* payload, uint32_t payload_size);
    void persist_credentials();

    const AuthenticationServiceConfiguration& config_;
    // Mutable credential map -- updated by SetCredentialRequest at runtime.
    std::unordered_map<std::string, scram_crypto::ScramCredential> credentials_;
    // Each comp id's session policy, loaded from the credentials file at startup. A SetCredentialRequest replaces the
    // comp id's gateway types, so that a comp id created in the administration service can log on at once.
    ScramExchanges::SessionPolicies session_policies_;
    // The SCRAM exchanges in progress. Reads credentials_ and session_policies_, so it is declared after them.
    ScramExchanges scram_exchanges_;
    // Tracks connections accepted on the TLS admin listener.
    std::unordered_set<pubsub_itc_fw::ConnectionID> admin_connections_;

    // What this service reports on its metrics port (docs/operations/metrics.md). Each does nothing when metrics are disabled.
    pubsub_itc_fw::CounterHandle logons_granted_counter_;
    pubsub_itc_fw::CounterHandle logons_unknown_comp_id_counter_;
    pubsub_itc_fw::CounterHandle logons_wrong_password_counter_;

    // Reusable scratch buffer for encoding admin result PDUs (measure then fit) -- no
    // fixed cap that could silently drop a result, no per-result allocation after warmup.
    std::vector<uint8_t> admin_encode_buffer_;
};

} // namespaces

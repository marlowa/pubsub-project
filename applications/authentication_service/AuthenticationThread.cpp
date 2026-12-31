// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <fmt/format.h>
#include <openssl/rand.h>

#include <array>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <exception>
#include <fstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <AuthenticationThread.hpp>
#include <ThrottleLimits.hpp>

#include <pubsub_itc_fw/AllocatorConfiguration.hpp>
#include <pubsub_itc_fw/ApplicationThread.hpp>
#include <pubsub_itc_fw/ApplicationThreadConfiguration.hpp>
#include <pubsub_itc_fw/BumpAllocator.hpp>
#include <pubsub_itc_fw/ConnectionID.hpp>
#include <pubsub_itc_fw/EventMessage.hpp>
#include <pubsub_itc_fw/FwLogLevel.hpp>
#include <pubsub_itc_fw/LoggingMacros.hpp>
#include <pubsub_itc_fw/PrometheusEndpoint.hpp>
#include <pubsub_itc_fw/QueueConfiguration.hpp>
#include <pubsub_itc_fw/QuillLogger.hpp>
#include <pubsub_itc_fw/Reactor.hpp>
#include <pubsub_itc_fw/TechnicalEventsSubscription.hpp>
#include <pubsub_itc_fw/ThreadID.hpp>
#include <pubsub_itc_fw/TopicSubscriberThread.hpp>

#include <authentication.hpp>
#include <scram_crypto/ScramCrypto.hpp>

#include "AuthenticationServiceConfiguration.hpp"

namespace authentication_service {

namespace {

constexpr uint16_t pdu_id_set_credential_request = 510;
constexpr uint16_t pdu_id_set_credential_result = 511;
constexpr uint16_t pdu_id_remove_credential_request = 512;
constexpr uint16_t pdu_id_remove_credential_result = 513;
constexpr uint16_t pdu_id_restore_credential_request = 514;
constexpr uint16_t pdu_id_restore_credential_result = 515;

// PDU header layout (24 bytes, all fields big-endian):
//   byte_count(4) pdu_id(2) version(1) filler(1) seq_no(8) canary(4) filler(4)
constexpr size_t admin_pdu_header_size = 24;
constexpr uint32_t admin_pdu_canary = 0xC0FFEE00;
constexpr uint8_t admin_pdu_version = 1;

// The random part of the server nonce, appended to the gateway's client nonce (RFC 5802, section 5.1).
constexpr size_t server_nonce_random_bytes = 16;

// The scope label of the metrics this thread records.
constexpr const char* metrics_scope = "authentication_thread";

pubsub_itc_fw::QueueConfiguration make_queue_config() {
    pubsub_itc_fw::QueueConfiguration queue_configuration{};
    queue_configuration.low_watermark = 1;
    queue_configuration.high_watermark = 64;
    return queue_configuration;
}

pubsub_itc_fw::AllocatorConfiguration make_allocator_config(const AuthenticationServiceConfiguration& config, pubsub_itc_fw::QuillLogger& logger) {
    pubsub_itc_fw::AllocatorConfiguration allocator_configuration{};
    allocator_configuration.pool_name = "AuthenticationPool";
    allocator_configuration.objects_per_pool = config.event_queue_pool_objects_per_slab;
    allocator_configuration.initial_pools = config.event_queue_pool_initial_slabs;
    allocator_configuration.handler_for_pool_exhausted = [&logger](void* /*context*/, int objects_per_pool) {
        PUBSUB_LOG(logger, pubsub_itc_fw::FwLogLevel::Error, "AuthenticationPool exhausted: chaining new pool slab ({} objects)", objects_per_pool);
    };
    return allocator_configuration;
}

} // un-named namespace

AuthenticationThread::AuthenticationThread(pubsub_itc_fw::ApplicationThread::ConstructorToken token, pubsub_itc_fw::QuillLogger& logger,
                                           pubsub_itc_fw::Reactor& reactor, const AuthenticationServiceConfiguration& config)
    : TopicSubscriberThread(token, logger, reactor, "AuthenticationThread", pubsub_itc_fw::ThreadID{1}, make_queue_config(),
                            make_allocator_config(config, logger), pubsub_itc_fw::ApplicationThreadConfiguration{},
                            config.technical_events.publisher_services(), "authentication_service_" + std::to_string(config.listen_port),
                            std::string(pubsub_itc_fw::TechnicalEventsSubscription::topic_name), 0)
    , config_(config)
    , credentials_(config.credentials)
    , session_policies_(config.session_policies)
    , scram_exchanges_(credentials_, session_policies_) {}

void AuthenticationThread::on_started() {
    pubsub_itc_fw::PrometheusEndpoint& metrics = get_reactor().metrics();
    logons_granted_counter_ =
        metrics.register_counter(metrics_scope, "authentication_logons_granted_total", "Members whose password this service found to be right");
    logons_unknown_comp_id_counter_ = metrics.register_counter(metrics_scope, "authentication_logons_unknown_comp_id_total",
                                                               "Requests refused because the venue knows no member by the comp id given");
    logons_wrong_password_counter_ =
        metrics.register_counter(metrics_scope, "authentication_logons_wrong_password_total",
                                 "Requests refused because the password was wrong. A steady rise may be somebody trying to guess one");
}

void AuthenticationThread::on_other_connection_established(pubsub_itc_fw::ConnectionID id) {
    PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info, "AuthenticationThread: connection established conn_id={}", id.get_value());
}

void AuthenticationThread::on_other_connection_lost(const pubsub_itc_fw::ConnectionID& id, const std::string& reason) {
    if (admin_connections_.erase(id) > 0) {
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info, "AuthenticationThread: admin connection lost conn_id={} reason={}", id.get_value(), reason);
    } else {
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info, "AuthenticationThread: connection lost conn_id={} reason={}", id.get_value(), reason);
        scram_exchanges_.forget_connection(id);
    }
}

void AuthenticationThread::on_other_framework_pdu_message(const pubsub_itc_fw::EventMessage& message) {
    const auto pdu_id = message.pdu_id();
    const pubsub_itc_fw::ConnectionID& connection_id = message.connection_id();

    if (pdu_id == pubsub_itc_fw_app::AuthenticationRequest::message_pdu_id) {
        handle_authentication_request(connection_id, message);
    } else if (pdu_id == pubsub_itc_fw_app::AuthenticationProof::message_pdu_id) {
        handle_authentication_proof(connection_id, message);
    } else if (pdu_id == pubsub_itc_fw_app::AuthenticationHeartbeat::message_pdu_id) {
        answer_heartbeat(connection_id, message);
    } else {
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Warning, "AuthenticationThread: unexpected pdu_id={} conn_id={} -- dropping", pdu_id,
                   connection_id.get_value());
    }

    release_pdu_payload(message);
}

void AuthenticationThread::on_itc_message([[maybe_unused]] const pubsub_itc_fw::EventMessage& message) {}

void AuthenticationThread::answer_heartbeat(const pubsub_itc_fw::ConnectionID& connection_id, const pubsub_itc_fw::EventMessage& message) {
    auto& arena_buffer = decode_arena_buffer();
    pubsub_itc_fw::BumpAllocator arena(arena_buffer.data(), arena_buffer.size());
    arena.reset();

    pubsub_itc_fw_app::AuthenticationHeartbeatView view{};
    size_t bytes_consumed = 0;
    size_t arena_bytes_needed = 0;
    if (!pubsub_itc_fw_app::decode(view, message.payload(), static_cast<size_t>(message.payload_size()), bytes_consumed, arena, arena_bytes_needed)) {
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Error, "AuthenticationThread: failed to decode AuthenticationHeartbeat conn_id={} -- dropping",
                   connection_id.get_value());
        return;
    }
    // At Debug: one arrives from each gateway every heartbeat interval.
    PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Debug, "AuthenticationThread: heartbeat {} on conn_id={} -- answering", view.heartbeat_number,
               connection_id.get_value());
    pubsub_itc_fw_app::AuthenticationHeartbeatAnswer answer{};
    answer.heartbeat_number = view.heartbeat_number;
    send_pdu(connection_id, pubsub_itc_fw_app::AuthenticationHeartbeatAnswer::message_pdu_id, 0, answer);
}

void AuthenticationThread::handle_authentication_request(const pubsub_itc_fw::ConnectionID& connection_id, const pubsub_itc_fw::EventMessage& message) {
    auto& arena_buffer = decode_arena_buffer();
    pubsub_itc_fw::BumpAllocator arena(arena_buffer.data(), arena_buffer.size());
    arena.reset();

    pubsub_itc_fw_app::AuthenticationRequestView view{};
    size_t bytes_consumed = 0;
    size_t arena_bytes_needed = 0;

    if (!pubsub_itc_fw_app::decode(view, message.payload(), static_cast<size_t>(message.payload_size()), bytes_consumed, arena, arena_bytes_needed)) {
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Error, "AuthenticationThread: failed to decode AuthenticationRequest conn_id={} -- dropping",
                   connection_id.get_value());
        return;
    }

    const std::string comp_id(view.comp_id.data(), view.comp_id.size());
    PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info, "AuthenticationThread: AuthenticationRequest request_id={} comp_id={} conn_id={}",
               view.request_id, comp_id, connection_id.get_value());

    std::vector<uint8_t> server_nonce_suffix(server_nonce_random_bytes);
    if (RAND_bytes(server_nonce_suffix.data(), static_cast<int>(server_nonce_suffix.size())) != 1) {
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Error, "AuthenticationThread: RAND_bytes failed conn_id={} -- dropping", connection_id.get_value());
        return;
    }

    const std::vector<uint8_t> client_nonce(view.client_nonce.data, view.client_nonce.data + view.client_nonce.size);
    const ScramExchanges::RequestAnswer answer = scram_exchanges_.on_request(connection_id, view.request_id, comp_id, client_nonce, server_nonce_suffix);

    if (!answer.challenge) {
        // At Info: a member naming a comp id the venue does not know is the member's doing, and is handled.
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info, "AuthenticationThread: unknown comp_id={} conn_id={} request_id={} -- UnknownUser", comp_id,
                   connection_id.get_value(), view.request_id);
        send_pdu(connection_id, pubsub_itc_fw_app::AuthenticationResult::message_pdu_id, 0, ScramExchanges::unknown_user_message(view.request_id));
        logons_unknown_comp_id_counter_.increment();
        return;
    }

    pubsub_itc_fw_app::AuthenticationChallenge challenge{};
    challenge.request_id = view.request_id;
    challenge.server_nonce = pubsub_itc_fw_app::BytesView{answer.server_nonce.data(), answer.server_nonce.size()};
    challenge.salt = pubsub_itc_fw_app::BytesView{answer.salt.data(), answer.salt.size()};
    challenge.iterations = answer.iterations;
    send_pdu(connection_id, pubsub_itc_fw_app::AuthenticationChallenge::message_pdu_id, 0, challenge);

    PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info, "AuthenticationThread: AuthenticationChallenge sent request_id={} comp_id={}", view.request_id,
               comp_id);
}

void AuthenticationThread::handle_authentication_proof(const pubsub_itc_fw::ConnectionID& connection_id, const pubsub_itc_fw::EventMessage& message) {
    auto& arena_buffer = decode_arena_buffer();
    pubsub_itc_fw::BumpAllocator arena(arena_buffer.data(), arena_buffer.size());
    arena.reset();

    pubsub_itc_fw_app::AuthenticationProofView view{};
    size_t bytes_consumed = 0;
    size_t arena_bytes_needed = 0;

    if (!pubsub_itc_fw_app::decode(view, message.payload(), static_cast<size_t>(message.payload_size()), bytes_consumed, arena, arena_bytes_needed)) {
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Error, "AuthenticationThread: failed to decode AuthenticationProof conn_id={} -- dropping",
                   connection_id.get_value());
        return;
    }

    ScramExchanges::ProofAnswer answer = scram_exchanges_.on_proof(connection_id, view.request_id, view.client_proof.data, view.client_proof.size);
    if (!answer.exchange_found) {
        // A gateway sent a proof this service never challenged for: the venue's own software is at fault.
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Warning,
                   "AuthenticationThread: AuthenticationProof with no pending exchange conn_id={} request_id={} -- dropping", connection_id.get_value(),
                   view.request_id);
        return;
    }

    if (answer.outcome == pubsub_itc_fw_app::AuthenticationOutcome::Granted) {
        logons_granted_counter_.increment();
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info, "AuthenticationThread: AuthenticationResult Granted request_id={} comp_id={} conn_id={}",
                   view.request_id, answer.comp_id, connection_id.get_value());
    } else {
        logons_wrong_password_counter_.increment();
        // At Info: a wrong password is the member's doing, and is handled.
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info,
                   "AuthenticationThread: ClientProof verification failed (proof of {} bytes) request_id={} comp_id={} conn_id={} -- BadPassword",
                   view.client_proof.size, view.request_id, answer.comp_id, connection_id.get_value());
    }
    send_pdu(connection_id, pubsub_itc_fw_app::AuthenticationResult::message_pdu_id, 0, ScramExchanges::result_message(view.request_id, answer));
}

void AuthenticationThread::on_raw_socket_message(const pubsub_itc_fw::EventMessage& message) {
    const pubsub_itc_fw::ConnectionID& connection_id = message.connection_id();
    admin_connections_.insert(connection_id);

    const auto* data = message.payload();
    const auto available = static_cast<int64_t>(message.payload_size());

    if (available < static_cast<int64_t>(admin_pdu_header_size)) {
        return; // Partial header -- wait for more bytes, do not commit.
    }

    // Parse big-endian header fields.
    const uint32_t byte_count = (uint32_t{data[0]} << 24) | (uint32_t{data[1]} << 16) | (uint32_t{data[2]} << 8) | uint32_t{data[3]};
    const uint16_t pdu_id = (uint16_t{data[4]} << 8) | uint16_t{data[5]};
    const uint32_t canary = (uint32_t{data[16]} << 24) | (uint32_t{data[17]} << 16) | (uint32_t{data[18]} << 8) | uint32_t{data[19]};

    const int64_t total_size = static_cast<int64_t>(admin_pdu_header_size) + static_cast<int64_t>(byte_count);
    if (available < total_size) {
        return; // Partial payload -- wait for more bytes, do not commit.
    }

    if (canary != admin_pdu_canary) {
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Warning, "AuthenticationThread: admin conn_id={} bad canary 0x{:08x} -- closing",
                   connection_id.get_value(), canary);
        commit_raw_bytes(connection_id, total_size);
        return;
    }

    const uint8_t* payload = data + admin_pdu_header_size;

    if (pdu_id == pdu_id_set_credential_request) {
        handle_set_credential_request(connection_id, payload, static_cast<uint32_t>(byte_count));
    } else if (pdu_id == pdu_id_remove_credential_request) {
        handle_remove_credential_request(connection_id, payload, static_cast<uint32_t>(byte_count));
    } else if (pdu_id == pdu_id_restore_credential_request) {
        handle_restore_credential_request(connection_id, payload, static_cast<uint32_t>(byte_count));
    } else {
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Warning, "AuthenticationThread: admin conn_id={} unknown pdu_id={} -- dropping",
                   connection_id.get_value(), pdu_id);
    }

    commit_raw_bytes(connection_id, total_size);
}

void AuthenticationThread::handle_set_credential_request(const pubsub_itc_fw::ConnectionID& connection_id, const uint8_t* payload, uint32_t payload_size) {
    auto& arena_buffer = decode_arena_buffer();
    pubsub_itc_fw::BumpAllocator arena(arena_buffer.data(), arena_buffer.size());
    arena.reset();

    pubsub_itc_fw_app::SetCredentialRequestView view{};
    size_t bytes_consumed = 0;
    size_t arena_bytes_needed = 0;

    if (!pubsub_itc_fw_app::decode(view, payload, payload_size, bytes_consumed, arena, arena_bytes_needed)) {
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Error, "AuthenticationThread: failed to decode SetCredentialRequest conn_id={} -- dropping",
                   connection_id.get_value());
        return;
    }

    const std::string comp_id(view.comp_id.data(), view.comp_id.size());
    const std::string password(view.password.data(), view.password.size());
    int32_t iterations = view.iterations;
    if (iterations == 0) {
        iterations = 4096;
    }

    PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info, "AuthenticationThread: SetCredentialRequest request_id={} comp_id={} iterations={} conn_id={}",
               view.request_id, comp_id, iterations, connection_id.get_value());

    auto send_result = [&](pubsub_itc_fw_app::SetCredentialOutcome outcome) {
        pubsub_itc_fw_app::SetCredentialResult result{};
        result.request_id = view.request_id;
        result.comp_id = comp_id;
        result.outcome = outcome;

        size_t bytes_written = 0;
        size_t bytes_needed = 0;
        // Measure then fit into the reusable buffer -- no fixed cap that could silently
        // drop an over-large result (these result PDUs are small, but keep the discipline).
        [[maybe_unused]] const bool measured = pubsub_itc_fw_app::encode(result, nullptr, 0, bytes_written, bytes_needed);
        if (admin_encode_buffer_.size() < bytes_needed) {
            admin_encode_buffer_.resize(bytes_needed);
        }
        if (!pubsub_itc_fw_app::encode(result, admin_encode_buffer_.data(), admin_encode_buffer_.size(), bytes_written, bytes_needed)) {
            PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Error, "AuthenticationThread: failed to encode SetCredentialResult conn_id={}",
                       connection_id.get_value());
            return;
        }
        send_admin_pdu(connection_id, pdu_id_set_credential_result, admin_encode_buffer_.data(), static_cast<uint32_t>(bytes_written));
    };

    if (comp_id.empty()) {
        PUBSUB_LOG_STR(get_logger(), pubsub_itc_fw::FwLogLevel::Warning, "AuthenticationThread: SetCredentialRequest empty comp_id -- InvalidInput");
        send_result(pubsub_itc_fw_app::SetCredentialOutcome::InvalidInput);
        return;
    }
    if (password.empty()) {
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Warning, "AuthenticationThread: SetCredentialRequest empty password comp_id={} -- InvalidInput",
                   comp_id);
        send_result(pubsub_itc_fw_app::SetCredentialOutcome::InvalidInput);
        return;
    }
    if (iterations < 1000 || iterations > 1'000'000) {
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Warning,
                   "AuthenticationThread: SetCredentialRequest iterations={} out of range "
                   "[1000,1000000] comp_id={} -- InvalidInput",
                   iterations, comp_id);
        send_result(pubsub_itc_fw_app::SetCredentialOutcome::InvalidInput);
        return;
    }
    if (view.has_cancel_on_disconnect_grace_period_seconds && view.cancel_on_disconnect_grace_period_seconds < 0) {
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Warning,
                   "AuthenticationThread: SetCredentialRequest negative grace period {}s comp_id={} -- InvalidInput",
                   view.cancel_on_disconnect_grace_period_seconds, comp_id);
        send_result(pubsub_itc_fw_app::SetCredentialOutcome::InvalidInput);
        return;
    }
    for (const int32_t limit : {view.max_place_per_second, view.max_amend_per_second, view.max_cancel_per_second}) {
        if (limit < 0 || limit > fix_common::ThrottleLimits::max_permitted_per_second) {
            PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Warning,
                       "AuthenticationThread: SetCredentialRequest throttle limit {} outside 0 to {} comp_id={} -- InvalidInput", limit,
                       fix_common::ThrottleLimits::max_permitted_per_second, comp_id);
            send_result(pubsub_itc_fw_app::SetCredentialOutcome::InvalidInput);
            return;
        }
    }

    try {
        std::array<uint8_t, 16> salt_bytes{};
        if (RAND_bytes(salt_bytes.data(), static_cast<int>(salt_bytes.size())) != 1) {
            PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Error, "AuthenticationThread: RAND_bytes failed for SetCredentialRequest comp_id={}", comp_id);
            send_result(pubsub_itc_fw_app::SetCredentialOutcome::InternalError);
            return;
        }

        credentials_[comp_id] = scram_crypto::make_scram_credential(password, salt_bytes.data(), salt_bytes.size(), iterations);
        // The comp id's session settings replace what was held for it, so that a comp id created in the administration
        // service can log on at once with the settings it was given, and the credentials file written below holds them.
        AuthenticationServiceConfiguration::SessionPolicy& policy = session_policies_[comp_id];
        policy.cancel_on_disconnect_enabled = view.cancel_on_disconnect_enabled;
        if (view.has_cancel_on_disconnect_grace_period_seconds) {
            policy.cancel_on_disconnect_grace_period_seconds = view.cancel_on_disconnect_grace_period_seconds;
        } else {
            policy.cancel_on_disconnect_grace_period_seconds.reset();
        }
        policy.max_place_per_second = view.max_place_per_second;
        policy.max_amend_per_second = view.max_amend_per_second;
        policy.max_cancel_per_second = view.max_cancel_per_second;
        policy.gateway_types.clear();
        for (const std::string_view gateway_type : view.gateway_types) {
            policy.gateway_types.emplace_back(gateway_type);
        }

        persist_credentials();

        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info, "AuthenticationThread: SetCredentialRequest request_id={} comp_id={} -- Success",
                   view.request_id, comp_id);
        send_result(pubsub_itc_fw_app::SetCredentialOutcome::Success);

    } catch (const std::exception& ex) {
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Error, "AuthenticationThread: SetCredentialRequest comp_id={} exception: {}", comp_id, ex.what());
        send_result(pubsub_itc_fw_app::SetCredentialOutcome::InternalError);
    }
}

void AuthenticationThread::handle_remove_credential_request(const pubsub_itc_fw::ConnectionID& connection_id, const uint8_t* payload, uint32_t payload_size) {
    auto& arena_buffer = decode_arena_buffer();
    pubsub_itc_fw::BumpAllocator arena(arena_buffer.data(), arena_buffer.size());
    arena.reset();

    pubsub_itc_fw_app::RemoveCredentialRequestView view{};
    size_t bytes_consumed = 0;
    size_t arena_bytes_needed = 0;

    if (!pubsub_itc_fw_app::decode(view, payload, payload_size, bytes_consumed, arena, arena_bytes_needed)) {
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Error, "AuthenticationThread: failed to decode RemoveCredentialRequest conn_id={} -- dropping",
                   connection_id.get_value());
        return;
    }

    const std::string comp_id(view.comp_id.data(), view.comp_id.size());

    PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info, "AuthenticationThread: RemoveCredentialRequest request_id={} comp_id={} conn_id={}",
               view.request_id, comp_id, connection_id.get_value());

    auto send_result = [&](pubsub_itc_fw_app::RemoveCredentialOutcome outcome) {
        pubsub_itc_fw_app::RemoveCredentialResult result{};
        result.request_id = view.request_id;
        result.comp_id = comp_id;
        result.outcome = outcome;

        size_t bytes_written = 0;
        size_t bytes_needed = 0;
        // Measure then fit into the reusable buffer -- no fixed cap that could silently
        // drop an over-large result (these result PDUs are small, but keep the discipline).
        [[maybe_unused]] const bool measured = pubsub_itc_fw_app::encode(result, nullptr, 0, bytes_written, bytes_needed);
        if (admin_encode_buffer_.size() < bytes_needed) {
            admin_encode_buffer_.resize(bytes_needed);
        }
        if (!pubsub_itc_fw_app::encode(result, admin_encode_buffer_.data(), admin_encode_buffer_.size(), bytes_written, bytes_needed)) {
            PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Error, "AuthenticationThread: failed to encode RemoveCredentialResult conn_id={}",
                       connection_id.get_value());
            return;
        }
        send_admin_pdu(connection_id, pdu_id_remove_credential_result, admin_encode_buffer_.data(), static_cast<uint32_t>(bytes_written));
    };

    if (comp_id.empty()) {
        PUBSUB_LOG_STR(get_logger(), pubsub_itc_fw::FwLogLevel::Warning, "AuthenticationThread: RemoveCredentialRequest empty comp_id -- InvalidInput");
        send_result(pubsub_itc_fw_app::RemoveCredentialOutcome::InvalidInput);
        return;
    }

    try {
        if (credentials_.erase(comp_id) > 0) {
            persist_credentials();
            PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info, "AuthenticationThread: RemoveCredentialRequest request_id={} comp_id={} -- Success",
                       view.request_id, comp_id);
            send_result(pubsub_itc_fw_app::RemoveCredentialOutcome::Success);
        } else {
            PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Warning, "AuthenticationThread: RemoveCredentialRequest request_id={} comp_id={} -- NotFound",
                       view.request_id, comp_id);
            send_result(pubsub_itc_fw_app::RemoveCredentialOutcome::NotFound);
        }
    } catch (const std::exception& ex) {
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Error, "AuthenticationThread: RemoveCredentialRequest comp_id={} exception: {}", comp_id,
                   ex.what());
        send_result(pubsub_itc_fw_app::RemoveCredentialOutcome::InternalError);
    }
}

void AuthenticationThread::handle_restore_credential_request(const pubsub_itc_fw::ConnectionID& connection_id, const uint8_t* payload, uint32_t payload_size) {
    auto& arena_buffer = decode_arena_buffer();
    pubsub_itc_fw::BumpAllocator arena(arena_buffer.data(), arena_buffer.size());
    arena.reset();

    pubsub_itc_fw_app::RestoreCredentialRequestView view{};
    size_t bytes_consumed = 0;
    size_t arena_bytes_needed = 0;

    if (!pubsub_itc_fw_app::decode(view, payload, payload_size, bytes_consumed, arena, arena_bytes_needed)) {
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Error, "AuthenticationThread: failed to decode RestoreCredentialRequest conn_id={} -- dropping",
                   connection_id.get_value());
        return;
    }

    const std::string comp_id(view.comp_id.data(), view.comp_id.size());

    PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info, "AuthenticationThread: RestoreCredentialRequest request_id={} comp_id={} conn_id={}",
               view.request_id, comp_id, connection_id.get_value());

    auto send_result = [&](pubsub_itc_fw_app::RestoreCredentialOutcome outcome) {
        pubsub_itc_fw_app::RestoreCredentialResult result{};
        result.request_id = view.request_id;
        result.comp_id = comp_id;
        result.outcome = outcome;

        size_t bytes_written = 0;
        size_t bytes_needed = 0;
        // Measure then fit into the reusable buffer -- no fixed cap that could silently
        // drop an over-large result (these result PDUs are small, but keep the discipline).
        [[maybe_unused]] const bool measured = pubsub_itc_fw_app::encode(result, nullptr, 0, bytes_written, bytes_needed);
        if (admin_encode_buffer_.size() < bytes_needed) {
            admin_encode_buffer_.resize(bytes_needed);
        }
        if (!pubsub_itc_fw_app::encode(result, admin_encode_buffer_.data(), admin_encode_buffer_.size(), bytes_written, bytes_needed)) {
            PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Error, "AuthenticationThread: failed to encode RestoreCredentialResult conn_id={}",
                       connection_id.get_value());
            return;
        }
        send_admin_pdu(connection_id, pdu_id_restore_credential_result, admin_encode_buffer_.data(), static_cast<uint32_t>(bytes_written));
    };

    if (comp_id.empty()) {
        PUBSUB_LOG_STR(get_logger(), pubsub_itc_fw::FwLogLevel::Warning, "AuthenticationThread: RestoreCredentialRequest empty comp_id -- InvalidInput");
        send_result(pubsub_itc_fw_app::RestoreCredentialOutcome::InvalidInput);
        return;
    }
    if (view.stored_key.size != 32) {
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Warning,
                   "AuthenticationThread: RestoreCredentialRequest stored_key size={} (expected 32) comp_id={} -- InvalidInput", view.stored_key.size, comp_id);
        send_result(pubsub_itc_fw_app::RestoreCredentialOutcome::InvalidInput);
        return;
    }
    if (view.server_key.size != 32) {
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Warning,
                   "AuthenticationThread: RestoreCredentialRequest server_key size={} (expected 32) comp_id={} -- InvalidInput", view.server_key.size, comp_id);
        send_result(pubsub_itc_fw_app::RestoreCredentialOutcome::InvalidInput);
        return;
    }
    if (view.salt.size == 0) {
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Warning, "AuthenticationThread: RestoreCredentialRequest empty salt comp_id={} -- InvalidInput",
                   comp_id);
        send_result(pubsub_itc_fw_app::RestoreCredentialOutcome::InvalidInput);
        return;
    }
    if (view.iterations < 1000 || view.iterations > 1'000'000) {
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Warning,
                   "AuthenticationThread: RestoreCredentialRequest iterations={} out of range [1000,1000000] comp_id={} -- InvalidInput", view.iterations,
                   comp_id);
        send_result(pubsub_itc_fw_app::RestoreCredentialOutcome::InvalidInput);
        return;
    }

    try {
        scram_crypto::ScramCredential cred;
        cred.salt.assign(view.salt.data, view.salt.data + view.salt.size);
        cred.iterations = view.iterations;
        cred.stored_key.assign(view.stored_key.data, view.stored_key.data + view.stored_key.size);
        cred.server_key.assign(view.server_key.data, view.server_key.data + view.server_key.size);

        credentials_[comp_id] = std::move(cred);
        persist_credentials();

        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info, "AuthenticationThread: RestoreCredentialRequest request_id={} comp_id={} -- Success",
                   view.request_id, comp_id);
        send_result(pubsub_itc_fw_app::RestoreCredentialOutcome::Success);

    } catch (const std::exception& ex) {
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Error, "AuthenticationThread: RestoreCredentialRequest comp_id={} exception: {}", comp_id,
                   ex.what());
        send_result(pubsub_itc_fw_app::RestoreCredentialOutcome::InternalError);
    }
}

void AuthenticationThread::send_admin_pdu(const pubsub_itc_fw::ConnectionID& connection_id, uint16_t pdu_id, const uint8_t* payload, uint32_t payload_size) {
    const size_t total_size = admin_pdu_header_size + payload_size;
    std::vector<uint8_t> buffer(total_size);
    uint8_t* h = buffer.data();

    h[0] = static_cast<uint8_t>((payload_size >> 24) & 0xFF);
    h[1] = static_cast<uint8_t>((payload_size >> 16) & 0xFF);
    h[2] = static_cast<uint8_t>((payload_size >> 8) & 0xFF);
    h[3] = static_cast<uint8_t>(payload_size & 0xFF);
    h[4] = static_cast<uint8_t>((pdu_id >> 8) & 0xFF);
    h[5] = static_cast<uint8_t>(pdu_id & 0xFF);
    h[6] = admin_pdu_version;
    h[7] = 0; // filler_a
    // seq_no (bytes 8-15): zero for admin PDUs
    h[8] = h[9] = h[10] = h[11] = h[12] = h[13] = h[14] = h[15] = 0;
    h[16] = static_cast<uint8_t>((admin_pdu_canary >> 24) & 0xFF);
    h[17] = static_cast<uint8_t>((admin_pdu_canary >> 16) & 0xFF);
    h[18] = static_cast<uint8_t>((admin_pdu_canary >> 8) & 0xFF);
    h[19] = static_cast<uint8_t>(admin_pdu_canary & 0xFF);
    h[20] = h[21] = h[22] = h[23] = 0; // filler_b

    if (payload_size > 0) {
        std::memcpy(h + admin_pdu_header_size, payload, payload_size);
    }

    send_raw(connection_id, buffer.data(), static_cast<uint32_t>(total_size));
}

void AuthenticationThread::persist_credentials() {
    const std::string tmp_path = config_.credentials_file + ".tmp";

    auto hex_encode = [](const std::vector<uint8_t>& bytes) -> std::string {
        static constexpr char hex_chars[] = "0123456789abcdef";
        std::string result;
        result.reserve(bytes.size() * 2);
        for (const uint8_t byte : bytes) {
            result += hex_chars[(byte >> 4) & 0xF];
            result += hex_chars[byte & 0xF];
        }
        return result;
    };

    {
        std::ofstream out(tmp_path);
        if (!out) {
            throw std::runtime_error("persist_credentials: failed to open " + tmp_path);
        }
        out << "# SCRAM-SHA-256 credentials managed by the authentication service.\n"
            << "# Do not edit manually while the service is running.\n\n";
        for (const auto& [comp_id, cred] : credentials_) {
            out << "[[credential]]\n"
                << "comp_id    = \"" << comp_id << "\"\n"
                << "stored_key = \"" << hex_encode(cred.stored_key) << "\"\n"
                << "server_key = \"" << hex_encode(cred.server_key) << "\"\n"
                << "salt       = \"" << hex_encode(cred.salt) << "\"\n"
                << "iterations = " << cred.iterations << "\n";

            // Each comp id's session policy is written back out with its credential. This
            // file is rewritten in full every time an admin sets, removes or restores a
            // credential, so without this the next password change would silently strip
            // every member's cancel-on-disconnect settings, throttle limits and gateway
            // types, with nothing to say it had happened. Every setting is written, as the
            // export writes it, except a grace period the comp id has none of its own for:
            // that is left out, so that the comp id goes on taking the gateway's grace
            // period rather than being frozen at today's value of it.
            const auto policy_it = session_policies_.find(comp_id);
            const AuthenticationServiceConfiguration::SessionPolicy no_policy;
            const auto& written_policy = policy_it != session_policies_.end() ? policy_it->second : no_policy;
            out << "max_place_per_second = " << written_policy.max_place_per_second << "\n"
                << "max_amend_per_second = " << written_policy.max_amend_per_second << "\n"
                << "max_cancel_per_second = " << written_policy.max_cancel_per_second << "\n"
                << "gateway_types = [";
            for (size_t index = 0; index < written_policy.gateway_types.size(); ++index) {
                out << (index == 0 ? "" : ", ") << "\"" << written_policy.gateway_types[index] << "\"";
            }
            out << "]\n";
            if (policy_it != session_policies_.end()) {
                const auto& policy = policy_it->second;
                out << "cancel_on_disconnect_enabled = " << (policy.cancel_on_disconnect_enabled ? "true" : "false") << "\n";
                if (policy.cancel_on_disconnect_grace_period_seconds.has_value()) {
                    out << "cancel_on_disconnect_grace_period = \"" << *policy.cancel_on_disconnect_grace_period_seconds << "s\"\n";
                }
            }
            out << "\n";
        }
    }

    if (std::rename(tmp_path.c_str(), config_.credentials_file.c_str()) != 0) {
        throw std::runtime_error("persist_credentials: rename failed for " + config_.credentials_file);
    }
}

void AuthenticationThread::on_pubsub_message(const pubsub_itc_fw::EventMessage& message) {
    if (!pubsub_itc_fw::TechnicalEventsSubscription::is_end_of_day_end(message, config_.trading_day)) {
        return;
    }
    pubsub_itc_fw::TechnicalEventsSubscription::record_the_end(config_.last_state_file, config_.trading_day);
    PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info,
               "AuthenticationThread: the end-of-day end of trading day {} at seq={} arrived on the technical_events topic -- stopping for the end of day",
               config_.trading_day, message.seq_no());
    stop_for_end_of_day(fmt::format("the end-of-day end of trading day {} at seq={}, from the technical_events topic", config_.trading_day, message.seq_no()));
}

} // namespaces

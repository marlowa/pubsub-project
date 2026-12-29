// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include "BinaryOrderGatewayThread.hpp"

#include <openssl/rand.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <fmt/format.h>

#include <AuthenticationServiceLink.hpp>
#include <ConnectionInactivityLimit.hpp>
#include <GatewayIds.hpp>
#include <GatewayRefusal.hpp>
#include <RefusedCommand.hpp>
#include <RequestRefusal.hpp>
#include <SentAgainEnvelope.hpp>
#include <TradingSession.hpp>
#include <authentication.hpp>
#include <binary_session.hpp>
#include <fix_orders.hpp>
#include <pubsub_itc_fw/AllocatorConfiguration.hpp>
#include <pubsub_itc_fw/ApplicationThread.hpp>
#include <pubsub_itc_fw/ApplicationThreadConfiguration.hpp>
#include <pubsub_itc_fw/BumpAllocator.hpp>
#include <pubsub_itc_fw/DeadlineID.hpp>
#include <pubsub_itc_fw/EventMessage.hpp>
#include <pubsub_itc_fw/FwLogLevel.hpp>
#include <pubsub_itc_fw/LoggingMacros.hpp>
#include <pubsub_itc_fw/PubSubItcException.hpp>
#include <pubsub_itc_fw/QueueConfiguration.hpp>
#include <pubsub_itc_fw/QuillLogger.hpp>
#include <pubsub_itc_fw/Reactor.hpp>
#include <pubsub_itc_fw/ReactorControlCommand.hpp>
#include <pubsub_itc_fw/RequiredValue.hpp>
#include <pubsub_itc_fw/TestEventChannel.hpp>
#include <pubsub_itc_fw/ThreadID.hpp>
#include <pubsub_itc_fw/TimerType.hpp>
#include <scram_crypto/ScramCrypto.hpp>
#include <test_events.hpp>
#include <venue_messages.hpp>

#include "BinaryCommandChecks.hpp"
#include "BinaryOrderGatewayConfiguration.hpp"
#include "BinaryRejections.hpp"
#include "BinarySession.hpp"
#include "CancelRejection.hpp"
#include "FixOrderLimits.hpp"
#include "GatewayMetrics.hpp"
#include "LastReportNamed.hpp"
#include "MemberLiveness.hpp"
#include "OrderPathMetrics.hpp"
#include "ReportsNotYetTaken.hpp"
#include "SessionThrottles.hpp"
#include "ThrottleLimits.hpp"
#include "ThrottleOutcome.hpp"
#include "ThrottledCommand.hpp"

namespace binary_order_gateway {

namespace {

pubsub_itc_fw::QueueConfiguration make_queue_config() {
    pubsub_itc_fw::QueueConfiguration queue_configuration{};
    queue_configuration.low_watermark = 1;
    queue_configuration.high_watermark = 64;
    return queue_configuration;
}

// A named helper rather than a designated initialiser at the call site: this project builds
// as C++17, where designated initialisers are a C++20 feature and -Werror rejects them.
pubsub_itc_fw::ApplicationThreadConfiguration make_thread_config() {
    pubsub_itc_fw::ApplicationThreadConfiguration configuration;
    // The same scope token the FIX gateway uses: it names this thread's role, and the two
    // are told apart by the component label, which is the process instance. That is what
    // makes the FIX-versus-binary comparison a group-by rather than two separate metrics.
    configuration.metrics_scope = "gateway_thread";
    return configuration;
}

pubsub_itc_fw::AllocatorConfiguration make_allocator_config(const BinaryOrderGatewayConfiguration& config, pubsub_itc_fw::QuillLogger& logger) {
    pubsub_itc_fw::AllocatorConfiguration allocator_configuration{};
    allocator_configuration.pool_name = "BinaryOrderGatewayPool";
    allocator_configuration.objects_per_pool = config.event_queue_pool_objects_per_slab;
    allocator_configuration.initial_pools = config.event_queue_pool_initial_slabs;
    allocator_configuration.handler_for_pool_exhausted = [&logger](void* /*context*/, int objects_per_pool) {
        PUBSUB_LOG(logger, pubsub_itc_fw::FwLogLevel::Error, "BinaryOrderGatewayPool exhausted: chaining new pool slab ({} objects)", objects_per_pool);
    };
    return allocator_configuration;
}

// SCRAM client nonce length, matching the FIX gateway's.
constexpr size_t scram_client_nonce_size = 16;

// Orders between GW-PROGRESS lines; matches the FIX order gateway so the two are comparable.
constexpr int64_t order_progress_interval = 1000;

// How often each logged-on member is checked for silence, on its side and on the gateway's (MemberLiveness).
constexpr std::chrono::milliseconds liveness_check_interval{1000};

} // namespaces

BinaryOrderGatewayThread::BinaryOrderGatewayThread(pubsub_itc_fw::ApplicationThread::ConstructorToken token, pubsub_itc_fw::QuillLogger& logger,
                                                   pubsub_itc_fw::Reactor& reactor, const BinaryOrderGatewayConfiguration& config)
    : ApplicationThread(token, logger, reactor, "BinaryOrderGatewayThread", pubsub_itc_fw::ThreadID{1}, make_queue_config(),
                        make_allocator_config(config, logger), make_thread_config())
    , config_(config)
    , sequencer_primary_connection_id_{}
    , sequencer_secondary_connection_id_{}
    , client_inbound_service_("inbound:" + std::to_string(config.listen_port))
    , execution_report_inbound_service_("inbound:" + std::to_string(config.execution_report_listen_port)) {
    register_extra_thread(last_state_.writer_pthread_id(), last_state_thread_name);
    // Registered here rather than in the initialiser list because the handle is a value and
    // default-constructs unbound, so unconfigured bounds simply leave it recording
    // nowhere. Deliberately identical to the FIX gateway's registration -- same metric name,
    // same help, same bucket bounds -- since a difference in any of the three would make the
    // comparison measure the instrumentation. See applications/fix_common/GatewayMetrics.hpp.
    if (!config_.order_round_trip_buckets.empty()) {
        order_round_trip_histogram_ = get_reactor().metrics().register_histogram("gateway_thread", gateway_metrics::order_round_trip_metric_name,
                                                                                 gateway_metrics::order_round_trip_help, config_.order_round_trip_buckets);
        order_ingress_to_forward_histogram_ =
            get_reactor().metrics().register_histogram("gateway_thread", gateway_metrics::order_ingress_to_forward_metric_name,
                                                       gateway_metrics::order_ingress_to_forward_help, config_.order_ingress_to_forward_buckets);
        execution_report_in_elapsed_histogram_ =
            get_reactor().metrics().register_histogram(order_path_metrics::execution_report_in_scope, order_path_metrics::order_path_elapsed_metric_name,
                                                       order_path_metrics::order_path_elapsed_help, config_.order_path_elapsed_buckets);
    }
    // Registered unconditionally, as in the FIX gateway: one gateway thread per process, and the
    // handles record nowhere when metrics are disabled.
    throttle_refusal_metrics_.register_metrics(get_reactor().metrics(), "gateway_thread");
    progress_metrics_.register_metrics(get_reactor().metrics(), "gateway_thread");
    command_decode_arena_.resize(initial_command_decode_arena_size);
}

void BinaryOrderGatewayThread::on_app_ready_event() {
    // Every timer this gateway uses, created while it initialises, and started and stopped as needed during the day.
    session_deadlines_.create_timer(*this);
    grace_timer_id_ = create_timer(pubsub_itc_fw::TimerType(pubsub_itc_fw::TimerType::SingleShot));
    announce_to_primary_timer_id_ = create_timer(pubsub_itc_fw::TimerType(pubsub_itc_fw::TimerType::SingleShot));
    announce_to_secondary_timer_id_ = create_timer(pubsub_itc_fw::TimerType(pubsub_itc_fw::TimerType::SingleShot));
    authentication_heartbeat_timer_id_ = create_timer(pubsub_itc_fw::TimerType(pubsub_itc_fw::TimerType::Recurring));

    // Only when a test started this gateway (docs/availability/test_events.md).
    if (config_.test_events.enabled) {
        test_events_.emplace(test_event_links_, config_.test_events.component, static_cast<int64_t>(config_.instance_id), "BinaryOrderGatewayThread");
        connect_to_service(std::string(pubsub_itc_fw::TestEventChannel::service_name));
    }
    // The store of unanswered commands, allocated once, here, so that keeping a command on the order
    // path allocates nothing. Only with high availability on: without it there is one sequencer and
    // no change of leader, so nothing is ever sent again.
    if (config_.ha_enabled) {
        unanswered_commands_.emplace(config_.unanswered_commands_bytes, config_.unanswered_commands_capacity, config_.unanswered_commands_limit,
                                     std::vector<std::string>{"primary sequencer", "secondary sequencer"}, resend_links_, get_logger(),
                                     "BinaryOrderGatewayThread");
    }

    start_timer(authentication_heartbeat_timer_id_, config_.authentication_heartbeat_interval);
    connect_to_service("authentication_service_primary");
    if (config_.ha_enabled) {
        connect_to_service("authentication_service_secondary");
    }
    connect_to_service("sequencer_primary");
    if (config_.ha_enabled) {
        connect_to_service("sequencer_secondary");
    }
}

void BinaryOrderGatewayThread::on_timer_event(pubsub_itc_fw::TimerID timer_id) {
    // The delayed announcements a test asked for, sent if the link is still up.
    if (timer_id == announce_to_primary_timer_id_ || timer_id == announce_to_secondary_timer_id_) {
        const pubsub_itc_fw::ConnectionID link =
            timer_id == announce_to_primary_timer_id_ ? sequencer_primary_connection_id_ : sequencer_secondary_connection_id_;
        if (link.is_valid()) {
            announce_sessions_on_new_link(link);
        }
        return;
    }
    if (timer_id == grace_timer_id_) {
        expire_grace_sessions();
        return;
    }
    if (timer_id == authentication_heartbeat_timer_id_) {
        on_authentication_heartbeat_timer();
        return;
    }

    static_cast<void>(
        session_deadlines_.on_timer(timer_id, [this](pubsub_itc_fw::DeadlineID deadline, int64_t connection) { on_session_deadline(deadline, connection); }));
}

void BinaryOrderGatewayThread::on_session_deadline(pubsub_itc_fw::DeadlineID deadline, int64_t connection) {
    // A logon left pending because the authentication service never answered. Refusing it
    // matters: a session stuck in auth_pending would otherwise hold a connection open for
    // ever without ever being able to trade.
    BinarySession* session = find_session_by_conn_id(static_cast<int32_t>(connection));
    if (session != nullptr && session->auth_pending && deadline == session->scram_auth_deadline) {
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Warning, "BinaryOrderGatewayThread: connection {} authentication timed out -- refusing logon",
                   session->connection_id.get_value());
        refuse_logon(*session, pubsub_itc_fw_app::LogonOutcome::AuthenticationTimeout, "authentication service did not respond");
        return;
    }
    if (session != nullptr && session->logged_on && deadline == session->liveness_deadline) {
        check_member_is_there(*session);
    }
}

void BinaryOrderGatewayThread::check_member_is_there(BinarySession& session) {
    session.liveness_deadline = pubsub_itc_fw::DeadlineID{};
    if (members_paused_) {
        // The gateway is not reading from its members, so what this one has sent is waiting to be read.
        session.liveness.received();
    }
    switch (session.liveness.on_second()) {
        case MemberLiveness::Action::None:
            break;
        case MemberLiveness::Action::SendHeartbeat: {
            pubsub_itc_fw_app::Heartbeat heartbeat{};
            heartbeat.heartbeat_number = ++session.heartbeats_sent;
            send_pdu(session.connection_id, pubsub_itc_fw_app::Heartbeat::message_pdu_id, 0, heartbeat);
            PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Debug, "BinaryOrderGatewayThread: connection {} comp_id='{}' sent Heartbeat {}",
                       session.connection_id.get_value(), session.comp_id, session.heartbeats_sent);
            break;
        }
        case MemberLiveness::Action::EndSession: {
            const std::string text = fmt::format("Nothing received for {} seconds, with a heartbeat interval of {}", session.liveness.seconds_since_received(),
                                                 session.heartbeat_interval_seconds);
            PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info, "BinaryOrderGatewayThread: connection {} comp_id='{}' ending the session: {}",
                       session.connection_id.get_value(), session.comp_id, text);
            // It reaches a member whose program is only slow. One whose machine is gone never sees it.
            pubsub_itc_fw_app::Logout logout{};
            logout.text = text;
            send_pdu(session.connection_id, pubsub_itc_fw_app::Logout::message_pdu_id, 0, logout);
            pubsub_itc_fw::ReactorControlCommand command(pubsub_itc_fw::ReactorControlCommand::CommandTag::Disconnect);
            command.connection_id_ = session.connection_id;
            get_reactor().enqueue_control_command(command);
            return;
        }
    }
    session.liveness_deadline = session_deadlines_.add(liveness_check_interval, session.connection_id.get_value());
}

void BinaryOrderGatewayThread::on_connection_established(pubsub_itc_fw::ConnectionID id) {
    if (test_events_.has_value() && test_events_->on_connection_established(id)) {
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info, "BinaryOrderGatewayThread: connection {} to the test's event listener established",
                   id.get_value());
        return;
    }
    const std::string_view service = id.service_name();

    if (service == "authentication_service_primary" || service == "authentication_service_secondary") {
        const bool primary = service == "authentication_service_primary";
        fix_common::AuthenticationServiceLink& link = primary ? auth_service_primary_ : auth_service_secondary_;
        link.on_established(id, std::chrono::steady_clock::now());
        // Sent at once, so that the connection is proved usable within one round trip rather than at the next heartbeat.
        send_authentication_heartbeat(id);
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info,
                   "BinaryOrderGatewayThread: {} authentication service connection {} established -- logons are sent to it once it answers",
                   primary ? "primary" : "secondary", id.get_value());
        return;
    }
    if (service == "sequencer_primary") {
        sequencer_primary_connection_id_ = id;
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info, "BinaryOrderGatewayThread: primary sequencer connection {} established", id.get_value());
        announce_sessions_when_due(id, announce_to_primary_timer_id_);
        if (unanswered_commands_.has_value()) {
            unanswered_commands_->on_connection_established(primary_sequencer_destination, id);
        }
        return;
    }
    if (service == "sequencer_secondary") {
        sequencer_secondary_connection_id_ = id;
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info, "BinaryOrderGatewayThread: secondary sequencer connection {} established", id.get_value());
        announce_sessions_when_due(id, announce_to_secondary_timer_id_);
        if (unanswered_commands_.has_value()) {
            unanswered_commands_->on_connection_established(secondary_sequencer_destination, id);
        }
        return;
    }
    if (service == execution_report_inbound_service_) {
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info, "BinaryOrderGatewayThread: sequencer ER connection {} established", id.get_value());
        // A sequencer's connection for reports. If it is the leader's, made again, reports dropped while it was down are
        // answered from the WAL once their commands are sent again; that is done when the leader says it leads on it
        // (handle_order_acceptance).
        if (unanswered_commands_.has_value()) {
            unanswered_commands_->on_answer_connection_established(id);
        }
        ask_again_for_members_behind();
        return;
    }
    if (service == client_inbound_service_) {
        BinarySession session{};
        session.connection_id = id;
#ifdef PUBSUB_ITC_FW_THREAD_CHECKS
        sessions_owner_.check();
#endif
        sessions_.emplace(id.get_value(), std::move(session));
        // So that a member's connection is not read while this many of its messages wait in this thread's queue: with
        // the limit on the members served, it bounds what the gateway can have read and not yet sent
        // (docs/availability/bounding_what_a_gateway_has_read.md).
        limit_messages_waiting(id, static_cast<int64_t>(config_.members_messages_waiting_each));
        if (members_paused_) {
            pause_reading(id);
        }
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info, "BinaryOrderGatewayThread: client connection {} accepted, awaiting Logon{}", id.get_value(),
                   members_paused_ ? " -- not read until the venue has answered more of the commands sent to it" : "");
        return;
    }

    PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Warning, "BinaryOrderGatewayThread: connection {} established on unexpected service '{}'",
               id.get_value(), service);
}

void BinaryOrderGatewayThread::on_connection_lost(const pubsub_itc_fw::ConnectionID& id, const std::string& reason) {
    if (test_events_.has_value() && test_events_->on_connection_lost(id, reason)) {
        PUBSUB_LOG(get_logger(), departure_level(),
                   "BinaryOrderGatewayThread: the connection to the test's event listener is lost ({}) -- no more test events are sent", reason);
        return;
    }
    for (auto* link : {&auth_service_primary_, &auth_service_secondary_}) {
        const char* which = link == &auth_service_primary_ ? "primary" : "secondary";
        const fix_common::AuthenticationServiceLink::LossCause cause = link->on_lost(id);
        if (cause == fix_common::AuthenticationServiceLink::LossCause::ClosedForSilence) {
            // Already reported at Warning when the gateway decided to close it.
            PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info,
                       "BinaryOrderGatewayThread: {} authentication service connection {} closed because it stopped answering -- connecting again", which,
                       id.get_value());
            return;
        }
        if (cause == fix_common::AuthenticationServiceLink::LossCause::ClosedByPeer) {
            PUBSUB_LOG(get_logger(), departure_level(), "BinaryOrderGatewayThread: {} authentication service connection {} lost: {}", which, id.get_value(),
                       reason);
            return;
        }
    }
    if (id == sequencer_primary_connection_id_) {
        sequencer_primary_connection_id_ = pubsub_itc_fw::ConnectionID{};
        if (unanswered_commands_.has_value()) {
            unanswered_commands_->on_connection_lost(primary_sequencer_destination);
        }
        PUBSUB_LOG(get_logger(), departure_level(), "BinaryOrderGatewayThread: primary sequencer connection {} lost: {}", id.get_value(), reason);
        return;
    }
    if (id == sequencer_secondary_connection_id_) {
        sequencer_secondary_connection_id_ = pubsub_itc_fw::ConnectionID{};
        if (unanswered_commands_.has_value()) {
            unanswered_commands_->on_connection_lost(secondary_sequencer_destination);
        }
        PUBSUB_LOG(get_logger(), departure_level(), "BinaryOrderGatewayThread: secondary sequencer connection {} lost: {}", id.get_value(), reason);
        return;
    }
    if (id.service_name() == execution_report_inbound_service_) {
        if (unanswered_commands_.has_value()) {
            unanswered_commands_->on_answer_connection_lost(id);
        }
        PUBSUB_LOG(get_logger(), departure_level(), "BinaryOrderGatewayThread: sequencer ER connection {} lost: {}", id.get_value(), reason);
        return;
    }

    auto it = sessions_.find(id.get_value());
    if (it != sessions_.end()) {
        progress_metrics_.count_session_lost();
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info, "BinaryOrderGatewayThread: client connection {} (comp id '{}') lost: {}", id.get_value(),
                   it->second.comp_id, reason);
        log_throttling_ended_by_disconnection(it->second);
        // Told before the session object goes: the sequencer addresses reports at this
        // connection, and once it is gone there is nothing here to receive them.
        announce_session_unbound(it->second);
        // The client is gone but its orders are still on the book with nobody managing
        // them, so cancel them on its behalf before the session is destroyed.
        note_session_ended(it->second);
        session_deadlines_.remove(it->second.scram_auth_deadline);
        session_deadlines_.remove(it->second.liveness_deadline);
#ifdef PUBSUB_ITC_FW_THREAD_CHECKS
        sessions_owner_.check();
#endif
        sessions_.erase(it);
        return;
    }

    PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Debug, "BinaryOrderGatewayThread: connection {} lost: {}", id.get_value(), reason);
}

void BinaryOrderGatewayThread::on_itc_message(const pubsub_itc_fw::EventMessage& /*message*/) {}

void BinaryOrderGatewayThread::on_framework_pdu_message(const pubsub_itc_fw::EventMessage& message) {
    if (test_events_.has_value() && test_events_->on_framework_pdu_message(message)) {
        release_pdu_payload(message);
        return;
    }
    // ERs arrive on the connection the sequencer dialled; everything else on this thread
    // is a client. Telling them apart by service name rather than by PDU id means a
    // client cannot reach the ER path by sending a PDU it has no business sending.
    if (message.connection_id().service_name() == execution_report_inbound_service_) {
        handle_execution_report(message);
        return;
    }

    const bool from_primary_auth_service = auth_service_primary_.owns(message.connection_id());
    const bool from_auth_service = from_primary_auth_service || (config_.ha_enabled && auth_service_secondary_.owns(message.connection_id()));
    if (from_auth_service) {
        // Anything arriving shows the service is answering, so an exchange in progress keeps the connection alive too.
        if (from_primary_auth_service) {
            note_heard_from_authentication_service(auth_service_primary_, "primary");
        } else {
            note_heard_from_authentication_service(auth_service_secondary_, "secondary");
        }
        if (message.pdu_id() == pubsub_itc_fw_app::AuthenticationHeartbeatAnswer::message_pdu_id) {
            release_pdu_payload(message);
        } else if (message.pdu_id() == pubsub_itc_fw_app::AuthenticationChallenge::message_pdu_id) {
            handle_authentication_challenge(message);
        } else if (message.pdu_id() == pubsub_itc_fw_app::AuthenticationResult::message_pdu_id) {
            handle_authentication_result(message);
        } else {
            PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Warning,
                       "BinaryOrderGatewayThread: unexpected PDU id {} from the authentication service -- dropping", message.pdu_id());
            release_pdu_payload(message);
        }
        return;
    }

    // This gateway's ingress instant, and the counterpart of the stamp the FIX gateway takes
    // at its raw-socket read. Both are the earliest point at which the process has a client's
    // order in hand, which is what makes the round trips of the two protocols comparable
    // rather than a measurement of where each happened to put its clock read.
    //
    // Taken here rather than in handle_new_order_single so it covers the same session lookup
    // and logged-on check the FIX gateway's stamp covers, and after the ER and authentication
    // branches above, which are not client traffic and would pay for a clock read nobody uses.
    current_pdu_ingress_ns_ = config_.wall_clock->now_ns();

    // The sequencers answer this gateway's session announcements on the connections it dialled.
    // The FIX gateway uses those answers to settle a session's sequence numbers; the binary
    // protocol has none, so they are read past. A refusal of a command comes back on the
    // connection the command went out on, which is one of these.
    const bool from_sequencer = message.connection_id() == sequencer_primary_connection_id_ || message.connection_id() == sequencer_secondary_connection_id_;
    if (from_sequencer && message.pdu_id() == pubsub_itc_fw_app::CommandRefused::message_pdu_id) {
        handle_command_refused(message);
        release_pdu_payload(message);
        return;
    }
    if (from_sequencer) {
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Debug, "BinaryOrderGatewayThread: PDU id {} from a sequencer on connection {} -- not needed here",
                   message.pdu_id(), message.connection_id().get_value());
        release_pdu_payload(message);
        return;
    }

    BinarySession* session = find_session(message.connection_id());
    if (session == nullptr) {
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Warning, "BinaryOrderGatewayThread: PDU id {} on unknown connection {} -- dropping",
                   message.pdu_id(), message.connection_id().get_value());
        release_pdu_payload(message);
        return;
    }

    const int16_t pdu_id = message.pdu_id();
    session->liveness.received();

    if (pdu_id == pubsub_itc_fw_app::Logon::message_pdu_id) {
        handle_logon(*session, message);
        return;
    }

    if (!session->logged_on) {
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Warning, "BinaryOrderGatewayThread: PDU id {} on connection {} before Logon -- disconnecting",
                   pdu_id, message.connection_id().get_value());
        release_pdu_payload(message);
        pubsub_itc_fw::ReactorControlCommand command(pubsub_itc_fw::ReactorControlCommand::CommandTag::Disconnect);
        command.connection_id_ = message.connection_id();
        get_reactor().enqueue_control_command(command);
        return;
    }

    if (pdu_id == static_cast<int16_t>(pubsub_itc_fw_app::PduId::PduIdTag::NewOrderSingle)) {
        handle_new_order_single(*session, message);
        return;
    }
    if (pdu_id == static_cast<int16_t>(pubsub_itc_fw_app::PduId::PduIdTag::OrderCancelRequest)) {
        handle_order_cancel_request(*session, message);
        return;
    }
    if (pdu_id == pubsub_itc_fw_app::Heartbeat::message_pdu_id) {
        // That it arrived is all it says.
        release_pdu_payload(message);
        return;
    }
    if (pdu_id == pubsub_itc_fw_app::TradingSessionStatusRequest::message_pdu_id) {
        handle_trading_session_status_request(*session, message);
        return;
    }

    PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Warning,
               "BinaryOrderGatewayThread: unsupported PDU id {} from comp id '{}' on connection {} -- dropping", pdu_id, session->comp_id,
               message.connection_id().get_value());
    release_pdu_payload(message);
}

size_t BinaryOrderGatewayThread::members_admitted() const {
    size_t admitted = 0;
    for (const auto& [connection, session] : sessions_) {
        if (session.logged_on || session.auth_pending) {
            ++admitted;
        }
    }
    return admitted;
}

void BinaryOrderGatewayThread::handle_logon(BinarySession& session, const pubsub_itc_fw::EventMessage& message) {
    auto& arena_buffer = decode_arena_buffer();
    pubsub_itc_fw::BumpAllocator arena(arena_buffer.data(), arena_buffer.size());
    arena.reset();
    size_t bytes_consumed = 0;
    size_t arena_bytes_needed = 0;

    pubsub_itc_fw_app::LogonView view{};
    const bool decoded =
        pubsub_itc_fw_app::decode(view, message.payload(), static_cast<size_t>(message.payload_size()), bytes_consumed, arena, arena_bytes_needed);
    if (!decoded) {
        release_pdu_payload(message);
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info, "BinaryOrderGatewayThread: failed to decode Logon on connection {} -- disconnecting",
                   session.connection_id.get_value());
        refuse_logon(session, pubsub_itc_fw_app::LogonOutcome::MissingCompId, "Logon could not be decoded");
        return;
    }

    // The comp id, the password and the target comp id are text in the message's buffer, so the buffer is released only
    // after act_on_logon has finished with them. Once released, the reactor may write the next message to arrive into it.
    act_on_logon(session, view);
    release_pdu_payload(message);
}

void BinaryOrderGatewayThread::act_on_logon(BinarySession& session, const pubsub_itc_fw_app::LogonView& view) {
    if (session.logged_on || session.auth_pending) {
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Warning, "BinaryOrderGatewayThread: second Logon on connection {} -- disconnecting",
                   session.connection_id.get_value());
        refuse_logon(session, pubsub_itc_fw_app::LogonOutcome::AlreadyLoggedOn, "a logon is already in progress or complete");
        return;
    }

    if (view.comp_id.empty()) {
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Warning, "BinaryOrderGatewayThread: Logon with empty comp id on connection {} -- disconnecting",
                   session.connection_id.get_value());
        refuse_logon(session, pubsub_itc_fw_app::LogonOutcome::MissingCompId, "comp_id must not be empty");
        return;
    }

    if (comp_id_in_use(view.comp_id)) {
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Warning,
                   "BinaryOrderGatewayThread: Logon for comp id '{}' already logged on, or logging on -- disconnecting connection {}", view.comp_id,
                   session.connection_id.get_value());
        refuse_logon(session, pubsub_itc_fw_app::LogonOutcome::DuplicateCompId, "comp_id is already logged on");
        return;
    }

    // An empty TargetCompID means the client did not care which venue it reached; a
    // populated one that does not match means it has connected somewhere it did not intend,
    // which is a misconfiguration worth failing loudly rather than trading through.
    if (!view.target_comp_id.empty() && view.target_comp_id != config_.sender_comp_id) {
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Warning,
                   "BinaryOrderGatewayThread: connection {} Logon names TargetCompID '{}' but this gateway is '{}' -- refusing",
                   session.connection_id.get_value(), view.target_comp_id, config_.sender_comp_id);
        refuse_logon(session, pubsub_itc_fw_app::LogonOutcome::WrongTargetCompId, "this gateway is " + config_.sender_comp_id);
        return;
    }

    // Without heartbeats nothing would show either side that the other's machine or network had been lost. With an interval as long as the
    // inactivity limit, the connection of a quiet member that is well would be closed.
    if (view.heartbeat_interval_seconds <= 0 || view.heartbeat_interval_seconds >= fix_common::connection_inactivity_limit.count()) {
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Warning,
                   "BinaryOrderGatewayThread: connection {} Logon for comp id '{}' refused -- it asks for a heartbeat interval of {} seconds",
                   session.connection_id.get_value(), view.comp_id, view.heartbeat_interval_seconds);
        refuse_logon(session, pubsub_itc_fw_app::LogonOutcome::HeartbeatIntervalNotAccepted,
                     fmt::format("heartbeat_interval_seconds must be at least 1 and less than {}", fix_common::connection_inactivity_limit.count()));
        return;
    }

    // At most members_most_connected members, so that what the members can have waiting in this gateway stays within what
    // its queues are sized for (docs/availability/bounding_what_a_gateway_has_read.md).
    if (members_admitted() >= config_.members_most_connected) {
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Warning,
                   "BinaryOrderGatewayThread: connection {} Logon for comp id '{}' refused -- this gateway instance already serves {} members, its most",
                   session.connection_id.get_value(), view.comp_id, config_.members_most_connected);
        refuse_logon(session, pubsub_itc_fw_app::LogonOutcome::NoRoomForMoreMembers,
                     "this gateway instance serves at most " + std::to_string(config_.members_most_connected) + " members; log on to another instance");
        return;
    }

    session.comp_id.assign(view.comp_id.data(), view.comp_id.size());
    session.target_comp_id.assign(view.target_comp_id.data(), view.target_comp_id.size());
    session.client_password.assign(view.password.data(), view.password.size());
    session.heartbeat_interval_seconds = view.heartbeat_interval_seconds;
    session.last_report_delivered = report_to_carry_on_after(view.last_report_received, view.last_report_trading_day, config_.trading_day);
    PUBSUB_LOG(
        get_logger(), pubsub_itc_fw::FwLogLevel::Info,
        "BinaryOrderGatewayThread: connection {} comp_id='{}' says the last report it received is {} on trading day {} -- its reports are asked for from "
        "after {}",
        session.connection_id.get_value(), session.comp_id, view.last_report_received, view.last_report_trading_day, session.last_report_delivered);

    // The session is not logged on yet. It becomes so only when the authentication service
    // grants it, so nothing can reach the book on the strength of a comp id alone.
    begin_scram_authentication(session);
}

pubsub_itc_fw::ConnectionID BinaryOrderGatewayThread::authentication_connection_for_logon() const {
    if (auth_service_primary_.is_usable()) {
        return auth_service_primary_.connection_id();
    }
    if (config_.ha_enabled && auth_service_secondary_.is_usable()) {
        return auth_service_secondary_.connection_id();
    }
    return pubsub_itc_fw::ConnectionID{};
}

void BinaryOrderGatewayThread::note_heard_from_authentication_service(fix_common::AuthenticationServiceLink& link, const char* which) {
    if (link.on_heard(std::chrono::steady_clock::now())) {
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info,
                   "BinaryOrderGatewayThread: {} authentication service connection {} is answering -- logons may be sent to it", which,
                   link.connection_id().get_value());
    }
}

void BinaryOrderGatewayThread::send_authentication_heartbeat(const pubsub_itc_fw::ConnectionID& connection_id) {
    pubsub_itc_fw_app::AuthenticationHeartbeat heartbeat{};
    heartbeat.heartbeat_number = ++authentication_heartbeats_sent_;
    send_pdu(connection_id, pubsub_itc_fw_app::AuthenticationHeartbeat::message_pdu_id, 0, heartbeat);
}

void BinaryOrderGatewayThread::on_authentication_heartbeat_timer() {
    const auto now = std::chrono::steady_clock::now();
    for (auto* link : {&auth_service_primary_, &auth_service_secondary_}) {
        const char* which = link == &auth_service_primary_ ? "primary" : "secondary";
        const pubsub_itc_fw::ConnectionID connection_id = link->connection_id();
        const auto heard_ago = std::chrono::duration_cast<std::chrono::milliseconds>(now - link->last_heard());
        const fix_common::AuthenticationServiceLink::HeartbeatAction action = link->on_heartbeat_timer(now);
        if (action == fix_common::AuthenticationServiceLink::HeartbeatAction::SendHeartbeat) {
            send_authentication_heartbeat(connection_id);
        } else if (action == fix_common::AuthenticationServiceLink::HeartbeatAction::CloseAsSilent) {
            PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Warning,
                       "BinaryOrderGatewayThread: nothing received from the {} authentication service on connection {} for {}ms, longer than {}ms -- "
                       "closing the connection and connecting again; logons go to the other instance meanwhile",
                       which, connection_id.get_value(), heard_ago.count(),
                       std::chrono::duration_cast<std::chrono::milliseconds>(link->silence_limit()).count());
            close_and_reconnect(connection_id);
        }
    }
}

void BinaryOrderGatewayThread::begin_scram_authentication(BinarySession& session) {
    const pubsub_itc_fw::ConnectionID auth_connection_id = authentication_connection_for_logon();
    if (!auth_connection_id.is_valid()) {
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Warning,
                   "BinaryOrderGatewayThread: connection {} Logon refused -- no authentication service is connected and answering",
                   session.connection_id.get_value());
        refuse_logon(session, pubsub_itc_fw_app::LogonOutcome::AuthenticationUnavailable, "authentication service unavailable");
        return;
    }

    std::array<uint8_t, scram_client_nonce_size> nonce_bytes{};
    if (RAND_bytes(nonce_bytes.data(), static_cast<int>(nonce_bytes.size())) != 1) {
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Error, "BinaryOrderGatewayThread: connection {} RAND_bytes failed -- disconnecting",
                   session.connection_id.get_value());
        refuse_logon(session, pubsub_itc_fw_app::LogonOutcome::AuthenticationFailed, "failed to generate a client nonce");
        return;
    }
    session.scram_client_nonce.assign(nonce_bytes.begin(), nonce_bytes.end());
    session.auth_pending = true;

    pubsub_itc_fw_app::AuthenticationRequest auth_request{};
    // The connection id correlates the reply back to this session, as it does on the FIX
    // gateway: it is unique per connection and the service echoes it untouched.
    auth_request.request_id = static_cast<int64_t>(session.connection_id.get_value());
    auth_request.comp_id = session.comp_id;
    auth_request.client_nonce = pubsub_itc_fw_app::BytesView{session.scram_client_nonce.data(), session.scram_client_nonce.size()};
    send_pdu(auth_connection_id, pubsub_itc_fw_app::AuthenticationRequest::message_pdu_id, 0, auth_request);

    session.scram_auth_deadline = session_deadlines_.add(config_.scram_auth_timeout, session.connection_id.get_value());

    PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info,
               "BinaryOrderGatewayThread: connection {} AuthenticationRequest sent request_id={} comp_id='{}' timeout={}s", session.connection_id.get_value(),
               auth_request.request_id, session.comp_id, config_.scram_auth_timeout.count());
}

void BinaryOrderGatewayThread::send_logon_ack(const pubsub_itc_fw::ConnectionID& connection_id, pubsub_itc_fw_app::LogonOutcome outcome,
                                              std::string_view text) {
    pubsub_itc_fw_app::LogonAck ack{};
    ack.outcome = outcome;
    if (!text.empty()) {
        ack.has_text = true;
        ack.text = text;
    }
    send_pdu(connection_id, pubsub_itc_fw_app::LogonAck::message_pdu_id, 0, ack);
}

void BinaryOrderGatewayThread::refuse_logon(BinarySession& session, pubsub_itc_fw_app::LogonOutcome outcome, std::string_view text) {
    session.auth_pending = false;
    session.logged_on = false;
    // A refused session may still be holding the password it was given; do not leave it
    // sitting in memory on a connection that is about to be closed.
    std::fill(session.client_password.begin(), session.client_password.end(), '\0');
    session.client_password.clear();

    // The ack is queued before the disconnect so the client learns why, rather than seeing
    // an unexplained close.
    send_logon_ack(session.connection_id, outcome, text);

    pubsub_itc_fw::ReactorControlCommand command(pubsub_itc_fw::ReactorControlCommand::CommandTag::Disconnect);
    command.connection_id_ = session.connection_id;
    get_reactor().enqueue_control_command(command);
}

void BinaryOrderGatewayThread::handle_authentication_challenge(const pubsub_itc_fw::EventMessage& message) {
    auto& arena_buffer = decode_arena_buffer();
    pubsub_itc_fw::BumpAllocator arena(arena_buffer.data(), arena_buffer.size());
    arena.reset();
    size_t bytes_consumed = 0;
    size_t arena_bytes_needed = 0;

    pubsub_itc_fw_app::AuthenticationChallengeView view{};
    if (!pubsub_itc_fw_app::decode(view, message.payload(), static_cast<size_t>(message.payload_size()), bytes_consumed, arena, arena_bytes_needed)) {
        PUBSUB_LOG_STR(get_logger(), pubsub_itc_fw::FwLogLevel::Error, "BinaryOrderGatewayThread: failed to decode AuthenticationChallenge -- dropping");
        release_pdu_payload(message);
        return;
    }
    const pubsub_itc_fw::ConnectionID auth_connection_id = message.connection_id();

    BinarySession* session_ptr = find_session_by_conn_id(static_cast<int32_t>(view.request_id));
    if (session_ptr == nullptr || !session_ptr->auth_pending) {
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Warning,
                   "BinaryOrderGatewayThread: AuthenticationChallenge request_id={} -- no matching pending session -- dropping", view.request_id);
        release_pdu_payload(message);
        return;
    }
    BinarySession& session = *session_ptr;

    const std::vector<uint8_t> server_nonce(view.server_nonce.data, view.server_nonce.data + view.server_nonce.size);
    const std::vector<uint8_t> salt(view.salt.data, view.salt.data + view.salt.size);
    const int32_t iterations = view.iterations;
    const int64_t request_id = view.request_id;
    release_pdu_payload(message);

    // The proof is derived here and the password never leaves this process, which is the
    // whole point of SCRAM: the service verifies without ever seeing it.
    static const std::string client_key_label = "Client Key";
    static const std::string server_key_label = "Server Key";

    const std::vector<uint8_t> auth_message =
        scram_crypto::compute_auth_message(session.comp_id, session.scram_client_nonce, server_nonce, salt.data(), salt.size(), iterations);
    const std::vector<uint8_t> salted_password = scram_crypto::pbkdf2_sha256(session.client_password, salt.data(), salt.size(), iterations);

    std::fill(session.client_password.begin(), session.client_password.end(), '\0');
    session.client_password.clear();
    session.client_password.shrink_to_fit();

    const std::vector<uint8_t> client_key = scram_crypto::hmac_sha256(salted_password.data(), salted_password.size(),
                                                                      reinterpret_cast<const uint8_t*>(client_key_label.data()), client_key_label.size());
    const std::vector<uint8_t> stored_key = scram_crypto::sha256(client_key.data(), client_key.size());
    const std::vector<uint8_t> client_signature = scram_crypto::hmac_sha256(stored_key.data(), stored_key.size(), auth_message.data(), auth_message.size());

    static constexpr size_t sha256_size = 32;
    std::vector<uint8_t> client_proof(sha256_size);
    for (size_t index = 0; index < sha256_size; ++index) {
        client_proof[index] = client_key[index] ^ client_signature[index];
    }

    const std::vector<uint8_t> server_key = scram_crypto::hmac_sha256(salted_password.data(), salted_password.size(),
                                                                      reinterpret_cast<const uint8_t*>(server_key_label.data()), server_key_label.size());
    session.scram_expected_server_signature = scram_crypto::hmac_sha256(server_key.data(), server_key.size(), auth_message.data(), auth_message.size());

    pubsub_itc_fw_app::AuthenticationProof proof{};
    proof.request_id = request_id;
    proof.client_proof = pubsub_itc_fw_app::BytesView{client_proof.data(), client_proof.size()};
    // Reply on the connection the challenge arrived on, so a primary and a secondary
    // service each see their own exchange through.
    send_pdu(auth_connection_id, pubsub_itc_fw_app::AuthenticationProof::message_pdu_id, 0, proof);

    PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info, "BinaryOrderGatewayThread: connection {} AuthenticationProof sent request_id={}",
               session.connection_id.get_value(), request_id);
}

void BinaryOrderGatewayThread::handle_authentication_result(const pubsub_itc_fw::EventMessage& message) {
    auto& arena_buffer = decode_arena_buffer();
    pubsub_itc_fw::BumpAllocator arena(arena_buffer.data(), arena_buffer.size());
    arena.reset();
    size_t bytes_consumed = 0;
    size_t arena_bytes_needed = 0;

    pubsub_itc_fw_app::AuthenticationResultView view{};
    if (!pubsub_itc_fw_app::decode(view, message.payload(), static_cast<size_t>(message.payload_size()), bytes_consumed, arena, arena_bytes_needed)) {
        PUBSUB_LOG_STR(get_logger(), pubsub_itc_fw::FwLogLevel::Error, "BinaryOrderGatewayThread: failed to decode AuthenticationResult -- dropping");
        release_pdu_payload(message);
        return;
    }

    BinarySession* session_ptr = find_session_by_conn_id(static_cast<int32_t>(view.request_id));
    if (session_ptr == nullptr || !session_ptr->auth_pending) {
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Warning,
                   "BinaryOrderGatewayThread: AuthenticationResult request_id={} -- no matching pending session -- dropping", view.request_id);
        release_pdu_payload(message);
        return;
    }
    BinarySession& session = *session_ptr;
    const pubsub_itc_fw_app::AuthenticationOutcome outcome = view.outcome;
    const std::vector<uint8_t> server_signature(view.server_signature.data, view.server_signature.data + view.server_signature.size);
    // The gateway types are text in the message's buffer, so whether they include "order" is decided before the buffer
    // is released, after which the reactor may write the next message to arrive into it.
    const bool permitted_to_use_an_order_gateway =
        std::find(view.gateway_types.begin(), view.gateway_types.end(), std::string_view("order")) != view.gateway_types.end();
    release_pdu_payload(message);

    session.auth_pending = false;
    session_deadlines_.remove(session.scram_auth_deadline);

    if (outcome != pubsub_itc_fw_app::AuthenticationOutcome::Granted) {
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Warning,
                   "BinaryOrderGatewayThread: connection {} authentication failed outcome={} -- refusing logon", session.connection_id.get_value(),
                   static_cast<int32_t>(outcome));
        refuse_logon(session, pubsub_itc_fw_app::LogonOutcome::AuthenticationFailed, "authentication failed");
        return;
    }

    // SCRAM is mutual: the service proves itself to the gateway as well. A wrong signature
    // means the far end does not hold the credential it claims to, so the session is
    // refused even though the outcome says granted.
    if (server_signature != session.scram_expected_server_signature) {
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Error, "BinaryOrderGatewayThread: connection {} ServerSignature mismatch -- refusing logon",
                   session.connection_id.get_value());
        refuse_logon(session, pubsub_itc_fw_app::LogonOutcome::AuthenticationFailed, "server signature mismatch");
        return;
    }

    // Authenticated, and the service has proved itself, so the session policy it sent can be
    // trusted and this is the point to act on it.

    // The comp id must be permitted to use an order gateway: its gateway types, held in the
    // database, must include "order". Every instance applies the same rule, so a member may
    // log on to any of them. A drop copy session's comp id is the case this refuses.
    if (!permitted_to_use_an_order_gateway) {
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Warning,
                   "BinaryOrderGatewayThread: connection {} comp_id='{}' logon refused -- the comp id is not permitted to use an order gateway "
                   "(its gateway types do not include \"order\")",
                   session.connection_id.get_value(), session.comp_id);
        refuse_logon(session, pubsub_itc_fw_app::LogonOutcome::NotPermittedToUseThisKindOfGateway, "comp id not permitted to use an order gateway");
        return;
    }

    // Cancel-on-disconnect for this comp id, provisioned in the database and delivered with
    // the authentication result. Absent leaves the optionals empty and the gateway's own
    // configured defaults apply.
    if (view.has_cancel_on_disconnect_enabled) {
        session.cancel_on_disconnect_enabled = view.cancel_on_disconnect_enabled;
    }
    if (view.has_cancel_on_disconnect_grace_period_seconds) {
        session.cancel_on_disconnect_grace_period_seconds = view.cancel_on_disconnect_grace_period_seconds;
    }

    // The comp id's limits on new orders, amends and cancels per second, applied to this session
    // for as long as it is open. The authentication service checks the range when it loads them,
    // so a value out of range here is a defect in the venue's own software, and the logon is
    // refused rather than the session being let in with limits nobody chose.
    fix_common::ThrottleLimits throttle_limits;
    throttle_limits.max_place_per_second = view.max_place_per_second;
    throttle_limits.max_amend_per_second = view.max_amend_per_second;
    throttle_limits.max_cancel_per_second = view.max_cancel_per_second;
    if (!throttle_limits.all_in_permitted_range()) {
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Error,
                   "BinaryOrderGatewayThread: connection {} comp_id='{}' logon refused -- throttle limits out of range: new orders={} amends={} cancels={} "
                   "(each must be from 0 to {})",
                   session.connection_id.get_value(), session.comp_id, throttle_limits.max_place_per_second, throttle_limits.max_amend_per_second,
                   throttle_limits.max_cancel_per_second, fix_common::ThrottleLimits::max_permitted_per_second);
        refuse_logon(session, pubsub_itc_fw_app::LogonOutcome::AuthenticationFailed, "session limits could not be applied");
        return;
    }
    session.throttles = fix_common::SessionThrottles(throttle_limits);
    // Logged for every logon, naming the numbers, for the reason given in the FIX gateway.
    PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info,
               "BinaryOrderGatewayThread: comp_id='{}' throttle limits per second for this session: new orders={} amends={} cancels={} (0 means no limit)",
               session.comp_id, throttle_limits.max_place_per_second, throttle_limits.max_amend_per_second, throttle_limits.max_cancel_per_second);

    session.logged_on = true;
    session.liveness.logged_on(session.heartbeat_interval_seconds);
    session.liveness_deadline = session_deadlines_.add(liveness_check_interval, session.connection_id.get_value());
    progress_metrics_.count_session_established();
    PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info, "BinaryOrderGatewayThread: connection {} authenticated and logged on as '{}'",
               session.connection_id.get_value(), session.comp_id);

    // Tell the sequencer where this session now lives, so reports for orders it placed
    // reach it here -- including orders placed through a connection, or an instance, that
    // no longer exists.
    announce_session_bound(session);

    // Back inside its grace period: the orders this comp id left resting stay resting.
    if (reclaim_grace_session(session.comp_id)) {
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info,
                   "BinaryOrderGatewayThread: comp_id='{}' reconnected within the grace period -- the venue leaves its orders resting", session.comp_id);
    }
    send_logon_ack(session.connection_id, pubsub_itc_fw_app::LogonOutcome::Accepted, {});
    // Told at once what the venue is doing, as the FIX gateway tells a member that logs on (trading_day_plan.md, 4.2).
    if (trading_session_.has_value()) {
        send_trading_session_status(session.connection_id, {});
    }
    // Asked after the SessionBound, down the same connections, so each sequencer has bound the session before it reads
    // the request.
    ask_for_reports(session);
}

BinarySession* BinaryOrderGatewayThread::find_session_by_conn_id(int32_t connection_id_value) {
    auto it = sessions_.find(connection_id_value);
    return it == sessions_.end() ? nullptr : &it->second;
}

void BinaryOrderGatewayThread::handle_new_order_single(BinarySession& session, const pubsub_itc_fw::EventMessage& message) {
    ++orders_received_;
    progress_metrics_.count_order_received();
    PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Debug, "GW-NOS-RECV connection={} bytes={} comp_id={}", session.connection_id.get_value(),
               message.payload_size(), session.comp_id);

    // The order is decoded to be checked, as the FIX gateway parses and checks every order. The
    // bytes passed on are still the ones the member sent.
    pubsub_itc_fw_app::NewOrderSingleView order{};
    if (!decode_command(order, message) || order.cl_ord_id.empty()) {
        // A refusal has to name the order by its ClOrdID, and this one cannot be read or has none,
        // so it cannot be answered. Info: the fault is the member's, and the venue has handled it.
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info,
                   "BinaryOrderGatewayThread: connection {} comp_id='{}' NewOrderSingle could not be decoded, or has no ClOrdID, so it cannot be "
                   "answered -- dropping",
                   session.connection_id.get_value(), session.comp_id);
        release_pdu_payload(message);
        return;
    }

    // The member's own bytes are what is passed on, and they may hold more than the fields decoded from them, so their
    // size is checked as well as each field's (BUG-0324).
    if (const std::string_view too_large = message_too_large(message); !too_large.empty()) {
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info, "BinaryOrderGatewayThread: connection {} NewOrderSingle ClOrdID={} refused: {}",
                   session.connection_id.get_value(), order.cl_ord_id, too_large);
        refuse_new_order(session, order, too_large);
        release_pdu_payload(message);
        return;
    }
    const CommandFieldLimits limits{static_cast<size_t>(config_.max_symbol_length), static_cast<size_t>(config_.max_order_qty_length),
                                    config_.order_field_limits};
    const std::string_view invalid = check_new_order(order, limits, command_refusal_text_);
    if (!invalid.empty()) {
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info, "BinaryOrderGatewayThread: connection {} NewOrderSingle ClOrdID={} refused: {}",
                   session.connection_id.get_value(), order.cl_ord_id, invalid);
        refuse_new_order(session, order, invalid);
        release_pdu_payload(message);
        return;
    }

    // Refused by the phase before anything else about the venue, by the rule the sequencer refuses by (R-0171).
    if (const std::optional<pubsub_itc_fw_app::CommandRefusedReason> phase_refusal = refusal_by_phase(); phase_refusal.has_value()) {
        ++orders_refused_;
        progress_metrics_.count_order_refused();
        const fix_common::SequencerRefusalAnswer answer = fix_common::answer_to_sequencer_refusal(*phase_refusal);
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Debug, "BinaryOrderGatewayThread: connection {} NewOrderSingle ClOrdID={} refused by the phase: {}",
                   session.connection_id.get_value(), order.cl_ord_id, answer.text);
        refuse_new_order(session, order, answer.text, answer.order_reason);
        release_pdu_payload(message);
        return;
    }

    const std::string_view unavailable = venue_refusal(fix_common::ThrottledCommand::Place);
    if (!unavailable.empty()) {
        ++orders_refused_;
        progress_metrics_.count_order_refused();
        // Debug: the condition is logged once, when it changes, in handle_order_acceptance, and a
        // line per refused order would flood the log for the whole outage.
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Debug, "BinaryOrderGatewayThread: connection {} NewOrderSingle ClOrdID={} refused: {}",
                   session.connection_id.get_value(), order.cl_ord_id, unavailable);
        // Refused because trading is halted: ExchangeClosed, as the matching engine says when it refuses an order for that.
        refuse_new_order(session, order, unavailable,
                         venue_halted() ? pubsub_itc_fw_app::OrdRejReason::ExchangeClosed : pubsub_itc_fw_app::OrdRejReason::Other);
        release_pdu_payload(message);
        return;
    }

    // Checked last, immediately before the order is passed on, so that only an order the venue
    // would otherwise accept counts towards the session's limit.
    if (!admit_throttled_command(session, fix_common::ThrottledCommand::Place)) {
        refuse_new_order(session, order, session.throttles.refusal_text(fix_common::ThrottledCommand::Place));
        release_pdu_payload(message);
        return;
    }
    const fix_common::GatewayRefusal refusal =
        forward_order_in_envelope(static_cast<int16_t>(pubsub_itc_fw_app::PduId::PduIdTag::NewOrderSingle), message.payload(),
                                  static_cast<size_t>(message.payload_size()), session, order.cl_ord_id);
    if (refusal == fix_common::GatewayRefusal::StoreFull) {
        // So many commands wait for an answer that the venue is not answering them. Refused with a
        // reply, never dropped.
        refuse_new_order(session, order, "the venue is busy: too many commands are waiting to be answered");
    } else if (refusal == fix_common::GatewayRefusal::IdentifierHeldUnanswered) {
        // Info: the member's mistake, which the gateway handles correctly.
        ++orders_refused_;
        progress_metrics_.count_order_refused();
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info,
                   "BinaryOrderGatewayThread: connection {} comp_id='{}' NewOrderSingle ClOrdID={} refused: a command with this ClOrdID is already "
                   "waiting for its answer",
                   session.connection_id.get_value(), session.comp_id, order.cl_ord_id);
        refuse_new_order(session, order, fix_common::identifier_already_used_text, pubsub_itc_fw_app::OrdRejReason::DuplicateOrder);
    }
    release_pdu_payload(message);
}

void BinaryOrderGatewayThread::handle_order_cancel_request(BinarySession& session, const pubsub_itc_fw::EventMessage& message) {
    pubsub_itc_fw_app::OrderCancelRequestView request{};
    if (!decode_command(request, message) || request.cl_ord_id.empty()) {
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info,
                   "BinaryOrderGatewayThread: connection {} comp_id='{}' OrderCancelRequest could not be decoded, or has no ClOrdID, so it cannot be "
                   "answered -- dropping",
                   session.connection_id.get_value(), session.comp_id);
        release_pdu_payload(message);
        return;
    }

    if (const std::string_view too_large = message_too_large(message); !too_large.empty()) {
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info, "BinaryOrderGatewayThread: connection {} OrderCancelRequest ClOrdID={} refused: {}",
                   session.connection_id.get_value(), request.cl_ord_id, too_large);
        refuse_cancel(session, request, fix_common::RefusalReason::ValueIncorrect, too_large);
        release_pdu_payload(message);
        return;
    }
    const CommandFieldLimits limits{static_cast<size_t>(config_.max_symbol_length), static_cast<size_t>(config_.max_order_qty_length),
                                    config_.order_field_limits};
    const CancelRefusal invalid = check_cancel(request, limits, command_refusal_text_);
    if (invalid.refused()) {
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info,
                   "BinaryOrderGatewayThread: connection {} OrderCancelRequest ClOrdID={} OrigClOrdID={} refused: {}", session.connection_id.get_value(),
                   request.cl_ord_id, request.orig_cl_ord_id, invalid.reason);
        refuse_cancel(session, request, invalid.kind, invalid.reason, invalid.field);
        release_pdu_payload(message);
        return;
    }

    // Refused by the phase, as a new order is (R-0171).
    if (const std::optional<pubsub_itc_fw_app::CommandRefusedReason> phase_refusal = refusal_by_phase(); phase_refusal.has_value()) {
        ++cancels_refused_;
        const fix_common::SequencerRefusalAnswer answer = fix_common::answer_to_sequencer_refusal(*phase_refusal);
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Debug,
                   "BinaryOrderGatewayThread: connection {} OrderCancelRequest ClOrdID={} OrigClOrdID={} refused by the phase: {}",
                   session.connection_id.get_value(), request.cl_ord_id, request.orig_cl_ord_id, answer.text);
        refuse_cancel(session, request, answer.cancel_reason, answer.text);
        release_pdu_payload(message);
        return;
    }

    const std::string_view unavailable = venue_refusal(fix_common::ThrottledCommand::Cancel);
    if (!unavailable.empty()) {
        ++cancels_refused_;
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Debug,
                   "BinaryOrderGatewayThread: connection {} OrderCancelRequest ClOrdID={} OrigClOrdID={} refused: {}", session.connection_id.get_value(),
                   request.cl_ord_id, request.orig_cl_ord_id, unavailable);
        refuse_cancel(session, request, fix_common::RefusalReason::VenueUnavailable, unavailable);
        release_pdu_payload(message);
        return;
    }

    if (!admit_throttled_command(session, fix_common::ThrottledCommand::Cancel)) {
        refuse_cancel(session, request, fix_common::RefusalReason::ThrottleLimitExceeded, session.throttles.refusal_text(fix_common::ThrottledCommand::Cancel));
        release_pdu_payload(message);
        return;
    }
    const fix_common::GatewayRefusal refusal =
        forward_order_in_envelope(static_cast<int16_t>(pubsub_itc_fw_app::PduId::PduIdTag::OrderCancelRequest), message.payload(),
                                  static_cast<size_t>(message.payload_size()), session, request.cl_ord_id, request.orig_cl_ord_id);
    if (refusal == fix_common::GatewayRefusal::StoreFull) {
        refuse_cancel(session, request, fix_common::RefusalReason::VenueUnavailable, "the venue is busy: too many commands are waiting to be answered");
    } else if (refusal == fix_common::GatewayRefusal::IdentifierHeldUnanswered) {
        ++cancels_refused_;
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info,
                   "BinaryOrderGatewayThread: connection {} comp_id='{}' OrderCancelRequest ClOrdID={} OrigClOrdID={} refused: a command with this "
                   "ClOrdID is already waiting for its answer",
                   session.connection_id.get_value(), session.comp_id, request.cl_ord_id, request.orig_cl_ord_id);
        refuse_cancel(session, request, fix_common::RefusalReason::Other, fix_common::identifier_already_used_text);
    }
    release_pdu_payload(message);
}

std::string_view BinaryOrderGatewayThread::message_too_large(const pubsub_itc_fw::EventMessage& message) {
    const auto size = static_cast<size_t>(message.payload_size());
    if (size <= fix_order_limits::max_order_message_bytes) {
        return {};
    }
    return detail::write_reason(command_refusal_text_, "the message is {} bytes, more than the {} accepted", size, fix_order_limits::max_order_message_bytes);
}

template <typename ViewType> bool BinaryOrderGatewayThread::decode_command(ViewType& view, const pubsub_itc_fw::EventMessage& message) {
    for (;;) {
        pubsub_itc_fw::BumpAllocator arena(command_decode_arena_.data(), command_decode_arena_.size());
        size_t bytes_consumed = 0;
        size_t arena_bytes_needed = 0;
        if (pubsub_itc_fw_app::decode(view, message.payload(), static_cast<size_t>(message.payload_size()), bytes_consumed, arena, arena_bytes_needed)) {
            return true;
        }
        // Refused for want of room, not for being malformed: grow and try again, up to the ceiling.
        if (arena_bytes_needed <= command_decode_arena_.size() || arena_bytes_needed > max_command_decode_arena_size) {
            return false;
        }
        command_decode_arena_.resize(arena_bytes_needed);
    }
}

bool BinaryOrderGatewayThread::sequencer_connected() const {
    return sequencer_primary_connection_id_.get_value() != 0 || (config_.ha_enabled && sequencer_secondary_connection_id_.get_value() != 0);
}

bool BinaryOrderGatewayThread::venue_halted() const {
    return sequencer_connected() && !venue_accepting_orders_ &&
           (venue_refusal_reason_ == pubsub_itc_fw_app::OrderAcceptanceReason::RecoveryTooLong ||
            venue_refusal_reason_ == pubsub_itc_fw_app::OrderAcceptanceReason::Halted);
}

std::string_view BinaryOrderGatewayThread::venue_refusal(fix_common::ThrottledCommand command) const {
    // The same conditions, and the same texts, as the FIX gateway's.
    if (!sequencer_connected()) {
        return "Sequencer unavailable";
    }
    if (!venue_accepting_orders_ && venue_refusal_reason_ == pubsub_itc_fw_app::OrderAcceptanceReason::RecoveryTooLong) {
        return command == fix_common::ThrottledCommand::Place
                   ? "Venue is halted: no matching engine could be trading within the time the venue recovers by itself"
                   : "Venue is halted while it recovers and cannot process cancels now. The order is unchanged";
    }
    if (!venue_accepting_orders_ && venue_refusal_reason_ == pubsub_itc_fw_app::OrderAcceptanceReason::Halted) {
        // The engine carries out cancels while trading is halted, so only new orders are refused.
        return command == fix_common::ThrottledCommand::Place ? "Venue is halted: new orders are refused until the halt is lifted; cancels are carried out"
                                                              : std::string_view{};
    }
    if (!venue_accepting_orders_) {
        return command == fix_common::ThrottledCommand::Place ? "Venue is not accepting orders: no matching engine available"
                                                              : "Venue cannot process cancels: no matching engine available. The order is unchanged";
    }
    return {};
}

void BinaryOrderGatewayThread::handle_order_acceptance(const pubsub_itc_fw::EventMessage& message) {
    auto& arena_buffer = decode_arena_buffer();
    pubsub_itc_fw::BumpAllocator arena(arena_buffer.data(), arena_buffer.size());
    size_t bytes_consumed = 0;
    size_t arena_bytes_needed = 0;
    pubsub_itc_fw_app::OrderAcceptanceView view{};
    if (!pubsub_itc_fw_app::decode(view, message.payload(), static_cast<size_t>(message.payload_size()), bytes_consumed, arena, arena_bytes_needed)) {
        PUBSUB_LOG_STR(get_logger(), pubsub_itc_fw::FwLogLevel::Error, "BinaryOrderGatewayThread: failed to decode OrderAcceptance -- dropping");
        return;
    }
    // A higher epoch than any before means a new sequencer instance leads. The commands still held
    // unanswered may never have reached any log, so each is sent again. That includes the first epoch
    // seen, when commands are held: this gateway accepts commands before any leader has announced
    // itself, and a sequencer that does not yet lead discards them, as a follower does.
    if (view.has_leader_epoch && view.leader_epoch > highest_leader_epoch_seen_) {
        const bool first_seen = highest_leader_epoch_seen_ == 0;
        highest_leader_epoch_seen_ = view.leader_epoch;
        if (unanswered_commands_.has_value()) {
            unanswered_commands_->on_new_leader(view.leader_epoch, first_seen);
        }
        ask_again_for_members_behind();
    }
    // Only the leader sends this, so it says the leader is on this connection.
    if (unanswered_commands_.has_value()) {
        unanswered_commands_->on_leader_heard(message.connection_id());
    }
    note_trading_session(fix_common::TradingSessionState{view.day_started, view.trading_day, view.phase, view.halted});
    if (view.accepting == venue_accepting_orders_ && view.reason == venue_refusal_reason_) {
        // Logged on the change, not on each arrival: the sequencer repeats this while the venue is degraded.
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Debug, "BinaryOrderGatewayThread: OrderAcceptance unchanged accepting={}", view.accepting);
        return;
    }
    venue_accepting_orders_ = view.accepting;
    venue_refusal_reason_ = view.reason;
    if (view.accepting) {
        PUBSUB_LOG_STR(get_logger(), pubsub_itc_fw::FwLogLevel::Info, "BinaryOrderGatewayThread: the venue is accepting orders again");
        return;
    }
    if (view.reason == pubsub_itc_fw_app::OrderAcceptanceReason::RecoveryTooLong) {
        PUBSUB_LOG_STR(get_logger(), pubsub_itc_fw::FwLogLevel::Warning,
                       "BinaryOrderGatewayThread: the venue is halted -- no matching engine could be trading within the time it recovers by itself. "
                       "New orders and cancels are refused, saying so, until a matching engine trades again; after that new orders are refused "
                       "until a person lifts the halt");
        return;
    }
    if (view.reason == pubsub_itc_fw_app::OrderAcceptanceReason::Halted) {
        PUBSUB_LOG_STR(get_logger(), pubsub_itc_fw::FwLogLevel::Warning,
                       "BinaryOrderGatewayThread: trading is halted -- new orders are refused, saying so, and cancels are passed on, because the "
                       "matching engine carries them out while trading is halted. A person lifts the halt");
        return;
    }
    // Warning rather than Error, as in the FIX gateway: nothing is lost, and refusing is the
    // correct response to the condition.
    PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Warning,
               "BinaryOrderGatewayThread: the venue is no longer accepting orders -- no matching engine has led for {}s, and {} order(s) and cancel(s) "
               "are held until one does. New orders and cancels are refused until it is",
               view.no_engine_for_seconds, view.held_order_count);
}

std::optional<pubsub_itc_fw_app::CommandRefusedReason> BinaryOrderGatewayThread::refusal_by_phase() const {
    if (!trading_session_.has_value()) {
        return std::nullopt;
    }
    return fix_common::refusal_by_phase(trading_session_->day_started, trading_session_->phase);
}

void BinaryOrderGatewayThread::note_trading_session(const fix_common::TradingSessionState& told) {
    if (trading_session_.has_value() && *trading_session_ == told) {
        return;
    }
    trading_session_ = told;
    int32_t members_told = 0;
    for (const auto& [connection_id_value, session] : sessions_) {
        if (session.logged_on) {
            send_trading_session_status(session.connection_id, {});
            ++members_told;
        }
    }
    PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info,
               "BinaryOrderGatewayThread: the venue is now in {} -- {} logged-on member(s) sent TradingSessionStatus; orders and cancels are {}",
               fix_common::session_status_text(told), members_told,
               refusal_by_phase().has_value() ? "refused" : "passed on, unless refused for another reason");
    note_phase_for_the_end_of_day(told);
}

void BinaryOrderGatewayThread::note_phase_for_the_end_of_day(const fix_common::TradingSessionState& told) {
    if (!told.day_started || last_phase_recorded_ == told.phase) {
        return;
    }
    last_state_.record(told.phase);
    last_phase_recorded_ = told.phase;
    if (told.phase != pubsub_itc_fw_app::TradingPhase::EndOfDayEnd) {
        return;
    }
    // Members already know the session is closed, from the TradingSessionStatus sent at the close; the Logout tells them
    // why their connection is about to end. The connections close when the gateway stops, once the Logouts are written.
    pubsub_itc_fw_app::Logout logout{};
    const std::string text = fmt::format("The trading day {} has ended", told.trading_day);
    logout.text = text;
    int32_t members_logged_out = 0;
    for (const auto& [connection_id_value, session] : sessions_) {
        if (session.logged_on) {
            send_pdu(session.connection_id, pubsub_itc_fw_app::Logout::message_pdu_id, 0, logout);
            ++members_logged_out;
        }
    }
    PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info,
               "BinaryOrderGatewayThread: the end-of-day end of trading day {} -- {} logged-on member(s) sent Logout saying the trading day has ended; "
               "stopping for the end of day",
               told.trading_day, members_logged_out);
    // The next start must find the end on the disk, or the component would take itself to have the day still to do.
    last_state_.wait_until_written();
    stop_for_end_of_day(fmt::format("the end-of-day end of trading day {}, every member logged out", told.trading_day));
}

void BinaryOrderGatewayThread::send_trading_session_status(const pubsub_itc_fw::ConnectionID& connection_id, std::string_view request_id) {
    pubsub_itc_fw_app::TradingSessionStatus status{};
    status.unsolicited = request_id.empty();
    if (!request_id.empty()) {
        status.has_request_id = true;
        status.request_id = request_id;
    }
    std::string text;
    if (!trading_session_.has_value()) {
        // Only in answer to a request: nothing is sent unasked until the sequencer has said what the venue is doing.
        status.state = pubsub_itc_fw_app::TradingSessionState::Unknown;
        text = "the gateway has not yet been told what the venue is doing";
    } else {
        status.state = static_cast<pubsub_itc_fw_app::TradingSessionState>(static_cast<char>(fix_common::session_status(*trading_session_)) - '0');
        status.day_started = trading_session_->day_started;
        status.trading_day = trading_session_->trading_day;
        status.phase = trading_session_->day_started ? static_cast<int32_t>(trading_session_->phase) : 0;
        status.halted = trading_session_->halted;
        text = fix_common::session_status_text(*trading_session_);
    }
    status.text = text;
    send_pdu(connection_id, pubsub_itc_fw_app::TradingSessionStatus::message_pdu_id, 0, status);
}

void BinaryOrderGatewayThread::handle_trading_session_status_request(BinarySession& session, const pubsub_itc_fw::EventMessage& message) {
    auto& arena_buffer = decode_arena_buffer();
    pubsub_itc_fw::BumpAllocator arena(arena_buffer.data(), arena_buffer.size());
    size_t bytes_consumed = 0;
    size_t arena_bytes_needed = 0;
    pubsub_itc_fw_app::TradingSessionStatusRequestView request{};
    if (!pubsub_itc_fw_app::decode(request, message.payload(), static_cast<size_t>(message.payload_size()), bytes_consumed, arena, arena_bytes_needed)) {
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info,
                   "BinaryOrderGatewayThread: connection {} comp_id='{}' TradingSessionStatusRequest could not be decoded -- dropping",
                   session.connection_id.get_value(), session.comp_id);
        release_pdu_payload(message);
        return;
    }
    PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info, "BinaryOrderGatewayThread: connection {} comp_id='{}' TradingSessionStatusRequest request_id={}",
               session.connection_id.get_value(), session.comp_id, request.request_id);
    // An empty request_id would make the answer look unsolicited, so it is answered as "-".
    const std::string request_id(request.request_id.empty() ? std::string_view("-") : request.request_id);
    release_pdu_payload(message);
    send_trading_session_status(session.connection_id, request_id);
}

fix_common::GatewayRefusal BinaryOrderGatewayThread::forward_order_in_envelope(int16_t inner_pdu_id, const uint8_t* payload, size_t size,
                                                                               const BinarySession& session, std::string_view cl_ord_id,
                                                                               std::string_view orig_cl_ord_id) {
    pubsub_itc_fw_app::WalRecord envelope{};
    envelope.pdu_id = inner_pdu_id;
    envelope.payload.data = payload;
    envelope.payload.size = size;
    // The sequencer stamps seq_no and wall_time_ns; both are left zero here.
    envelope.has_gateway_session_connection_id = true;
    envelope.gateway_session_connection_id = session.connection_id.get_value();
    envelope.has_origin_gateway_id = true;
    envelope.origin_gateway_id = gateway_ids::binary_order_gateway;
    envelope.has_gateway_instance_id = true;
    envelope.gateway_instance_id = config_.instance_id;
    // When this order was taken off the client connection. The sequencer remembers it
    // against the order's seq_no and returns it on the acknowledging ER, which is what lets
    // this gateway measure the whole round trip without keeping any per-order state.
    envelope.has_gateway_ingress_ns = (current_pdu_ingress_ns_ != 0);
    envelope.gateway_ingress_ns = current_pdu_ingress_ns_;
    // The command's ClOrdID, so the sequencer can keep its record of the identifiers in its log
    // without decoding the command (docs/availability/commands_during_a_change_of_leader.md, 3.4).
    envelope.has_cl_ord_id = !cl_ord_id.empty();
    envelope.cl_ord_id = cl_ord_id;
    // On a cancel, the ClOrdID of the order it cancels, so that the sequencer can check the cancel against that order's
    // entry in its record (docs/availability/the_record_of_commands_never_stops_trading.md, section 3.2).
    envelope.has_orig_cl_ord_id = !orig_cl_ord_id.empty();
    envelope.orig_cl_ord_id = orig_cl_ord_id;
    if (!session.comp_id.empty()) {
        envelope.has_sender_comp_id = true;
        envelope.sender_comp_id = session.comp_id;
    }

    // The gateway's own cost: decoding the client's bytes, validating the fields and
    // building this envelope. This is the part of the round trip that differs between the
    // two protocols; everything after it is work they share. Recorded for a NewOrderSingle
    // only, which is the population the round-trip histogram measures, so the two can be
    // read against each other without correcting for message mix.
    //
    // Skipped without an ingress stamp, on the same reasoning as the round trip: a cancel
    // this gateway invented when a client disconnected had nobody waiting on it.
    if (inner_pdu_id == static_cast<int16_t>(pubsub_itc_fw_app::PduId::PduIdTag::NewOrderSingle) && current_pdu_ingress_ns_ != 0) {
        const int64_t ingress_to_forward_ns = config_.wall_clock->now_ns() - current_pdu_ingress_ns_;
        if (ingress_to_forward_ns >= 0) {
            order_ingress_to_forward_histogram_.observe(static_cast<double>(ingress_to_forward_ns));
        }
    }

    // A copy is kept until a report answers the command, so that it can be sent again to a new
    // sequencer leader (docs/availability/commands_during_a_change_of_leader.md, section 3.1).
    const fix_common::GatewayRefusal refusal = keep_until_answered(envelope, session.comp_id, cl_ord_id);
    if (refusal != fix_common::GatewayRefusal::None) {
        return refusal;
    }
    forward_envelope_to_sequencers(envelope);
    return fix_common::GatewayRefusal::None;
}

void BinaryOrderGatewayThread::announce_session_bound(const BinarySession& session) {
    if (session.comp_id.empty()) {
        return;
    }
    pubsub_itc_fw_app::SessionBound bound{};
    bound.comp_id = session.comp_id;
    bound.gateway_protocol_id = gateway_ids::binary_order_gateway;
    bound.gateway_instance_id = config_.instance_id;
    bound.gateway_session_connection_id = session.connection_id.get_value();
    // The member's instruction for its resting orders when its connection ends, as far as this gateway was told it,
    // so that the sequencer keeps it with the session.
    bound.has_cancel_on_disconnect_enabled = session.cancel_on_disconnect_enabled.has_value();
    bound.cancel_on_disconnect_enabled = session.cancel_on_disconnect_enabled.value_or(false);
    bound.has_cancel_on_disconnect_grace_period_seconds = session.cancel_on_disconnect_grace_period_seconds.has_value();
    bound.cancel_on_disconnect_grace_period_seconds = session.cancel_on_disconnect_grace_period_seconds.value_or(0);
    // What this gateway applies to a member that has not said, which the sequencer applies when it carries the
    // instruction out.
    bound.default_cancel_on_disconnect_enabled = config_.cancel_on_disconnect_enabled;
    bound.default_cancel_on_disconnect_grace_period_seconds = static_cast<int32_t>(config_.cancel_on_disconnect_grace_period.count());
    forward_pdu_to_sequencers(pubsub_itc_fw_app::SessionBound::message_pdu_id, bound);
    PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info, "BinaryOrderGatewayThread: announced session comp_id='{}' bound to instance {} connection {}",
               session.comp_id, config_.instance_id, session.connection_id.get_value());
}

void BinaryOrderGatewayThread::announce_sessions_on_new_link(const pubsub_itc_fw::ConnectionID& sequencer_connection_id) {
#ifdef PUBSUB_ITC_FW_THREAD_CHECKS
    sessions_owner_.check();
#endif
    int32_t announced = 0;
    for (const auto& [connection_id, session] : sessions_) {
        if (!session.logged_on || session.comp_id.empty()) {
            continue;
        }
        pubsub_itc_fw_app::SessionBound bound{};
        bound.comp_id = session.comp_id;
        bound.gateway_protocol_id = gateway_ids::binary_order_gateway;
        bound.gateway_instance_id = config_.instance_id;
        bound.gateway_session_connection_id = session.connection_id.get_value();
        // The member's instruction for its resting orders when its connection ends, as far as this gateway was told it,
        // so that the sequencer keeps it with the session.
        bound.has_cancel_on_disconnect_enabled = session.cancel_on_disconnect_enabled.has_value();
        bound.cancel_on_disconnect_enabled = session.cancel_on_disconnect_enabled.value_or(false);
        bound.has_cancel_on_disconnect_grace_period_seconds = session.cancel_on_disconnect_grace_period_seconds.has_value();
        bound.cancel_on_disconnect_grace_period_seconds = session.cancel_on_disconnect_grace_period_seconds.value_or(0);
        // What this gateway applies to a member that has not said, which the sequencer applies when it carries the
        // instruction out.
        bound.default_cancel_on_disconnect_enabled = config_.cancel_on_disconnect_enabled;
        bound.default_cancel_on_disconnect_grace_period_seconds = static_cast<int32_t>(config_.cancel_on_disconnect_grace_period.count());
        bound.still_connected = true;
        send_pdu(sequencer_connection_id, pubsub_itc_fw_app::SessionBound::message_pdu_id, 0, bound);
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info,
                   "BinaryOrderGatewayThread: sequencer connection {} came up -- announced again that comp_id='{}' is still connected here, connection {}",
                   sequencer_connection_id.get_value(), session.comp_id, session.connection_id.get_value());
        ++announced;
    }
    // The end of the announcements, sent even when there were none, so that the sequencer knows it has been told of
    // every session this instance holds.
    pubsub_itc_fw_app::SessionsAnnounced done{};
    done.gateway_protocol_id = gateway_ids::binary_order_gateway;
    done.gateway_instance_id = config_.instance_id;
    done.sessions_announced = announced;
    send_pdu(sequencer_connection_id, pubsub_itc_fw_app::SessionsAnnounced::message_pdu_id, 0, done);
    // A request, or word that a batch was taken, may have been lost with the earlier connection.
    ask_again_for_members_behind();
}

void BinaryOrderGatewayThread::announce_sessions_when_due(const pubsub_itc_fw::ConnectionID& sequencer_connection_id, pubsub_itc_fw::TimerID delay_timer_id) {
    // A test can delay the announcements, to make a sequencer lead before it has been told of the sessions.
    if (config_.test_events.delay_session_announcements_ms > 0) {
        start_timer(delay_timer_id, std::chrono::milliseconds{config_.test_events.delay_session_announcements_ms});
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info,
                   "BinaryOrderGatewayThread: sequencer connection {} came up -- announcing the sessions in {} ms, as the test asked",
                   sequencer_connection_id.get_value(), config_.test_events.delay_session_announcements_ms);
        return;
    }
    announce_sessions_on_new_link(sequencer_connection_id);
}

void BinaryOrderGatewayThread::announce_session_unbound(const BinarySession& session) {
    // Only a session that was announced needs unannouncing. A connection that dies before
    // it logs on never had an identity, so there is nothing to unbind.
    if (!session.logged_on || session.comp_id.empty()) {
        return;
    }
    pubsub_itc_fw_app::SessionUnbound unbound{};
    unbound.comp_id = session.comp_id;
    unbound.gateway_protocol_id = gateway_ids::binary_order_gateway;
    unbound.gateway_instance_id = config_.instance_id;
    unbound.gateway_session_connection_id = session.connection_id.get_value();
    // How far the member was served is not said: the member itself says it when it logs on again.
    unbound.has_last_report_delivered = false;
    // The binary protocol has no Logout, so a session always ends as a dropped connection does.
    unbound.logged_out = false;
    forward_pdu_to_sequencers(pubsub_itc_fw_app::SessionUnbound::message_pdu_id, unbound);
    PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info, "BinaryOrderGatewayThread: announced session comp_id='{}' unbound from instance {} connection {}",
               session.comp_id, config_.instance_id, session.connection_id.get_value());
}

void BinaryOrderGatewayThread::forward_envelope_to_sequencers(const pubsub_itc_fw_app::WalRecord& envelope) {
    if (sequencer_primary_connection_id_.get_value() != 0) {
        // A member is waiting for this: it is the order on its way to be matched.
        send_pdu(sequencer_primary_connection_id_, pubsub_itc_fw_app::WalRecord::message_pdu_id, 0, envelope,
                 pubsub_itc_fw::SendLatencyClass{pubsub_itc_fw::SendLatencyClass::Waited});
    } else {
        PUBSUB_LOG_STR(get_logger(), pubsub_itc_fw::FwLogLevel::Warning,
                       "BinaryOrderGatewayThread: primary sequencer not connected -- order not forwarded to primary");
    }
    if (config_.ha_enabled) {
        if (sequencer_secondary_connection_id_.get_value() != 0) {
            send_pdu(sequencer_secondary_connection_id_, pubsub_itc_fw_app::WalRecord::message_pdu_id, 0, envelope,
                     pubsub_itc_fw::SendLatencyClass{pubsub_itc_fw::SendLatencyClass::Waited});
        } else {
            PUBSUB_LOG_STR(get_logger(), pubsub_itc_fw::FwLogLevel::Warning,
                           "BinaryOrderGatewayThread: secondary sequencer not connected -- order not forwarded to secondary");
        }
    }
}

void BinaryOrderGatewayThread::handle_command_refused(const pubsub_itc_fw::EventMessage& message) {
    auto& arena_buffer = decode_arena_buffer();
    pubsub_itc_fw::BumpAllocator arena(arena_buffer.data(), arena_buffer.size());
    arena.reset();
    size_t bytes_consumed = 0;
    size_t arena_bytes_needed = 0;

    pubsub_itc_fw_app::CommandRefusedView view{};
    if (!pubsub_itc_fw_app::decode(view, message.payload(), static_cast<size_t>(message.payload_size()), bytes_consumed, arena, arena_bytes_needed)) {
        PUBSUB_LOG_STR(get_logger(), pubsub_itc_fw::FwLogLevel::Error, "BinaryOrderGatewayThread: failed to decode CommandRefused -- dropping");
        return;
    }

    // The refusal answers the command, whether or not the member can still be told: the venue has decided it, and it
    // is not sent again to a new leader.
    if (unanswered_commands_.has_value()) {
        static_cast<void>(unanswered_commands_->answered(view.sender_comp_id, view.cl_ord_id));
    }

    BinarySession* session = find_session_by_conn_id(view.gateway_session_connection_id);
    if (session == nullptr || session->comp_id != view.sender_comp_id) {
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info,
                   "BinaryOrderGatewayThread: the sequencer refused comp_id='{}' ClOrdID={}, whose ClOrdID was first used by record {}, but the member is "
                   "no longer connected on connection {} -- it cannot be told",
                   view.sender_comp_id, view.cl_ord_id, view.first_seq_no, view.gateway_session_connection_id);
        return;
    }

    const auto [command, why_not] = fix_common::decode_refused_command(view, arena);
    const fix_common::SequencerRefusalAnswer refusal = fix_common::answer_to_sequencer_refusal(view.reason);
    if (!command.has_value()) {
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Warning,
                   "BinaryOrderGatewayThread: CommandRefused for comp_id='{}' ClOrdID={}: {} -- the member is not told", view.sender_comp_id, view.cl_ord_id,
                   why_not);
        return;
    }
    if (command->kind == fix_common::RefusedCommand::Kind::NewOrder) {
        ++orders_refused_;
        progress_metrics_.count_order_refused();
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info,
                   "BinaryOrderGatewayThread: connection {} comp_id='{}' NewOrderSingle ClOrdID={} refused by the sequencer ({}): {} (record {})",
                   session->connection_id.get_value(), session->comp_id, command->order.cl_ord_id, pubsub_itc_fw_app::to_string(view.reason), refusal.text,
                   view.first_seq_no);
        refuse_new_order(*session, command->order, refusal.text, refusal.order_reason);
        return;
    }
    ++cancels_refused_;
    PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info,
               "BinaryOrderGatewayThread: connection {} comp_id='{}' OrderCancelRequest ClOrdID={} OrigClOrdID={} refused by the sequencer ({}): {} "
               "(record {})",
               session->connection_id.get_value(), session->comp_id, command->cancel.cl_ord_id, command->cancel.orig_cl_ord_id,
               pubsub_itc_fw_app::to_string(view.reason), refusal.text, view.first_seq_no);
    refuse_cancel(*session, command->cancel, refusal.cancel_reason, refusal.text);
}

void BinaryOrderGatewayThread::handle_execution_report(const pubsub_itc_fw::EventMessage& message) {
    // The sequencer says whether the venue is accepting orders on the same connection it sends
    // reports on, because that is the connection it holds to every gateway.
    if (message.pdu_id() == pubsub_itc_fw_app::OrderAcceptance::message_pdu_id) {
        handle_order_acceptance(message);
        release_pdu_payload(message);
        return;
    }
    if (message.pdu_id() == pubsub_itc_fw_app::CommandRefused::message_pdu_id) {
        handle_command_refused(message);
        release_pdu_payload(message);
        return;
    }
    if (message.pdu_id() == pubsub_itc_fw_app::CommandAnswered::message_pdu_id) {
        handle_command_answered(message);
        release_pdu_payload(message);
        return;
    }
    if (message.pdu_id() == pubsub_itc_fw_app::MemberReportsStart::message_pdu_id) {
        handle_member_reports_start(message);
        release_pdu_payload(message);
        return;
    }
    if (message.pdu_id() == pubsub_itc_fw_app::MemberReportsComplete::message_pdu_id) {
        handle_member_reports_complete(message);
        release_pdu_payload(message);
        return;
    }
    if (message.pdu_id() == pubsub_itc_fw_app::MemberBatchEnd::message_pdu_id) {
        handle_member_batch_end(message);
        release_pdu_payload(message);
        return;
    }
    if (message.pdu_id() != pubsub_itc_fw_app::WalRecord::message_pdu_id) {
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Warning, "BinaryOrderGatewayThread: unexpected PDU id {} from the sequencer -- dropping",
                   message.pdu_id());
        release_pdu_payload(message);
        return;
    }

    auto& arena_buffer = decode_arena_buffer();
    pubsub_itc_fw::BumpAllocator arena(arena_buffer.data(), arena_buffer.size());
    arena.reset();
    size_t bytes_consumed = 0;
    size_t arena_bytes_needed = 0;

    // Only the envelope is decoded. The ER inside it is relayed to the client as the
    // bytes that arrived -- this gateway has no reason to understand a message it
    // merely delivers, and not decoding it means it needs no change when the ER gains
    // a field.
    pubsub_itc_fw_app::WalRecordView envelope{};
    if (!pubsub_itc_fw_app::decode(envelope, message.payload(), static_cast<size_t>(message.payload_size()), bytes_consumed, arena, arena_bytes_needed)) {
        PUBSUB_LOG_STR(get_logger(), pubsub_itc_fw::FwLogLevel::Error, "BinaryOrderGatewayThread: failed to decode the ER envelope -- dropping");
        release_pdu_payload(message);
        return;
    }

    // The first report for a command answers it, whichever session it reaches or whether it reaches
    // one at all: the venue has acted on the command, so it is not sent again to a new leader. The
    // sequencer copies the command's ClOrdID onto the envelope, so the report is not decoded here.
    if (unanswered_commands_.has_value() && envelope.has_sender_comp_id && envelope.has_cl_ord_id) {
        static_cast<void>(unanswered_commands_->answered(envelope.sender_comp_id, envelope.cl_ord_id));
    }

    if (!envelope.has_gateway_session_connection_id) {
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Warning, "BinaryOrderGatewayThread: ER seq={} carries no session connection id -- dropping",
                   envelope.seq_no);
        release_pdu_payload(message);
        return;
    }

    auto it = sessions_.find(envelope.gateway_session_connection_id);
    if (it == sessions_.end()) {
        // The ordinary case is a client that disconnected while its order was in flight,
        // including the acknowledgements of the cancels sent on its behalf.
        ++execution_reports_dropped_;
        progress_metrics_.count_report_dropped();
        report_order_progress();
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Debug,
                   "BinaryOrderGatewayThread: ER seq={} for connection {} -- client already disconnected -- dropping", envelope.seq_no,
                   envelope.gateway_session_connection_id);
        release_pdu_payload(message);
        return;
    }

    // The member is behind, and this report is not from the connection its reports are read from the WAL on, or it has yet to be
    // told that they have started. The report is in the WAL, and reaches the member from there.
    if (!it->second.report_source.passes_on(message.connection_id().get_value())) {
        release_pdu_payload(message);
        return;
    }

    // Decode the report for the metrics below. The bytes relayed to the client are still
    // the ones that arrived -- this reads the report, it does not rebuild it.
    pubsub_itc_fw_app::ExecutionReportView report{};
    size_t report_bytes_consumed = 0;
    const bool report_decoded =
        pubsub_itc_fw_app::decode(report, envelope.payload.data, envelope.payload.size, report_bytes_consumed, arena, arena_bytes_needed);
    if (report_decoded) {
        // The outbound half begins here. Placed and restricted identically to the FIX
        // gateway's, because the whole point of the pair is to compare the two protocols on
        // the way out, and a checkpoint taken at a different point on each would measure the
        // instrumentation rather than the encoders. See OrderPathMetrics.hpp.
        if (report.ord_status == pubsub_itc_fw_app::OrdStatus::New) {
            order_path_metrics::observe_checkpoint(execution_report_in_elapsed_histogram_, envelope.has_gateway_ingress_ns, envelope.gateway_ingress_ns,
                                                   config_.wall_clock->now_ns());
        }
    } else {
        // Relay it regardless: the client is the report's audience, and a gateway that
        // cannot read a message still has no business withholding it.
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Error,
                   "BinaryOrderGatewayThread: ER seq={} could not be decoded for its metrics -- relaying it without measuring it", envelope.seq_no);
    }

    // The round trip closes here, with the report about to be handed to the reactor for
    // sending. Measured at the same point as the FIX gateway measures it, and excluding the
    // same things, or the comparison the metric exists for would be measuring the
    // instrumentation rather than the protocols.
    //
    // Only the report acknowledging a new order counts. Every report for an order carries
    // the same ingress stamp, so a later Canceled one would otherwise be recorded as a round
    // trip lasting as long as the order rested on the book.
    if (report_decoded && envelope.has_gateway_ingress_ns && report.ord_status == pubsub_itc_fw_app::OrdStatus::New) {
        const int64_t round_trip_ns = config_.wall_clock->now_ns() - envelope.gateway_ingress_ns;
        // A negative delta is not a fast order: after a failover the two ends are stamped by
        // different processes, whose clocks share no origin. Recording it would put a
        // nonsense value into _sum and bias every average drawn from the family thereafter.
        if (round_trip_ns >= 0) {
            order_round_trip_histogram_.observe(static_cast<double>(round_trip_ns));
        }
    }

    // The engine's refusal of a cancel is the one report not relayed as it arrived: as an
    // ExecutionReport with ExecType Rejected it would tell the member an order had been rejected,
    // when the order named is either still open or was never there (R-0151).
    if (report_decoded && fix_common::is_cancel_rejection(report)) {
        send_engine_cancel_rejection(it->second, report, envelope.seq_no, envelope.poss_resend);
    } else if (envelope.poss_resend) {
        send_possible_repeat(it->second, envelope.pdu_id, envelope.seq_no, envelope.payload);
    } else {
        send_pdu_payload(it->second.connection_id, envelope.pdu_id, envelope.seq_no, envelope.payload.data, envelope.payload.size);
    }
    it->second.last_report_delivered = std::max(it->second.last_report_delivered, envelope.seq_no);
    count_report_sent(it->second, envelope.payload.size);
    ++execution_reports_sent_;
    progress_metrics_.count_report_sent();
    report_order_progress();
    PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Debug, "GW-ER-SENT connection={} seq={} comp_id={}", envelope.gateway_session_connection_id,
               envelope.seq_no, it->second.comp_id);
    release_pdu_payload(message);
}

bool BinaryOrderGatewayThread::admit_throttled_command(BinarySession& session, fix_common::ThrottledCommand command) {
    // A kind with no limit is accepted without reading the clock.
    if (session.throttles.max_per_second(command) == 0) {
        return true;
    }
    const fix_common::ThrottleOutcome outcome = session.throttles.try_accept(command, std::chrono::steady_clock::now());
    // Info, not Warning: a member sending faster than it is provisioned for is handled exactly as
    // designed, and nothing in the venue needs fixing.
    switch (outcome) {
        case fix_common::ThrottleOutcome::Accepted:
            return true;
        case fix_common::ThrottleOutcome::AcceptedAfterRefusals:
            PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info,
                       "BinaryOrderGatewayThread: connection {} comp_id='{}' stopped being throttled for kind '{}': accepted again after {} refused",
                       session.connection_id.get_value(), session.comp_id, fix_common::throttled_command_name(command),
                       session.throttles.refusals_in_last_run(command));
            return true;
        case fix_common::ThrottleOutcome::FirstRefusal:
            PUBSUB_LOG(
                get_logger(), pubsub_itc_fw::FwLogLevel::Info,
                "BinaryOrderGatewayThread: connection {} comp_id='{}' started being throttled for kind '{}': the limit of {} per second for this session "
                "was reached, and further refusals are not logged until one is accepted",
                session.connection_id.get_value(), session.comp_id, fix_common::throttled_command_name(command), session.throttles.max_per_second(command));
            throttle_refusal_metrics_.count_refusal(command);
            return false;
        case fix_common::ThrottleOutcome::FurtherRefusal:
            throttle_refusal_metrics_.count_refusal(command);
            return false;
    }
    return false;
}

void BinaryOrderGatewayThread::log_throttling_ended_by_disconnection(const BinarySession& session) {
    using fix_common::ThrottledCommand;
    for (const ThrottledCommand command : {ThrottledCommand::Place, ThrottledCommand::Amend, ThrottledCommand::Cancel}) {
        const int64_t refused = session.throttles.refusals_in_current_run(command);
        if (refused > 0) {
            PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info,
                       "BinaryOrderGatewayThread: connection {} comp_id='{}' stopped being throttled for kind '{}': the session ended after {} refused",
                       session.connection_id.get_value(), session.comp_id, fix_common::throttled_command_name(command), refused);
        }
    }
}

void BinaryOrderGatewayThread::refuse_new_order(BinarySession& session, const pubsub_itc_fw_app::NewOrderSingleView& order, std::string_view reason,
                                                pubsub_itc_fw_app::OrdRejReason ord_rej_reason) {
    // Twenty digits is enough for any int64_t, so these never truncate.
    std::array<char, 32> order_id_buffer{};
    std::array<char, 32> exec_id_buffer{};
    const auto order_id_written = fmt::format_to_n(order_id_buffer.data(), order_id_buffer.size(), "GW-ORD-{}", session.order_id_counter++);
    const auto exec_id_written = fmt::format_to_n(exec_id_buffer.data(), exec_id_buffer.size(), "GW-EXEC-{}", session.exec_id_counter++);

    const pubsub_itc_fw_app::ExecutionReport report = make_reject_report(std::string_view(order_id_buffer.data(), static_cast<size_t>(order_id_written.size)),
                                                                         std::string_view(exec_id_buffer.data(), static_cast<size_t>(exec_id_written.size)),
                                                                         order, reason, ord_rej_reason, config_.wall_clock->now_ns());
    send_pdu(session.connection_id, pubsub_itc_fw_app::ExecutionReport::message_pdu_id, 0, report);
}

void BinaryOrderGatewayThread::refuse_cancel(const BinarySession& session, const pubsub_itc_fw_app::OrderCancelRequestView& request,
                                             fix_common::RefusalReason reason, std::string_view text, std::string_view field) {
    const pubsub_itc_fw_app::RequestRefused refused = make_cancel_refused(request, reason, text, field);
    send_pdu(session.connection_id, pubsub_itc_fw_app::RequestRefused::message_pdu_id, 0, refused);
}

void BinaryOrderGatewayThread::send_possible_repeat(const BinarySession& session, int16_t pdu_id, int64_t seq_no, const pubsub_itc_fw_app::BytesView& report) {
    pubsub_itc_fw_app::PossibleRepeat repeat{};
    repeat.report_pdu_id = pdu_id;
    repeat.report = report;
    send_pdu(session.connection_id, pubsub_itc_fw_app::PossibleRepeat::message_pdu_id, seq_no, repeat);
}

void BinaryOrderGatewayThread::send_engine_cancel_rejection(const BinarySession& session, const pubsub_itc_fw_app::ExecutionReportView& report, int64_t seq_no,
                                                            bool possible_repeat) {
    pubsub_itc_fw_app::OrderCancelReject reject{};
    reject.order_id = report.order_id;
    reject.cl_ord_id = report.cl_ord_id;
    reject.has_orig_cl_ord_id = true;
    reject.orig_cl_ord_id = report.orig_cl_ord_id;
    reject.ord_status = report.ord_status;
    reject.has_transact_time = true;
    reject.transact_time = report.transact_time;
    // 1 = a request to cancel. The venue cannot yet amend an order, so the engine refuses only cancels.
    reject.cxl_rej_response_to = pubsub_itc_fw_app::CxlRejResponseTo::OrderCancelRequest;
    reject.has_cxl_rej_reason = true;
    reject.cxl_rej_reason = fix_common::cancel_reject_reason_for(report);
    if (report.has_text && !report.text.empty()) {
        reject.has_text = true;
        reject.text = report.text;
    }
    if (!possible_repeat) {
        send_pdu(session.connection_id, pubsub_itc_fw_app::OrderCancelReject::message_pdu_id, seq_no, reject);
        return;
    }
    size_t bytes_written = 0;
    size_t bytes_needed = 0;
    // Asks how much room it needs. The buffer keeps its size from one call to the next.
    static_cast<void>(encode(reject, nullptr, 0, bytes_written, bytes_needed));
    if (cancel_rejection_encode_buffer_.size() < bytes_needed) {
        cancel_rejection_encode_buffer_.resize(bytes_needed);
    }
    if (!encode(reject, cancel_rejection_encode_buffer_.data(), cancel_rejection_encode_buffer_.size(), bytes_written, bytes_needed)) {
        throw pubsub_itc_fw::PubSubItcException("BinaryOrderGatewayThread: an OrderCancelReject did not fit the room it asked for");
    }
    send_possible_repeat(session, pubsub_itc_fw_app::OrderCancelReject::message_pdu_id, seq_no,
                         pubsub_itc_fw_app::BytesView{cancel_rejection_encode_buffer_.data(), bytes_written});
}

void BinaryOrderGatewayThread::report_order_progress() {
    const int64_t accounted = execution_reports_sent_ + execution_reports_dropped_;
    if (accounted % order_progress_interval != 0) {
        return;
    }
    PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info, "GW-PROGRESS accounted={} sent={} dropped={} nos_received={} refused={} refused_cancels={}",
               accounted, execution_reports_sent_, execution_reports_dropped_, orders_received_, orders_refused_, cancels_refused_);
}

void BinaryOrderGatewayThread::note_session_ended(BinarySession& session) {
    if (!session.logged_on || session.comp_id.empty()) {
        return; // the session never logged on, so the venue holds no orders for it
    }

    // What the venue does with the member's orders: the member's instruction where it gave one, this gateway's own
    // setting otherwise, as the sequencer applies them.
    const bool cancel_enabled = session.cancel_on_disconnect_enabled.value_or(config_.cancel_on_disconnect_enabled);
    const std::chrono::seconds grace_period = session.cancel_on_disconnect_grace_period_seconds.has_value()
                                                  ? std::chrono::seconds{*session.cancel_on_disconnect_grace_period_seconds}
                                                  : config_.cancel_on_disconnect_grace_period;

    if (!cancel_enabled) {
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info,
                   "BinaryOrderGatewayThread: connection {} (comp_id='{}') disconnected -- cancel-on-disconnect is disabled, so the venue leaves its orders "
                   "resting",
                   session.connection_id.get_value(), session.comp_id);
        return;
    }

    // No clean-logout equivalent in this protocol, so every disconnect takes the window. GoodTillCancel and GoodTillDate
    // orders are left resting either way, by the venue.
    if (grace_period.count() == 0) {
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info,
                   "BinaryOrderGatewayThread: connection {} (comp_id='{}') disconnected -- the venue cancels its orders now", session.connection_id.get_value(),
                   session.comp_id);
        return;
    }

    DeadSession dead;
    dead.comp_id = session.comp_id;
    dead.cancel_due = std::chrono::steady_clock::now() + grace_period;
    PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info,
               "BinaryOrderGatewayThread: connection {} (comp_id='{}') disconnected -- the venue cancels its orders in {}s unless the member logs on again "
               "first",
               session.connection_id.get_value(), dead.comp_id, grace_period.count());
    // In deadline order: members may have different grace periods, so a later disconnection can be due sooner.
    const auto place = std::upper_bound(grace_sessions_.begin(), grace_sessions_.end(), dead.cancel_due,
                                        [](const std::chrono::steady_clock::time_point& due, const DeadSession& entry) { return due < entry.cancel_due; });
    const bool new_front = place == grace_sessions_.begin();
    grace_sessions_.insert(place, std::move(dead));
    if (new_front && timer_is_running(grace_timer_id_)) {
        // The timer is set for a later deadline than this one: set it again for this one.
        stop_timer(grace_timer_id_);
    }
    arm_grace_timer();
}

void BinaryOrderGatewayThread::arm_grace_timer() {
    if (timer_is_running(grace_timer_id_) || grace_sessions_.empty()) {
        return;
    }
    const auto now = std::chrono::steady_clock::now();
    const auto due = grace_sessions_.front().cancel_due;
    // Rounded up, not down: a timer that fires before the earliest deadline finds nothing due, and is armed again for what
    // remains (docs/bug_list.md, BUG-0239).
    const auto delay = due > now ? std::chrono::ceil<std::chrono::milliseconds>(due - now) : std::chrono::milliseconds{1};
    start_timer(grace_timer_id_, delay);
}

fix_common::GatewayRefusal BinaryOrderGatewayThread::keep_until_answered(const pubsub_itc_fw_app::WalRecord& envelope, std::string_view comp_id,
                                                                         std::string_view cl_ord_id) {
    if (!unanswered_commands_.has_value() || comp_id.empty() || cl_ord_id.empty()) {
        return fix_common::GatewayRefusal::None;
    }
    size_t bytes_written = 0;
    size_t bytes_needed = 0;
    static_cast<void>(pubsub_itc_fw_app::encode(envelope, nullptr, 0, bytes_written, bytes_needed));
    if (unanswered_encode_buffer_.size() < bytes_needed) {
        unanswered_encode_buffer_.resize(bytes_needed);
    }
    if (!pubsub_itc_fw_app::encode(envelope, unanswered_encode_buffer_.data(), unanswered_encode_buffer_.size(), bytes_written, bytes_needed)) {
        PUBSUB_LOG(
            get_logger(), pubsub_itc_fw::FwLogLevel::Error,
            "BinaryOrderGatewayThread: could not encode the command ClOrdID={} to keep it -- sent without a copy, so it is not sent again after a change "
            "of sequencer leader",
            cl_ord_id);
        return fix_common::GatewayRefusal::None;
    }
    const auto kept = unanswered_commands_->keep(comp_id, cl_ord_id, unanswered_encode_buffer_.data(), bytes_written);
    if (kept == pubsub_itc_fw::UnansweredCommands::Kept::already_held) {
        return fix_common::GatewayRefusal::IdentifierHeldUnanswered;
    }
    if (kept == pubsub_itc_fw::UnansweredCommands::Kept::full) {
        return fix_common::GatewayRefusal::StoreFull;
    }
    return fix_common::GatewayRefusal::None;
}

void BinaryOrderGatewayThread::ResendLinks::send_again(const pubsub_itc_fw::ConnectionID& connection, const uint8_t* kept, size_t size) {
    pubsub_itc_fw::BumpAllocator arena(owner_.resend_arena_buffer_.data(), owner_.resend_arena_buffer_.size());
    size_t bytes_consumed = 0;
    size_t arena_bytes_needed = 0;
    pubsub_itc_fw_app::WalRecordView kept_envelope{};
    if (!pubsub_itc_fw_app::decode(kept_envelope, kept, size, bytes_consumed, arena, arena_bytes_needed)) {
        PUBSUB_LOG_STR(owner_.get_logger(), pubsub_itc_fw::FwLogLevel::Error,
                       "BinaryOrderGatewayThread: a kept command could not be decoded -- not sent again");
        return;
    }
    const pubsub_itc_fw_app::WalRecord again = fix_common::envelope_to_send_again(kept_envelope);
    owner_.send_pdu(connection, pubsub_itc_fw_app::WalRecord::message_pdu_id, 0, again,
                    pubsub_itc_fw::SendLatencyClass{pubsub_itc_fw::SendLatencyClass::Waited});
}

void BinaryOrderGatewayThread::ResendLinks::request_writable_notification(const pubsub_itc_fw::ConnectionID& connection) {
    owner_.request_writable_notification(connection);
}

void BinaryOrderGatewayThread::ResendLinks::stop_reading_commands() {
    owner_.set_member_reading(MemberReading::stopped);
}

void BinaryOrderGatewayThread::ResendLinks::read_commands_again() {
    owner_.set_member_reading(MemberReading::reading);
}

void BinaryOrderGatewayThread::set_member_reading(MemberReading reading) {
    const bool paused = reading == MemberReading::stopped;
    members_paused_ = paused;
    for (const auto& [connection_id_value, session] : sessions_) {
        if (paused) {
            pause_reading(session.connection_id);
        } else {
            resume_reading(session.connection_id);
        }
    }
    if (test_events_.has_value()) {
        const pubsub_itc_fw::UnansweredCommands& unanswered =
            pubsub_itc_fw::required_value(unanswered_commands_, "BinaryOrderGatewayThread: the store of unanswered commands");
        test_events_->send_event(
            pubsub_itc_fw::CommandReadingChanged::message_pdu_id,
            pubsub_itc_fw::CommandReadingChanged{paused, static_cast<int64_t>(unanswered.unanswered()), static_cast<int64_t>(unanswered.most_unanswered())});
    }
}

fix_common::ReportsNotYetTaken::Limits BinaryOrderGatewayThread::reports_waiting_limits() const {
    return {config_.members_reports_waiting_maximum, config_.reactor_connection_waiting_bytes_maximum / 2};
}

void BinaryOrderGatewayThread::count_report_sent(BinarySession& session, size_t size) {
    // Only reports are counted here. After any other message a Heartbeat may come sooner than it need, which does no harm.
    session.liveness.sent();
    switch (session.reports_not_yet_taken.sent(size, reports_waiting_limits())) {
        case fix_common::ReportsNotYetTaken::Next::Nothing:
            return;
        case fix_common::ReportsNotYetTaken::Next::AskWhenTaken:
            ask_when_all_is_taken(session);
            return;
        case fix_common::ReportsNotYetTaken::Next::FellBehind:
            member_fell_behind(session, session.reports_not_yet_taken.reports());
            return;
    }
}

void BinaryOrderGatewayThread::member_fell_behind(BinarySession& session, int64_t waiting) {
    session.report_source.fell_behind();
    PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Warning,
               "BinaryOrderGatewayThread: connection {} comp_id='{}' reads more slowly than its reports are produced, and {} are waiting for it -- it is sent "
               "no more until its connection has taken them, and the rest are then read for it from the WAL",
               session.connection_id.get_value(), session.comp_id, waiting);
    if (test_events_.has_value()) {
        test_events_->send_event(pubsub_itc_fw::ClientFellBehind::message_pdu_id, pubsub_itc_fw::ClientFellBehind{session.comp_id, waiting});
    }
    ask_when_all_is_taken(session);
}

void BinaryOrderGatewayThread::ask_when_all_is_taken(BinarySession& session) {
    session.reports_not_yet_taken.asked();
    request_writable_notification(session.connection_id);
}

void BinaryOrderGatewayThread::ask_for_reports(BinarySession& session) {
    const int64_t passed_on = session.last_report_delivered;
    pubsub_itc_fw_app::UndeliveredReportsRequest undelivered{};
    undelivered.comp_id = session.comp_id;
    undelivered.gateway_protocol_id = gateway_ids::binary_order_gateway;
    undelivered.gateway_instance_id = config_.instance_id;
    undelivered.gateway_session_connection_id = session.connection_id.get_value();
    undelivered.request_id = ++next_reports_request_id_;
    // At a logon this is the number the member gave. Zero means every report since the start of the day.
    undelivered.has_last_report_passed_on = true;
    undelivered.last_report_passed_on = passed_on;
    session.report_source.asked(undelivered.request_id);
    forward_pdu_to_sequencers(pubsub_itc_fw_app::UndeliveredReportsRequest::message_pdu_id, undelivered);
}

void BinaryOrderGatewayThread::ask_again_for_members_behind() {
    for (auto& [connection_id, session] : sessions_) {
        if (session.report_source.behind()) {
            PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info,
                       "BinaryOrderGatewayThread: connection {} comp_id='{}' was still being sent its reports from the WAL -- asking the leading sequencer to "
                       "carry on after "
                       "record {}",
                       session.connection_id.get_value(), session.comp_id, session.last_report_delivered);
            ask_for_reports(session);
        }
    }
}

void BinaryOrderGatewayThread::handle_member_reports_start(const pubsub_itc_fw::EventMessage& message) {
    auto& arena_buffer = decode_arena_buffer();
    pubsub_itc_fw::BumpAllocator arena(arena_buffer.data(), arena_buffer.size());
    arena.reset();
    size_t bytes_consumed = 0;
    size_t arena_bytes_needed = 0;
    pubsub_itc_fw_app::MemberReportsStartView view{};
    if (!pubsub_itc_fw_app::decode(view, message.payload(), static_cast<size_t>(message.payload_size()), bytes_consumed, arena, arena_bytes_needed)) {
        PUBSUB_LOG_STR(get_logger(), pubsub_itc_fw::FwLogLevel::Error, "BinaryOrderGatewayThread: failed to decode MemberReportsStart -- dropping");
        return;
    }
    BinarySession* session = find_session_by_conn_id(view.gateway_session_connection_id);
    if (session != nullptr && session->report_source.started(view.request_id, message.connection_id().get_value())) {
        // Where the sequencer starts, which is before the number asked for when it could not have sent the member that one.
        session->last_report_delivered = view.after_seq_no;
    }
}

void BinaryOrderGatewayThread::handle_command_answered(const pubsub_itc_fw::EventMessage& message) {
    auto& arena_buffer = decode_arena_buffer();
    pubsub_itc_fw::BumpAllocator arena(arena_buffer.data(), arena_buffer.size());
    arena.reset();
    size_t bytes_consumed = 0;
    size_t arena_bytes_needed = 0;
    pubsub_itc_fw_app::CommandAnsweredView view{};
    if (!pubsub_itc_fw_app::decode(view, message.payload(), static_cast<size_t>(message.payload_size()), bytes_consumed, arena, arena_bytes_needed)) {
        PUBSUB_LOG_STR(get_logger(), pubsub_itc_fw::FwLogLevel::Error, "BinaryOrderGatewayThread: failed to decode CommandAnswered -- dropping");
        return;
    }
    if (unanswered_commands_.has_value()) {
        static_cast<void>(unanswered_commands_->answered(view.comp_id, view.cl_ord_id));
    }
}

void BinaryOrderGatewayThread::handle_member_reports_complete(const pubsub_itc_fw::EventMessage& message) {
    auto& arena_buffer = decode_arena_buffer();
    pubsub_itc_fw::BumpAllocator arena(arena_buffer.data(), arena_buffer.size());
    arena.reset();
    size_t bytes_consumed = 0;
    size_t arena_bytes_needed = 0;
    pubsub_itc_fw_app::MemberReportsCompleteView view{};
    if (!pubsub_itc_fw_app::decode(view, message.payload(), static_cast<size_t>(message.payload_size()), bytes_consumed, arena, arena_bytes_needed)) {
        PUBSUB_LOG_STR(get_logger(), pubsub_itc_fw::FwLogLevel::Error, "BinaryOrderGatewayThread: failed to decode MemberReportsComplete -- dropping");
        return;
    }
    BinarySession* session = find_session_by_conn_id(view.gateway_session_connection_id);
    if (session != nullptr && session->report_source.completed(view.request_id, message.connection_id().get_value())) {
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Debug, "BinaryOrderGatewayThread: connection {} has caught up, and is sent its reports live",
                   session->connection_id.get_value());
    }
}

void BinaryOrderGatewayThread::handle_member_batch_end(const pubsub_itc_fw::EventMessage& message) {
    auto& arena_buffer = decode_arena_buffer();
    pubsub_itc_fw::BumpAllocator arena(arena_buffer.data(), arena_buffer.size());
    arena.reset();
    size_t bytes_consumed = 0;
    size_t arena_bytes_needed = 0;
    pubsub_itc_fw_app::MemberBatchEndView view{};
    if (!pubsub_itc_fw_app::decode(view, message.payload(), static_cast<size_t>(message.payload_size()), bytes_consumed, arena, arena_bytes_needed)) {
        PUBSUB_LOG_STR(get_logger(), pubsub_itc_fw::FwLogLevel::Error, "BinaryOrderGatewayThread: failed to decode MemberBatchEnd -- dropping");
        return;
    }
    const auto found = sessions_.find(view.gateway_session_connection_id);
    BinarySession* session = found == sessions_.end() ? nullptr : &found->second;
    if (session == nullptr) {
        // The member has disconnected. The sequencer is told so by SessionUnbound, and stops sending.
        return;
    }
    session->batches_to_confirm.push_back(pubsub_itc_fw_app::MemberBatchTaken{view.answer_id, view.epoch});
    ask_when_all_is_taken(*session);
}

void BinaryOrderGatewayThread::on_connection_writable(pubsub_itc_fw::ConnectionID id) {
    const auto member = sessions_.find(id.get_value());
    if (member != sessions_.end()) {
        for (const pubsub_itc_fw_app::MemberBatchTaken& taken : member->second.batches_to_confirm) {
            forward_pdu_to_sequencers(pubsub_itc_fw_app::MemberBatchTaken::message_pdu_id, taken);
        }
        member->second.batches_to_confirm.clear();
        BinarySession& session = member->second;
        session.reports_not_yet_taken.taken();
        if (session.report_source.has_fallen_behind()) {
            if (session.reports_not_yet_taken.reports() == 0) {
                ask_for_reports(session);
            } else {
                // The connection has taken what had been sent at an earlier question.
                ask_when_all_is_taken(session);
            }
        }
        return;
    }
    if (unanswered_commands_.has_value()) {
        static_cast<void>(unanswered_commands_->on_connection_writable(id));
    }
}

void BinaryOrderGatewayThread::expire_grace_sessions() {
    const auto now = std::chrono::steady_clock::now();
    size_t expired_sessions = 0;
    while (!grace_sessions_.empty() && grace_sessions_.front().cancel_due <= now) {
        ++expired_sessions;
        // The session has ended for good, so its unanswered commands are not sent again.
        if (unanswered_commands_.has_value()) {
            static_cast<void>(unanswered_commands_->drop_session(grace_sessions_.front().comp_id));
        }
        grace_sessions_.pop_front();
    }

    if (expired_sessions > 0) {
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info,
                   "BinaryOrderGatewayThread: grace period expired for {} session(s) -- the venue cancels their orders; no reconnect arrived",
                   expired_sessions);
    }

    arm_grace_timer();
}

bool BinaryOrderGatewayThread::reclaim_grace_session(std::string_view comp_id) {
    bool reclaimed = false;
    for (auto it = grace_sessions_.begin(); it != grace_sessions_.end();) {
        if (it->comp_id != comp_id) {
            ++it;
            continue;
        }
        // Back inside the window: the venue leaves the orders resting.
        reclaimed = true;
        it = grace_sessions_.erase(it);
    }
    return reclaimed;
}

BinarySession* BinaryOrderGatewayThread::find_session(const pubsub_itc_fw::ConnectionID& id) {
    auto it = sessions_.find(id.get_value());
    if (it == sessions_.end()) {
        return nullptr;
    }
    return &it->second;
}

bool BinaryOrderGatewayThread::comp_id_in_use(std::string_view comp_id) const {
    // A session still being authenticated counts too, so that of two logons of one comp id arriving together only the
    // first goes on.
    return std::any_of(sessions_.begin(), sessions_.end(),
                       [&](const auto& entry) { return (entry.second.logged_on || entry.second.auth_pending) && entry.second.comp_id == comp_id; });
}

void BinaryOrderGatewayThread::GatewayTestEventLinks::send_test_event(const pubsub_itc_fw::ConnectionID& connection, int16_t pdu_id, const uint8_t* bytes,
                                                                      size_t size) {
    owner_.send_pdu_payload(connection, pdu_id, 0, bytes, size);
}

} // namespaces

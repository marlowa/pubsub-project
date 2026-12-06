// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include "FixOrderGatewayThread.hpp"
#include "CancelRejection.hpp"
#include "FixErEncoder.hpp"
#include "FixGroupExtractor.hpp"
#include "GatewayMetrics.hpp"
#include "OrderPathMetrics.hpp"
#include "SessionThrottles.hpp"
#include "ThrottleLimits.hpp"
#include "ThrottleOutcome.hpp"
#include "ThrottledCommand.hpp"

#include <openssl/rand.h>

#include <algorithm>
#include <charconv>
#include <chrono>
#include <cstring>
#include <ctime>
#include <string>
#include <string_view>

#include <fmt/format.h>

#include <pubsub_itc_fw/AllocatorConfiguration.hpp>
#include <pubsub_itc_fw/ApplicationThreadConfiguration.hpp>
#include <pubsub_itc_fw/BumpAllocator.hpp>
#include <pubsub_itc_fw/FwLogLevel.hpp>
#include <pubsub_itc_fw/LoggingMacros.hpp>
#include <pubsub_itc_fw/QueueConfiguration.hpp>
#include <pubsub_itc_fw/ReactorControlCommand.hpp>
#include <pubsub_itc_fw/StringUtils.hpp>
#include <pubsub_itc_fw/ThreadID.hpp>

namespace fix_order_gateway {

namespace {

constexpr size_t scram_client_nonce_size = 16;

// The kind of command a throttle limits, as a test event names it.
pubsub_itc_fw_app::ThrottledKind throttled_kind(fix_common::ThrottledCommand command) {
    switch (command) {
        case fix_common::ThrottledCommand::Place:
            return pubsub_itc_fw_app::ThrottledKind::NewOrder;
        case fix_common::ThrottledCommand::Amend:
            return pubsub_itc_fw_app::ThrottledKind::Amend;
        case fix_common::ThrottledCommand::Cancel:
            return pubsub_itc_fw_app::ThrottledKind::Cancel;
    }
    return pubsub_itc_fw_app::ThrottledKind::NewOrder;
}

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
    // The same scope token the binary gateway uses: it names this thread's role, and the two
    // are told apart by the component label, which is the process instance. That is what
    // makes the FIX-versus-binary comparison a group-by rather than two separate metrics.
    configuration.metrics_scope = "gateway_thread";
    return configuration;
}

pubsub_itc_fw::AllocatorConfiguration make_allocator_config(const FixOrderGatewayConfiguration& config, pubsub_itc_fw::QuillLogger& logger) {
    pubsub_itc_fw::AllocatorConfiguration allocator_configuration{};
    allocator_configuration.pool_name = "FixOrderGatewayPool";
    allocator_configuration.objects_per_pool = config.event_queue_pool_objects_per_slab;
    allocator_configuration.initial_pools = config.event_queue_pool_initial_slabs;
    allocator_configuration.handler_for_pool_exhausted = [&logger](void* /*context*/, int objects_per_pool) {
        PUBSUB_LOG(logger, pubsub_itc_fw::FwLogLevel::Error, "FixOrderGatewayPool exhausted: chaining new pool slab ({} objects)", objects_per_pool);
    };
    return allocator_configuration;
}

// Parses a FIX SendingTime (tag 52) string to nanoseconds since the Unix epoch.
// Accepted formats: "YYYYMMDD-HH:MM:SS" and "YYYYMMDD-HH:MM:SS.sss".
// Returns 0 if the string is empty or malformed.
int64_t parse_fix_utc_timestamp(std::string_view sv) {
    if (sv.size() < 17) {
        return 0;
    }

    auto parse_digits = [&](size_t offset, size_t count) -> int {
        int value = 0;
        auto result = std::from_chars(sv.data() + offset, sv.data() + offset + count, value);
        return (result.ec == std::errc{}) ? value : -1;
    };

    const int year = parse_digits(0, 4);
    const int month = parse_digits(4, 2);
    const int day = parse_digits(6, 2);
    const int hour = parse_digits(9, 2);
    const int minute = parse_digits(12, 2);
    const int second = parse_digits(15, 2);

    if (year < 0 || month < 1 || month > 12 || day < 1 || day > 31 || hour < 0 || hour > 23 || minute < 0 || minute > 59 || second < 0 || second > 60) {
        return 0;
    }

    struct tm utc_tm {};
    utc_tm.tm_year = year - 1900;
    utc_tm.tm_mon = month - 1;
    utc_tm.tm_mday = day;
    utc_tm.tm_hour = hour;
    utc_tm.tm_min = minute;
    utc_tm.tm_sec = second;

    const time_t epoch_seconds = timegm(&utc_tm);
    if (epoch_seconds == static_cast<time_t>(-1)) {
        return 0;
    }

    int64_t millis = 0;
    if (sv.size() >= 21 && sv[17] == '.') {
        millis = parse_digits(18, 3);
        if (millis < 0) {
            millis = 0;
        }
    }

    return static_cast<int64_t>(epoch_seconds) * 1'000'000'000LL + millis * 1'000'000LL;
}

// Orders between progress lines. The per-order GW-NOS-RECV / GW-ER-SENT lines are at Debug
// because at 200,000 orders they cost around a third of the gateway's CPU in Quill alone --
// more than the entire FIX parse. A running total every thousand keeps the counts an operator
// and the perf harness need, at a thousandth of the cost.
constexpr int64_t order_progress_interval = 1000;

// How often each session's outbound sequence number is reported to the sequencer.
//
// Short, because the report's whole value is being recent when this process dies without
// warning: whatever it sent the member after the last report is drift the sequencer has to
// cover by other means. Cheap enough to be short -- one small PDU per established session,
// bounded by session count rather than by traffic.
constexpr auto sequence_report_interval = std::chrono::seconds{2};

// How often the gateway says how it is doing, whether or not anything is progressing. Short enough
// that a stall is visible while an operator is still looking, long enough that a healthy venue's
// log is not made of these. See BUG-0009.
constexpr auto order_progress_report_interval = std::chrono::seconds{5};

// The timer that drives it ticks faster than the interval, and it has to. With the two equal, each
// tick arrives a hair under five seconds after the last report -- scheduling is never exact -- so
// the "has the interval elapsed?" guard rejects it, and the line lands every TEN seconds instead
// of every five. Measured at exactly 10.000s apart by ha_test.py scenario 42, which is how it was
// found: the guard is a floor and a floor needs to be tested more often than it is set.
constexpr auto order_progress_timer_interval = order_progress_report_interval / 5;

// How long the venue waits for a member to answer a ResendRequest before asking again, and how
// many times it asks in total. Two attempts after the first, so a member has about fifteen
// seconds before it loses the session.
//
// A constant rather than configuration, deliberately: nothing yet suggests members need different
// values, and a figure in a TOML that no operator has a reason to change is a field to keep in
// step for nothing. If one ever does, the gateway configuration is where it goes, and the
// per-comp-id route cancel-on-disconnect takes is the step beyond that.
// See docs/fix/inbound_sequence_checking.md.
constexpr auto resend_request_retry_interval = std::chrono::seconds{5};
constexpr int max_resend_requests = 3;

// How long a logon waits for the venue to say where the session's numbering stands.
//
// A bound must be there: the sequencer may be mid-failover, or not connected at all, and a
// member left hanging on a logon that will never complete is worse than one started at 1.
// On expiry the session opens with whatever it has, which is the behaviour that existed
// before the venue remembered anything.
constexpr auto sequence_state_timeout = std::chrono::seconds{5};

/**
 * @brief Name the absent members of a required set, for a reject a member can act on.
 *
 * "missing required fields" tells a member nothing they can use: they have to guess which
 * field, across a message with thirty of them, and the venue already knows the answer.
 */
std::string missing_field_names(std::initializer_list<std::pair<const char*, std::string_view>> required) {
    std::string names;
    for (const auto& [name, value] : required) {
        if (value.empty()) {
            if (!names.empty()) {
                names += ", ";
            }
            names += name;
        }
    }
    return names;
}

} // un-named namespace

FixOrderGatewayThread::FixOrderGatewayThread(pubsub_itc_fw::ApplicationThread::ConstructorToken token, pubsub_itc_fw::QuillLogger& logger,
                                             pubsub_itc_fw::Reactor& reactor, const FixOrderGatewayConfiguration& config)
    : ApplicationThread(token, logger, reactor, "FixOrderGatewayThread", pubsub_itc_fw::ThreadID{1}, make_queue_config(), make_allocator_config(config, logger),
                        make_thread_config())
    , config_(config)
    , execution_report_inbound_service_("inbound:" + std::to_string(config.execution_report_listen_port))
    , serialiser_(config.sender_comp_id, config.default_target_comp_id, *config.wall_clock)
    , sequencer_primary_connection_id_{}
    , sequencer_secondary_connection_id_{}
    , capture_(config.fix_capture_enabled ? std::make_unique<FixCapture>(config.fix_capture_file, logger, static_cast<size_t>(config.fix_capture_ring_bytes))
                                          : nullptr) {
    if (capture_) {
        register_extra_thread(capture_->writer_pthread_id(), "FixCaptureWriter");
    }
    // Registered here rather than in the initialiser list because the handle is a value and
    // default-constructs unbound, so unconfigured bounds simply leave it recording
    // nowhere. The application and component tokens come from configuration; only the scope
    // and the metric name are named here. See docs/operations/metrics.md.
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

    // Registered unconditionally, as the matching engine registers its counter: this process has
    // one gateway thread, so the names cannot collide, and the handles record nowhere when
    // metrics are disabled.
    throttle_refusal_metrics_.register_metrics(get_reactor().metrics(), "gateway_thread");
    progress_metrics_.register_metrics(get_reactor().metrics(), "gateway_thread");
    sessions_awaiting_resend_gauge_ = get_reactor().metrics().register_gauge(
        "gateway_thread", "gateway_sessions_awaiting_resend", "Member sessions whose orders are not processed until they fill a gap in their numbering");
    oldest_open_gap_started_gauge_ =
        get_reactor().metrics().register_gauge("gateway_thread", "gateway_oldest_open_gap_start_timestamp_seconds",
                                               "When the oldest gap still open in a member's numbering began, in seconds since the epoch; 0 when none is open");

    // Start the reusable ER wire buffer at the common-case size; the ER send path grows
    // it if a large ExecutionReport (many echoed group instances) needs more.
    execution_report_wire_buffer_.resize(execution_report_initial_buffer_size);
    group_arena_buffer_.resize(initial_group_arena_size);
}

void FixOrderGatewayThread::on_app_ready_event() {
    // Only when a test started this gateway (docs/availability/test_events.md).
    if (config_.test_events.enabled) {
        test_events_.emplace(test_event_links_, config_.test_events.component, static_cast<int64_t>(config_.instance_id), "FixOrderGatewayThread");
        connect_to_service(std::string(pubsub_itc_fw::TestEventChannel::service_name));
    }
    // The store of unanswered commands, allocated once, here, so that keeping a command on the order
    // path allocates nothing. Only with high availability on: without it there is one sequencer and
    // no change of leader, so nothing is ever sent again.
    if (config_.ha_enabled) {
        unanswered_commands_.emplace(config_.unanswered_commands_bytes, config_.unanswered_commands_capacity, config_.unanswered_commands_limit,
                                     std::vector<std::string>{"primary sequencer", "secondary sequencer"}, resend_links_, get_logger(),
                                     "FixOrderGatewayThread");
    }

    order_progress_timer_id_ = start_recurring_timer(order_progress_timer_interval);

    authentication_heartbeat_timer_id_ = start_recurring_timer(config_.authentication_heartbeat_interval);
    connect_to_service("authentication_service_primary");
    if (config_.ha_enabled) {
        connect_to_service("authentication_service_secondary");
    }
    connect_to_service("sequencer_primary");
    if (config_.ha_enabled) {
        connect_to_service("sequencer_secondary");
    }

    sequence_report_timer_id_ = start_recurring_timer(sequence_report_interval);
}

void FixOrderGatewayThread::on_connection_established(pubsub_itc_fw::ConnectionID id) {
    if (test_events_.has_value() && test_events_->on_connection_established(id)) {
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info, "FixOrderGatewayThread: connection {} to the test's event listener established",
                   id.get_value());
        return;
    }
    if (id.service_name() == "authentication_service_primary" || id.service_name() == "authentication_service_secondary") {
        const bool primary = id.service_name() == "authentication_service_primary";
        fix_common::AuthenticationServiceLink& link = primary ? auth_service_primary_ : auth_service_secondary_;
        link.on_established(id, std::chrono::steady_clock::now());
        // Sent at once, so that the connection is proved usable within one round trip rather than at the next heartbeat.
        send_authentication_heartbeat(id);
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info,
                   "FixOrderGatewayThread: {} authentication service connection {} established -- logons are sent to it once it answers",
                   primary ? "primary" : "secondary", id.get_value());
    } else if (id.service_name() == "sequencer_primary") {
        sequencer_primary_connection_id_ = id;
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info, "FixOrderGatewayThread: primary sequencer connection {} ({}) established", id.get_value(),
                   id.service_name());
        announce_sessions_when_due(id, announce_to_primary_timer_id_);
        if (unanswered_commands_.has_value()) {
            unanswered_commands_->on_connection_established(primary_sequencer_destination, id);
        }
    } else if (id.service_name() == "sequencer_secondary") {
        sequencer_secondary_connection_id_ = id;
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info, "FixOrderGatewayThread: secondary sequencer connection {} established", id.get_value());
        announce_sessions_when_due(id, announce_to_secondary_timer_id_);
        if (unanswered_commands_.has_value()) {
            unanswered_commands_->on_connection_established(secondary_sequencer_destination, id);
        }
    } else if (id.service_name() == execution_report_inbound_service_) {
        // Inbound FrameworkPdu connection from a sequencer on the ER listener.
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info, "FixOrderGatewayThread: sequencer ER inbound connection {} established", id.get_value());
        // If it is the leader's, made again, reports dropped while it was down are answered from the WAL once their
        // commands are sent again; that is done when the leader says it leads on it (handle_order_acceptance).
        if (unanswered_commands_.has_value()) {
            unanswered_commands_->on_answer_connection_established(id);
        }
    } else {
        // Inbound RawBytes connection -- FIX client on port 9879.
        member_connections_.push_back(id);
        if (members_paused_) {
            pause_reading(id);
        }
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info, "FixOrderGatewayThread: FIX client connection {} ({}) established -- active sessions: {}{}",
                   id.get_value(), id.service_name(), sessions_.size() + 1,
                   members_paused_ ? " -- not read until the venue has answered more of the commands sent to it" : "");
    }
}

void FixOrderGatewayThread::on_connection_lost(const pubsub_itc_fw::ConnectionID& id, const std::string& reason) {
    if (test_events_.has_value() && test_events_->on_connection_lost(id, reason)) {
        PUBSUB_LOG(get_logger(), departure_level(),
                   "FixOrderGatewayThread: the connection to the test's event listener is lost ({}) -- no more test events are sent", reason);
        return;
    }
    member_connections_.erase(std::remove(member_connections_.begin(), member_connections_.end(), id), member_connections_.end());
    auto it = sessions_.find(id);
    if (it != sessions_.end()) {
        FixSession& session = it->second;
        cancel_timer(session.logon_timeout_timer_id);
        cancel_timer(session.scram_auth_timeout_timer_id);
        cancel_timer(session.resend_request_timer_id);
        log_throttling_ended_by_disconnection(session);
        // Told before the session object goes: the sequencer addresses reports at this
        // connection, and once it is gone there is nothing here to receive them. Announced
        // rather than inferred because the sequencer cannot see a client socket close.
        announce_session_unbound(session);
        note_session_ended(session);
#ifdef PUBSUB_ITC_FW_THREAD_CHECKS
        sessions_owner_.check();
#endif
        sessions_.erase(it);
        publish_open_gaps();
    }

    const fix_common::AuthenticationServiceLink::LossCause primary_loss = auth_service_primary_.on_lost(id);
    const fix_common::AuthenticationServiceLink::LossCause secondary_loss = auth_service_secondary_.on_lost(id);
    const bool primary_lost = primary_loss != fix_common::AuthenticationServiceLink::LossCause::NotThisConnection;
    const fix_common::AuthenticationServiceLink::LossCause auth_loss = primary_lost ? primary_loss : secondary_loss;
    const char* which = primary_lost ? "primary" : "secondary";
    if (auth_loss == fix_common::AuthenticationServiceLink::LossCause::ClosedForSilence) {
        // Already reported at Warning when the gateway decided to close it.
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info,
                   "FixOrderGatewayThread: {} authentication service connection {} closed because it stopped answering -- connecting again", which,
                   id.get_value());
    } else if (auth_loss == fix_common::AuthenticationServiceLink::LossCause::ClosedByPeer) {
        PUBSUB_LOG(get_logger(), departure_level(), "FixOrderGatewayThread: {} authentication service connection {} lost: {}", which, id.get_value(), reason);
    } else if (id == sequencer_primary_connection_id_) {
        sequencer_primary_connection_id_ = pubsub_itc_fw::ConnectionID{};
        if (unanswered_commands_.has_value()) {
            unanswered_commands_->on_connection_lost(primary_sequencer_destination);
        }
        PUBSUB_LOG(get_logger(), departure_level(), "FixOrderGatewayThread: primary sequencer connection {} lost: {}", id.get_value(), reason);
    } else if (id == sequencer_secondary_connection_id_) {
        sequencer_secondary_connection_id_ = pubsub_itc_fw::ConnectionID{};
        if (unanswered_commands_.has_value()) {
            unanswered_commands_->on_connection_lost(secondary_sequencer_destination);
        }
        PUBSUB_LOG(get_logger(), departure_level(), "FixOrderGatewayThread: secondary sequencer connection {} lost: {}", id.get_value(), reason);
    } else if (id.service_name() == execution_report_inbound_service_) {
        if (unanswered_commands_.has_value()) {
            unanswered_commands_->on_answer_connection_lost(id);
        }
        PUBSUB_LOG(get_logger(), departure_level(), "FixOrderGatewayThread: sequencer ER inbound connection {} lost: {}", id.get_value(), reason);
    } else {
        progress_metrics_.count_session_lost();
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info, "FixOrderGatewayThread: FIX client connection {} lost: {} -- active sessions: {}",
                   id.get_value(), reason, sessions_.size());
    }
}

void FixOrderGatewayThread::on_raw_socket_message(const pubsub_itc_fw::EventMessage& message) {
    const pubsub_itc_fw::ConnectionID& connection_id = message.connection_id();
    const uint8_t* data = message.payload();
    const int available = message.payload_size();
    const int64_t event_tail_position = message.tail_position();

    if (data == nullptr || available <= 0) {
        return;
    }

    // The gateway's ingress instant, taken before anything is parsed, which is as close to
    // "the order entered the venue" as this process can observe. It is stamped on every
    // order forwarded out of this event and returned on the acknowledging ExecutionReport,
    // where it becomes the start of the round-trip measurement.
    //
    // Per read event, not per message: several orders can arrive in one TCP read, and they
    // did all arrive at this instant. Timing each separately would need a clock read per
    // message on the hot path to measure a difference that is parsing cost, not venue
    // latency -- and would flatter the second order in every batch.
    current_read_ingress_ns_ = config_.wall_clock->now_ns();

    PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Debug, "FixOrderGatewayThread: {} raw bytes received on connection {} ({}) at tail {}", available,
               connection_id.get_value(), connection_id.service_name(), event_tail_position);

    // Hex-dump only when Trace logging is active, and only the first few hundred
    // bytes. The hex string is expensive to build so we guard it with a level check.
    if (get_logger().log_level() <= pubsub_itc_fw::FwLogLevel{pubsub_itc_fw::FwLogLevel::Trace}) {
        constexpr int hex_dump_limit = 256;
        const int hex_dump_length = (available < hex_dump_limit) ? available : hex_dump_limit;
        PUBSUB_LOG_STR(get_logger(), pubsub_itc_fw::FwLogLevel::Trace, pubsub_itc_fw::StringUtils::hex_dump(data, hex_dump_length));
    }

    // Create a session on first data from this connection if not already present.
    // piecewise_construct is required because FixSession has no copy or move constructor
    // (it captures a lambda referencing its own members). std::map::emplace with a direct
    // value argument would try to copy/move-construct; piecewise_construct with
    // forward_as_tuple constructs the key and value in-place directly inside the map node,
    // bypassing any copy or move.

    auto it = sessions_.find(connection_id);
    if (it == sessions_.end()) {
#ifdef PUBSUB_ITC_FW_THREAD_CHECKS
        sessions_owner_.check();
#endif
        sessions_.emplace(
            std::piecewise_construct, std::forward_as_tuple(connection_id),
            std::forward_as_tuple(
                connection_id, get_logger(),
                [this, connection_id](const ParsedFixMessage& parsed_message, const fix_codec::FixMessageReader& reader) {
                    auto sit = sessions_.find(connection_id);
                    if (sit == sessions_.end()) {
                        return;
                    }
                    FixSession& session = sit->second;
                    const std::string_view type = parsed_message.msg_type();

                    // The gate, before the branch on type, so no parsed_message reaches a handler
                    // without its place in the member's stream being decided first. The Logon is
                    // the exception and is judged later: when it arrives the venue does not yet
                    // know what to expect, because that comes back on SessionBoundAck.
                    // Session-level messages are acted on even while a gap is open. The ordering
                    // rule below exists so that a cancel cannot overtake the order it cancels;
                    // none of these is an order or a cancel, and holding them back does not
                    // protect anything -- it breaks the very thing the gap is waiting for.
                    //
                    // Both halves of that were measured rather than reasoned. With everything
                    // blocked, a member recovering a gap saw silence, sent a TestRequest, got no
                    // answer and aborted the session. With only Heartbeat and TestRequest let
                    // through it deadlocked instead: the member's own ResendRequest is sent at ITS
                    // current number, which during a venue-side gap is by definition above what
                    // the venue expects, so it was discarded as part of the gap -- the venue
                    // waiting for messages the member could not send until the venue answered a
                    // request it had thrown away.
                    //
                    // Logout is deliberately NOT here. It ends a session, so a badly numbered one
                    // should be questioned like any other parsed_message.
                    //
                    // They still pass through the gate: their numbers are checked, the counter
                    // advances, and a too-low one still ends the session. What they do not do is
                    // wait.
                    const bool is_session_level =
                        (type == MsgType::Heartbeat || type == MsgType::TestRequest || type == MsgType::ResendRequest || type == MsgType::SequenceReset);

                    // A SequenceReset without GapFillFlag=Y resets the member's numbering. FIXT.1.1 says the receiver
                    // ignores its MsgSeqNum and expects NewSeqNo next, so it does not pass the check below.
                    if (type == MsgType::SequenceReset && session.session_established && !is_gap_fill(parsed_message)) {
                        reset_inbound_sequence(session, parsed_message);
                        return;
                    }

                    if (type != MsgType::Logon && session.session_established) {
                        switch (classify_inbound_sequence(session, parsed_message)) {
                            case InboundSequence::InSequence:
                                ++session.expected_inbound_seq_num;
                                if (type == MsgType::SequenceReset) {
                                    // A gap fill, numbered where the run it fills begins. The numbers from its own up to
                                    // NewSeqNo carried nothing the venue is to act on, so the next parsed_message expected is NewSeqNo.
                                    advance_expected_inbound(session, new_seq_no_of(parsed_message), "gap fill");
                                }
                                if (session.inbound_gap_open && session.expected_inbound_seq_num > session.inbound_gap_through) {
                                    session.inbound_gap_open = false;
                                    cancel_timer(session.resend_request_timer_id);
                                    session.resend_request_timer_id = pubsub_itc_fw::TimerID{};
                                    publish_open_gaps();
                                    PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info,
                                               "FixOrderGatewayThread: connection {} comp_id='{}' the gap is closed -- caught up to MsgSeqNum={}",
                                               connection_id.get_value(), session.client_comp_id, session.inbound_gap_through);
                                }
                                break;
                            case InboundSequence::Gap:
                                request_missing_messages(session, inbound_seq_num_of(parsed_message));
                                if (!is_session_level) {
                                    return; // the venue does not have what came before it
                                }
                                break; // acted on anyway: recovery is made of these messages
                            case InboundSequence::Duplicate:
                                PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Debug,
                                           "FixOrderGatewayThread: connection {} discarding MsgType='{}' MsgSeqNum={} marked PossDupFlag -- already processed",
                                           connection_id.get_value(), type, inbound_seq_num_of(parsed_message));
                                return;
                            case InboundSequence::TooLow:
                                end_session_on_sequence_error(session, inbound_seq_num_of(parsed_message));
                                return;
                            case InboundSequence::Unnumbered:
                                // A required header field, so this cannot normally arrive here; the
                                // reject path is where a parsed_message without one lands.
                                return;
                        }
                    }

                    if (type == MsgType::Logon) {
                        handle_logon(session, parsed_message);
                    } else if (!session.session_established) {
                        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Warning,
                                   "FixOrderGatewayThread: connection {} ({}) MsgType='{}' before Logon -- disconnecting", connection_id.get_value(),
                                   connection_id.service_name(), type);
                        disconnect_session(session, "first message was not Logon");
                    } else if (type == MsgType::Heartbeat) {
                        handle_heartbeat(session, parsed_message);
                    } else if (type == MsgType::TestRequest) {
                        handle_test_request(session, parsed_message);
                    } else if (type == MsgType::Logout) {
                        handle_logout(session, parsed_message);
                    } else if (type == MsgType::ResendRequest) {
                        handle_resend_request(session, parsed_message);
                    } else if (type == MsgType::SequenceReset) {
                        // Acted on above, where its number is checked: it changes nothing but the numbering.
                    } else if (type == MsgType::NewOrderSingle) {
                        handle_new_order_single(session, parsed_message, reader);
                    } else if (type == MsgType::OrderCancelRequest) {
                        handle_order_cancel_request(session, parsed_message);
                    } else if (type == MsgType::TradingSessionStatusRequest) {
                        handle_trading_session_status_request(session, parsed_message);
                    } else {
                        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info, "FixOrderGatewayThread: connection {} ({}) ignoring MsgType='{}'",
                                   connection_id.get_value(), connection_id.service_name(), type);
                    }
                },
                [this, connection_id](const ParsedFixMessage& parsed_message, const fix_codec::FixReject& reject) {
                    auto sit = sessions_.find(connection_id);
                    if (sit == sessions_.end()) {
                        return;
                    }
                    FixSession& session = sit->second;

                    // Sequence position is decided here too, and first. A rejected parsed_message has
                    // still consumed its number, so a counter that skipped this path would sit
                    // below where the member actually is and see gaps that are not there. And a
                    // parsed_message whose place in the stream is unknown cannot be trusted whatever
                    // else is wrong with it.
                    if (session.session_established && parsed_message.msg_type() != MsgType::Logon) {
                        switch (classify_inbound_sequence(session, parsed_message)) {
                            case InboundSequence::InSequence:
                                ++session.expected_inbound_seq_num;
                                if (session.inbound_gap_open && session.expected_inbound_seq_num > session.inbound_gap_through) {
                                    session.inbound_gap_open = false;
                                    cancel_timer(session.resend_request_timer_id);
                                    session.resend_request_timer_id = pubsub_itc_fw::TimerID{};
                                    publish_open_gaps();
                                }
                                break; // fall through to the Reject below: it consumed its number
                            case InboundSequence::Gap:
                                // No Reject. It arrives again inside the resend and is rejected then,
                                // at the point the venue can place it -- rather than a Reject naming
                                // a parsed_message the venue is simultaneously asking to be sent again.
                                request_missing_messages(session, inbound_seq_num_of(parsed_message));
                                return;
                            case InboundSequence::Duplicate:
                                return;
                            case InboundSequence::TooLow:
                                end_session_on_sequence_error(session, inbound_seq_num_of(parsed_message));
                                return;
                            case InboundSequence::Unnumbered:
                                // Reject it, but do not advance: it consumed some number and the
                                // venue cannot know which, and assuming is how a counter drifts. The
                                // next parsed_message reveals a gap and the resend repairs it.
                                break;
                        }
                    }

                    char text[128];
                    const std::string_view description = reject.describe(text, sizeof(text));
                    // A parsed_message that fails validation before the session is established, or an
                    // invalid Logon, cannot be handled -- disconnect. An established session
                    // gets a FIX Reject (35=3).
                    if (parsed_message.msg_type() == MsgType::Logon || !session.session_established) {
                        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info,
                                   "FixOrderGatewayThread: connection {} MsgType='{}' failed FIX validation ({}) before session established -- disconnecting",
                                   connection_id.get_value(), parsed_message.msg_type(), description);
                        disconnect_session(session, "message failed FIX validation");
                    } else {
                        send_fix_reject(session, parsed_message, reject);
                    }
                }));

        sessions_.at(connection_id).logon_timeout_timer_id = start_one_off_timer(config_.logon_timeout);

        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info,
                   "FixOrderGatewayThread: connection {} new FIX session, waiting for Logon "
                   "(timeout {}s) -- active sessions: {}",
                   connection_id.get_value(), config_.logon_timeout.count(), sessions_.size());

        it = sessions_.find(connection_id);
        // No message is taken from a member's bytes while as many commands are unanswered as the limit allows, not
        // only no further bytes read: what a read brought in at once would otherwise all be forwarded, so the commands
        // waiting to be sent would have no bound (docs/bug_list.md, BUG-0279).
        it->second.parser.stop_while(&members_paused_);
    }

    FixSession& session = it->second;

    // Cumulative-bytes contract reconciliation.
    //
    // payload_size() is the total unconsumed bytes in the MirroredBuffer
    // at enqueue time -- it INCLUDES bytes from previous events that we
    // have already fed to the parser and asked the reactor to commit, if
    // those commits have not yet landed on the tail.
    //
    // The tail can advance partially relative to our in-flight commits:
    // the reactor processes them one at a time. So a naive "tail changed
    // since last event" check would treat the new event as entirely fresh,
    // re-feeding bytes we already fed. The fix is to track absolute byte
    // offsets independent of the reactor's tail value.
    //
    // - absolute_head_seen_     = max event_tail + event_payload_size
    // - absolute_bytes_committed_ = total bytes ever asked to commit
    // - new bytes this event    = absolute_head_seen_ - absolute_bytes_committed_
    // - offset within event window = absolute_bytes_committed_ - event_tail
    //
    // See FixSession.hpp for the full rationale.
    const int64_t event_absolute_head = event_tail_position + static_cast<int64_t>(available);
    if (event_absolute_head > session.absolute_head_seen_) {
        session.absolute_head_seen_ = event_absolute_head;
    }

    const int64_t new_bytes_length64 = session.absolute_head_seen_ - session.absolute_bytes_committed_;
    if (new_bytes_length64 <= 0) {
        // Nothing new in this event; our pending commits will catch up.
        return;
    }

    const int64_t window_offset64 = session.absolute_bytes_committed_ - event_tail_position;
    // window_offset must be within [0, available - new_bytes_length]. Defensive
    // check guards against arithmetic surprises (e.g. an unexpected wrap or
    // a bug in absolute_bytes_committed_).
    if (window_offset64 < 0 || window_offset64 + new_bytes_length64 > static_cast<int64_t>(available)) {
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Error,
                   "FixOrderGatewayThread: connection {} cumulative-bytes invariant violation: "
                   "event_tail={} payload_size={} absolute_head_seen={} absolute_bytes_committed={} "
                   "-- disconnecting",
                   connection_id.get_value(), event_tail_position, available, session.absolute_head_seen_, session.absolute_bytes_committed_);
        disconnect_session(session, "cumulative-bytes invariant violation");
        return;
    }

    const int new_bytes_length = static_cast<int>(new_bytes_length64);
    const uint8_t* new_bytes_ptr = data + static_cast<std::ptrdiff_t>(window_offset64);

    if (!session.preamble_verified) {
        // Preamble check operates on the full unconsumed window starting at
        // `data`. payload_size() is cumulative so `data` still points at
        // the first unverified byte of the session even after multiple
        // events; we have not committed anything yet.
        const size_t bytes_to_check = std::min(static_cast<size_t>(available), expected_preamble.size());

        if (std::memcmp(data, expected_preamble.data(), bytes_to_check) != 0) {
            PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info, "FixOrderGatewayThread: connection {} invalid FIX preamble -- disconnecting",
                       connection_id.get_value());
            disconnect_session(session, "invalid FIX preamble");
            // Commit only the new bytes so the buffer drains correctly.
            commit_raw_bytes(connection_id, static_cast<int64_t>(new_bytes_length));
            session.absolute_bytes_committed_ += new_bytes_length;
            return;
        }

        if (static_cast<size_t>(available) < expected_preamble.size()) {
            // Not enough bytes yet for a full preamble check; don't commit
            // anything (the bytes need to remain in the buffer so the next
            // event sees them too).
            commit_raw_bytes(connection_id, 0);
            return;
        }

        session.preamble_verified = true;
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info, "FixOrderGatewayThread: connection {} FIX preamble verified", connection_id.get_value());
    }

    // feed() returns the number of bytes fully consumed by complete FIX messages.
    // Partial-message bytes at the end of the window are not consumed; the
    // MirroredBuffer retains them by advancing its read pointer only by the
    // consumed count. On the next event the window will begin at those partial
    // bytes, followed by whatever new TCP data arrived, and the parser picks up
    // exactly where it left off.
    const size_t consumed = session.parser.feed(new_bytes_ptr, static_cast<size_t>(new_bytes_length));
    if (capture_ != nullptr && consumed > 0) {
        capture_->capture(FixCapture::Direction::Inbound, new_bytes_ptr, consumed, config_.wall_clock->now_ns());
    }
    commit_raw_bytes(connection_id, static_cast<int64_t>(consumed));
    session.absolute_bytes_committed_ += static_cast<int64_t>(consumed);
}

void FixOrderGatewayThread::on_framework_pdu_message(const pubsub_itc_fw::EventMessage& message) {
    if (test_events_.has_value() && test_events_->on_framework_pdu_message(message)) {
        release_pdu_payload(message);
        return;
    }
    const auto pdu_id = message.pdu_id();

    const bool from_primary_auth_service = auth_service_primary_.owns(message.connection_id());
    const bool from_auth_service = from_primary_auth_service || (config_.ha_enabled && auth_service_secondary_.owns(message.connection_id()));
    if (from_auth_service) {
        // Anything arriving shows the service is answering, so an exchange in progress keeps the connection alive too.
        if (from_primary_auth_service) {
            note_heard_from_authentication_service(auth_service_primary_, "primary");
        } else {
            note_heard_from_authentication_service(auth_service_secondary_, "secondary");
        }
        if (pdu_id == pubsub_itc_fw_app::AuthenticationHeartbeatAnswer::message_pdu_id) {
            release_pdu_payload(message);
        } else if (pdu_id == pubsub_itc_fw_app::AuthenticationChallenge::message_pdu_id) {
            handle_authentication_challenge(message);
        } else if (pdu_id == pubsub_itc_fw_app::AuthenticationResult::message_pdu_id) {
            handle_authentication_result(message);
        } else {
            PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Warning, "FixOrderGatewayThread: unexpected PDU id {} from authentication service -- dropping",
                       pdu_id);
            release_pdu_payload(message);
        }
        return;
    }

    // Session PDUs from the sequencer. They arrive on the connection this gateway already
    // holds outbound to the sequencer -- the same one the bindings and the replay request
    // went out on -- rather than on the inbound listener live reports come in on.
    if (pdu_id == pubsub_itc_fw_app::SessionBoundAck::message_pdu_id) {
        handle_session_bound_ack(message);
        release_pdu_payload(message);
        return;
    }
    if (pdu_id == pubsub_itc_fw_app::OrderAcceptance::message_pdu_id) {
        handle_order_acceptance(message);
        release_pdu_payload(message);
        return;
    }
    if (pdu_id == pubsub_itc_fw_app::CommandRefused::message_pdu_id) {
        handle_command_refused(message);
        release_pdu_payload(message);
        return;
    }
    if (pdu_id == pubsub_itc_fw_app::SessionReplayRecord::message_pdu_id) {
        handle_session_replay_record(message);
        release_pdu_payload(message);
        return;
    }
    if (pdu_id == pubsub_itc_fw_app::SessionReplayComplete::message_pdu_id) {
        handle_session_replay_complete(message);
        release_pdu_payload(message);
        return;
    }

    if (pdu_id != pubsub_itc_fw_app::WalRecord::message_pdu_id) {
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Warning, "FixOrderGatewayThread: unsupported PDU id {} on connection {} -- dropping", pdu_id,
                   message.connection_id().get_value());
        release_pdu_payload(message);
        return;
    }

    auto& arena_buffer = decode_arena_buffer();
    pubsub_itc_fw::BumpAllocator arena(arena_buffer.data(), arena_buffer.size());
    arena.reset();
    size_t arena_bytes_needed = 0;
    size_t bytes_consumed = 0;

    // The sequencer forwards the ExecutionReport wrapped in a WalRecord envelope;
    // the routing metadata (gateway_session_connection_id) rides on the envelope, not
    // inside the DD-derived PDU. Unwrap the envelope, then decode the inner ER.
    pubsub_itc_fw_app::WalRecordView envelope{};
    if (!pubsub_itc_fw_app::decode(envelope, message.payload(), static_cast<size_t>(message.payload_size()), bytes_consumed, arena, arena_bytes_needed)) {
        PUBSUB_LOG_STR(get_logger(), pubsub_itc_fw::FwLogLevel::Warning, "FixOrderGatewayThread: failed to decode WalRecord envelope -- dropping");
        release_pdu_payload(message);
        return;
    }
    if (envelope.pdu_id != static_cast<int16_t>(pubsub_itc_fw_app::PduId::PduIdTag::ExecutionReport)) {
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Warning, "FixOrderGatewayThread: envelope carries unexpected pdu_id {} -- dropping",
                   envelope.pdu_id);
        release_pdu_payload(message);
        return;
    }

    pubsub_itc_fw_app::ExecutionReportView view{};
    if (!pubsub_itc_fw_app::decode(view, envelope.payload.data, envelope.payload.size, bytes_consumed, arena, arena_bytes_needed)) {
        PUBSUB_LOG_STR(get_logger(), pubsub_itc_fw::FwLogLevel::Warning, "FixOrderGatewayThread: failed to decode ExecutionReport -- dropping");
        release_pdu_payload(message);
        return;
    }

    // The last checkpoint before the round trip closes, and the one that makes the outbound
    // half of this gateway measurable at last. The difference between this and
    // order_round_trip_nanoseconds is encoding the report and handing it to the reactor,
    // which is real work on the FIX side and different work on the binary side -- and which
    // until now had no time origin of its own to be measured against. It does not need one:
    // both readings are taken from the same ingress stamp, so their difference is the stage.
    //
    // Restricted to the report that acknowledges a new order, exactly as the round trip
    // below is and for the same reason: every report for an order carries the same ingress
    // stamp, so a Canceled report would record the whole time the order rested on the book.
    if (view.ord_status == pubsub_itc_fw_app::OrdStatus::New) {
        order_path_metrics::observe_checkpoint(execution_report_in_elapsed_histogram_, envelope.has_gateway_ingress_ns, envelope.gateway_ingress_ns,
                                               config_.wall_clock->now_ns());
    }

    // The first report for a command answers it, whichever session it reaches or whether it reaches
    // one at all: the venue has acted on the command, so it is not sent again to a new leader.
    if (unanswered_commands_.has_value() && envelope.has_sender_comp_id && envelope.has_cl_ord_id) {
        static_cast<void>(unanswered_commands_->answered(envelope.sender_comp_id, envelope.cl_ord_id));
    }

    // Counted here, before the report is routed, because an order is answered whether or not its member is still there to
    // hear it. Only the first report of an order answers it: a later cancel report, or the refusal of a cancel, does not.
    if (!envelope.poss_resend && (view.exec_type == pubsub_itc_fw_app::ExecType::New || view.exec_type == pubsub_itc_fw_app::ExecType::Rejected) &&
        !fix_common::is_cancel_rejection(view)) {
        ++orders_answered_;
    }

    // Route to the exact FIX session identified by gateway_session_connection_id, which
    // the gateway stamped on the original NOS envelope and the sequencer echoes here.
    if (!envelope.has_gateway_session_connection_id) {
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Warning,
                   "FixOrderGatewayThread: ExecutionReport OrderID={} ExecID={} has no gateway_session_connection_id -- dropping", view.order_id, view.exec_id);
        report(pubsub_itc_fw_app::ReportDroppedNoSession{view.order_id, view.exec_id});
        release_pdu_payload(message);
        return;
    }

    FixSession* session_ptr = find_session_by_conn_id(envelope.gateway_session_connection_id);
    if (!session_ptr) {
        // Expected after a client disconnect: in-flight ERs and cancel ACKs
        // arrive for sessions that are already gone.
        ++execution_reports_dropped_;
        progress_metrics_.count_report_dropped();
        report_order_progress();
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Debug,
                   "FixOrderGatewayThread: ExecutionReport gateway_session_connection_id={} -- "
                   "client already disconnected -- dropping",
                   envelope.gateway_session_connection_id);
        release_pdu_payload(message);
        return;
    }
    FixSession& session = *session_ptr;

    // A resend is running for this session: hold this report until it finishes.
    //
    // The member is being handed a numbered sequence of messages it missed. A live report
    // sent into the middle of that would take a sequence number the resend still needs, and
    // the member would see the numbering jump. Held here and delivered in order once the
    // replay completes -- the window is one round trip to the sequencer.
    if (session.replay_in_progress) {
        session.deferred_execution_reports.push_back(FixSession::DeferredReport{
            std::vector<uint8_t>(envelope.payload.data, envelope.payload.data + envelope.payload.size), envelope.seq_no, envelope.poss_resend});
        release_pdu_payload(message);
        return;
    }

    ++execution_reports_sent_;
    progress_metrics_.count_report_sent();
    report_order_progress();
    PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Debug, "GW-ER-SENT connection={} OrderID={} ExecID={} gateway_session_connection_id={}",
               session.connection_id.get_value(), view.order_id, view.exec_id, envelope.gateway_session_connection_id);

    // Encode the FIX ExecutionReport into a reusable, growable buffer. encode_execution_report
    // returns an empty view if the buffer is too small (a large ER -- many echoed group
    // instances -- can exceed the starting size), so grow and retry rather than cap the size
    // and silently drop the ER. The buffer grows to the high-water mark and is reused, so no
    // per-ER allocation after warmup. The wire view does not begin at the buffer start --
    // FixMessageWriter frames the header backward.
    // The engine marks a report it cannot prove is new; the gateway is where that becomes a
    // field the member reads. See R-0122.
    if (!send_execution_report_to_session(session, view, /*poss_dup=*/false, 0, envelope.poss_resend)) {
        release_pdu_payload(message);
        return;
    }
    session.last_report_delivered = std::max(session.last_report_delivered, envelope.seq_no);

    // The round trip closes here: the ER is encoded and about to be handed to the reactor
    // for sending. What happens to it afterwards -- kernel, wire, client -- this process
    // cannot see, and is not what the venue is answerable for.
    //
    // Only the ER that acknowledges a new order is measured. Every ER for an order carries
    // the same ingress stamp, so a later Canceled ER would otherwise be recorded as a round
    // trip lasting as long as the order rested on the book. A cancel's own round trip is a
    // different measurement of a different thing.
    if (envelope.has_gateway_ingress_ns && view.ord_status == pubsub_itc_fw_app::OrdStatus::New) {
        const int64_t round_trip_ns = config_.wall_clock->now_ns() - envelope.gateway_ingress_ns;
        // A negative delta is not a fast order. The two ends are stamped by different
        // processes after a gateway failover -- the instance that took the session over
        // sends this ER, and its clock shares no origin with the one that read the order.
        // Recording it would put a nonsense value into _sum and quietly bias every average
        // drawn from the family thereafter, which is not recoverable by any later query.
        if (round_trip_ns >= 0) {
            order_round_trip_histogram_.observe(static_cast<double>(round_trip_ns));
        }
    }

    release_pdu_payload(message);
}

bool FixOrderGatewayThread::send_execution_report_to_session(FixSession& session, const pubsub_itc_fw_app::ExecutionReportView& view, bool poss_dup,
                                                             int64_t orig_sending_time_ns, bool poss_resend) {
    // Encode the FIX ExecutionReport into a reusable, growable buffer. encode_execution_report
    // returns an empty view if the buffer is too small (a large ER -- many echoed group
    // instances -- can exceed the starting size), so grow and retry rather than cap the size
    // and silently drop the ER. The buffer grows to the high-water mark and is reused, so no
    // per-ER allocation after warmup. The wire view does not begin at the buffer start --
    // FixMessageWriter frames the header backward.
    //
    // Shared by the live path and the resend path so the two cannot drift: a resent report
    // differs from a live one only in PossDupFlag and OrigSendingTime, and everything else
    // about it -- encoding, buffer growth, capture, sequence numbering -- must be identical
    // or the member is being told something subtly different about the same event.
    //
    // A report in which the matching engine refuses a request to cancel goes to the member as an
    // OrderCancelReject, not as the rejected ExecutionReport the engine sends. In FIX a rejected
    // ExecutionReport says an order was rejected, and a member must never read that about an order
    // whose cancel was refused (R-0151, BUG-0099). The choice is made here, where live and resent
    // reports meet, so a refused cancel is resent exactly as it was first sent.
    const bool cancel_rejection = fix_common::is_cancel_rejection(view);
    const auto encode = [&]() {
        return cancel_rejection ? encode_order_cancel_reject(view, config_.sender_comp_id, session.client_comp_id, session.outbound_seq_num,
                                                             *config_.wall_clock, execution_report_wire_buffer_.data(), execution_report_wire_buffer_.size(),
                                                             poss_dup, orig_sending_time_ns, poss_resend)
                                : encode_execution_report(view, config_.sender_comp_id, session.client_comp_id, session.outbound_seq_num, *config_.wall_clock,
                                                          execution_report_wire_buffer_.data(), execution_report_wire_buffer_.size(), poss_dup,
                                                          orig_sending_time_ns, poss_resend);
    };
    std::string_view wire = encode();
    while (wire.empty() && execution_report_wire_buffer_.size() < max_execution_report_buffer_size) {
        execution_report_wire_buffer_.resize(execution_report_wire_buffer_.size() * 2);
        wire = encode();
    }
    if (wire.empty()) {
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Error,
                   "FixOrderGatewayThread: connection {} ExecutionReport too large to encode (>{} bytes) -- not sent", session.connection_id.get_value(),
                   execution_report_wire_buffer_.size());
        return false;
    }
    // The number this report went out on, so a later resend can put it back on the same one.
    //
    // Not while a replay is running: those reports are being re-sent onto numbers this record
    // already covers, and appending them would describe the same numbers twice. Not for a
    // report the gateway synthesised either -- those go out through send_fix_to_session, which
    // records nothing, because the sequencer has no copy to replay.
    if (!session.replay_in_progress) {
        fix_common::seq_num_ranges::append(session.report_seq_nums, session.outbound_seq_num);
        fix_common::seq_num_ranges::trim(session.report_seq_nums, fix_common::seq_num_ranges::max_remembered);
    }

    ++session.outbound_seq_num;
    if (capture_ != nullptr) {
        capture_->capture(FixCapture::Direction::Outbound, reinterpret_cast<const uint8_t*>(wire.data()), wire.size(), config_.wall_clock->now_ns());
    }
    std::string readable_execution_report(wire);
    for (char& c : readable_execution_report) {
        if (c == '\x01')
            c = '|';
    }
    PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Debug, "FixOrderGatewayThread: connection {} FIX OUT{} ({} bytes): {}",
               session.connection_id.get_value(), poss_dup ? " (resend)" : "", wire.size(), readable_execution_report);

    send_raw(session.connection_id, wire.data(), static_cast<uint32_t>(wire.size()));
    return true;
}

FixSession* FixOrderGatewayThread::find_session_by_comp_id(std::string_view comp_id) {
    for (auto& [connection_id, session] : sessions_) {
        if (session.client_comp_id == comp_id) {
            return &session;
        }
    }
    return nullptr;
}

bool FixOrderGatewayThread::takes_replay_answer_from(FixSession& session, const pubsub_itc_fw::ConnectionID& from) {
    // The first record or completion for the current request chooses the connection. Only the
    // leading sequencer answers, so a second connection answering means two instances believed
    // they led at once; mixing their records on the member's numbers would send it the wrong
    // orders under the right numbers (BUG-0148), so the second answer is ignored.
    if (!session.replay_answer_from.is_valid()) {
        session.replay_answer_from = pubsub_itc_fw::ConnectionID{from.get_value()};
        return true;
    }
    if (session.replay_answer_from == from) {
        return true;
    }
    PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Warning,
               "FixOrderGatewayThread: connection {} resend request_id={} answered on sequencer connection {} as well as {} -- ignoring the second answer",
               session.connection_id.get_value(), session.replay_request_id, from.get_value(), session.replay_answer_from.get_value());
    return false;
}

FixSession* FixOrderGatewayThread::find_session_by_replay_request(int64_t request_id) {
    if (request_id == 0) {
        return nullptr;
    }
    for (auto& [connection_id, session] : sessions_) {
        if (session.replay_in_progress && session.replay_request_id == request_id) {
            return &session;
        }
    }
    return nullptr;
}

void FixOrderGatewayThread::on_timer_event(pubsub_itc_fw::TimerID timer_id) {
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

    if (timer_id == sequence_report_timer_id_) {
        report_session_sequence_numbers();
        return;
    }

    if (timer_id == order_progress_timer_id_) {
        report_order_progress_on_timer();
        return;
    }

    for (auto& [id, session] : sessions_) {
        if (timer_id == session.logon_timeout_timer_id) {
            if (!session.session_established) {
                PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Warning, "FixOrderGatewayThread: connection {} logon timeout -- disconnecting",
                           id.get_value());
                disconnect_session(session, "logon timeout");
            }
            return;
        }
        if (timer_id == session.sequence_state_timeout_timer_id) {
            if (session.awaiting_sequence_state) {
                PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Warning,
                           "FixOrderGatewayThread: connection {} comp_id='{}' the sequencer did not report this session's numbering within {}s -- "
                           "opening the session at {} anyway; a member expecting a higher number will see a low sequence and disconnect",
                           id.get_value(), session.client_comp_id, sequence_state_timeout.count(), session.outbound_seq_num);
                // The Logon's own number is judged here too, against the number expected of a new session, or the
                // member's first message after it would be taken for a gap.
                establish_session_after_logon_sequence(session, SessionNumbering::NotReportedInTime);
            }
            return;
        }
        if (timer_id == session.resend_request_timer_id) {
            retry_or_abandon_resend_request(session);
            return;
        }
        if (timer_id == session.scram_auth_timeout_timer_id) {
            if (session.auth_pending) {
                PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Warning,
                           "FixOrderGatewayThread: connection {} SCRAM authentication timeout -- disconnecting", id.get_value());
                FixMessage logout;
                logout.set(Tag::MsgType, MsgType::Logout);
                logout.set(Tag::Text, std::string("Authentication service timeout"));
                send_fix_to_session(session, logout);
                disconnect_session(session, "SCRAM authentication timeout");
            }
            return;
        }
    }
}

void FixOrderGatewayThread::on_itc_message([[maybe_unused]] const pubsub_itc_fw::EventMessage& message) {
    // Do nothing
}

// Authentication PDU handlers

void FixOrderGatewayThread::handle_authentication_challenge(const pubsub_itc_fw::EventMessage& message) {
    auto& arena_buffer = decode_arena_buffer();
    pubsub_itc_fw::BumpAllocator arena(arena_buffer.data(), arena_buffer.size());
    arena.reset();

    pubsub_itc_fw_app::AuthenticationChallengeView view{};
    size_t bytes_consumed = 0;
    size_t arena_bytes_needed = 0;

    if (!pubsub_itc_fw_app::decode(view, message.payload(), static_cast<size_t>(message.payload_size()), bytes_consumed, arena, arena_bytes_needed)) {
        PUBSUB_LOG_STR(get_logger(), pubsub_itc_fw::FwLogLevel::Error, "FixOrderGatewayThread: failed to decode AuthenticationChallenge -- dropping");
        release_pdu_payload(message);
        return;
    }

    // Capture the connection ID before releasing the payload buffer.
    const pubsub_itc_fw::ConnectionID& auth_service_connection_id = message.connection_id();
    release_pdu_payload(message);

    // Correlate back to the FIX session using request_id == connection_id.
    FixSession* session_ptr = find_session_by_conn_id(static_cast<int32_t>(view.request_id));
    if (!session_ptr || !session_ptr->auth_pending) {
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Warning,
                   "FixOrderGatewayThread: AuthenticationChallenge request_id={} -- no matching pending session -- dropping", view.request_id);
        return;
    }
    FixSession& session = *session_ptr;

    const std::vector<uint8_t> server_nonce(view.server_nonce.data, view.server_nonce.data + view.server_nonce.size);
    const std::vector<uint8_t> salt(view.salt.data, view.salt.data + view.salt.size);
    const int32_t iterations = view.iterations;

    // Derive the SCRAM proof and the expected ServerSignature locally.
    // The password never leaves the gateway process.
    static const std::string client_key_label = "Client Key";
    static const std::string server_key_label = "Server Key";

    const std::vector<uint8_t> auth_message =
        scram_crypto::compute_auth_message(session.client_comp_id, session.scram_client_nonce, server_nonce, salt.data(), salt.size(), iterations);

    const std::vector<uint8_t> salted_password = scram_crypto::pbkdf2_sha256(session.client_password, salt.data(), salt.size(), iterations);

    // Zero and release the password as soon as the SCRAM derivation is done.
    std::fill(session.client_password.begin(), session.client_password.end(), '\0');
    session.client_password.clear();
    session.client_password.shrink_to_fit();

    const std::vector<uint8_t> client_key = scram_crypto::hmac_sha256(salted_password.data(), salted_password.size(),
                                                                      reinterpret_cast<const uint8_t*>(client_key_label.data()), client_key_label.size());

    const std::vector<uint8_t> stored_key = scram_crypto::sha256(client_key.data(), client_key.size());

    const std::vector<uint8_t> client_signature = scram_crypto::hmac_sha256(stored_key.data(), stored_key.size(), auth_message.data(), auth_message.size());

    static constexpr size_t sha256_size = 32;
    std::vector<uint8_t> client_proof(sha256_size);
    for (size_t i = 0; i < sha256_size; ++i) {
        client_proof[i] = client_key[i] ^ client_signature[i];
    }

    const std::vector<uint8_t> server_key = scram_crypto::hmac_sha256(salted_password.data(), salted_password.size(),
                                                                      reinterpret_cast<const uint8_t*>(server_key_label.data()), server_key_label.size());

    session.scram_expected_server_signature = scram_crypto::hmac_sha256(server_key.data(), server_key.size(), auth_message.data(), auth_message.size());

    pubsub_itc_fw_app::AuthenticationProof proof{};
    proof.request_id = view.request_id;
    proof.client_proof = pubsub_itc_fw_app::BytesView{client_proof.data(), client_proof.size()};
    // Send on the connection the challenge arrived on -- correct for both primary and secondary.
    send_pdu(auth_service_connection_id, pubsub_itc_fw_app::AuthenticationProof::message_pdu_id, 0, proof);

    PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info, "FixOrderGatewayThread: connection {} AuthenticationProof sent request_id={}",
               session.connection_id.get_value(), view.request_id);
}

void FixOrderGatewayThread::handle_authentication_result(const pubsub_itc_fw::EventMessage& message) {
    auto& arena_buffer = decode_arena_buffer();
    pubsub_itc_fw::BumpAllocator arena(arena_buffer.data(), arena_buffer.size());
    arena.reset();

    pubsub_itc_fw_app::AuthenticationResultView view{};
    size_t bytes_consumed = 0;
    size_t arena_bytes_needed = 0;

    if (!pubsub_itc_fw_app::decode(view, message.payload(), static_cast<size_t>(message.payload_size()), bytes_consumed, arena, arena_bytes_needed)) {
        PUBSUB_LOG_STR(get_logger(), pubsub_itc_fw::FwLogLevel::Error, "FixOrderGatewayThread: failed to decode AuthenticationResult -- dropping");
        release_pdu_payload(message);
        return;
    }

    release_pdu_payload(message);

    FixSession* session_ptr = find_session_by_conn_id(static_cast<int32_t>(view.request_id));
    if (!session_ptr || !session_ptr->auth_pending) {
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Warning,
                   "FixOrderGatewayThread: AuthenticationResult request_id={} -- no matching pending session -- dropping", view.request_id);
        return;
    }
    FixSession& session = *session_ptr;
    session.auth_pending = false;
    cancel_timer(session.scram_auth_timeout_timer_id);

    if (view.outcome != pubsub_itc_fw_app::AuthenticationOutcome::Granted) {
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Warning, "FixOrderGatewayThread: connection {} authentication failed outcome={} -- sending Logout",
                   session.connection_id.get_value(), static_cast<int32_t>(view.outcome));
        FixMessage logout;
        logout.set(Tag::MsgType, MsgType::Logout);
        logout.set(Tag::Text, std::string("Authentication failed"));
        send_fix_to_session(session, logout);
        report_logon_refused(session, pubsub_itc_fw_app::LogonRefusal::AuthenticationFailed, 0, 0);
        disconnect_session(session, "authentication failed");
        return;
    }

    // Verify ServerSignature to confirm we are speaking to the genuine service.
    const std::vector<uint8_t> received_signature(view.server_signature.data, view.server_signature.data + view.server_signature.size);
    if (received_signature != session.scram_expected_server_signature) {
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Warning,
                   "FixOrderGatewayThread: connection {} ServerSignature mismatch -- possible impostor -- sending Logout", session.connection_id.get_value());
        FixMessage logout;
        logout.set(Tag::MsgType, MsgType::Logout);
        logout.set(Tag::Text, std::string("Authentication service identity could not be verified"));
        send_fix_to_session(session, logout);
        report_logon_refused(session, pubsub_itc_fw_app::LogonRefusal::SignatureMismatch, 0, 0);
        disconnect_session(session, "ServerSignature mismatch");
        return;
    }

    // Authenticated, and the service has proved it is the genuine one -- so the
    // provisioning it just sent can be trusted, and this is the point to act on it.
    //
    // A session is provisioned against a primary gateway instance and optionally a backup,
    // and may log on to either. Landing anywhere else is refused: without that, pinning is
    // a convention the member happens to follow rather than a rule, and none of the
    // recovery guarantees it exists to support would hold -- the venue could not say which
    // two instances hold a session's state if the session could appear on any of them.
    //
    // A member with no primary provisioned is not pinned and is let in wherever it landed.
    // That is the "said nothing" case, not a third instance number: absence has to carry it
    // because instances are numbered from 1.
    if (view.has_primary_gateway_instance) {
        const int16_t primary_instance = view.primary_gateway_instance;
        const bool has_backup = view.has_backup_gateway_instance;
        const int16_t backup_instance = has_backup ? view.backup_gateway_instance : static_cast<int16_t>(0);
        const bool provisioned_here = config_.instance_id == primary_instance || (has_backup && config_.instance_id == backup_instance);

        if (!provisioned_here) {
            PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Warning,
                       "FixOrderGatewayThread: connection {} comp_id='{}' logon refused -- this is gateway instance {}, "
                       "and the session is provisioned for primary={} backup={}",
                       session.connection_id.get_value(), session.client_comp_id, config_.instance_id, primary_instance,
                       has_backup ? std::to_string(backup_instance) : std::string("(none)"));
            FixMessage logout;
            logout.set(Tag::MsgType, MsgType::Logout);
            // The member is authenticated, so naming its own provisioning tells it nothing
            // it is not entitled to and saves an operator call to find out where to go.
            logout.set(Tag::Text, fmt::format("Session not provisioned for gateway instance {} -- use instance {}{}", config_.instance_id, primary_instance,
                                              has_backup ? fmt::format(" or {}", backup_instance) : std::string()));
            send_fix_to_session(session, logout);
            report_logon_refused(session, pubsub_itc_fw_app::LogonRefusal::NotProvisionedHere, primary_instance, backup_instance);
            disconnect_session(session, "session not provisioned for this gateway instance");
            return;
        }

        // Logged at the accepted instance too, and naming the numbers rather than merely
        // saying "accepted": a hop that drops the provisioning leaves the gateway letting
        // everyone in everywhere, which looks identical to a correctly unpinned venue
        // unless the values themselves are visible.
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info,
                   "FixOrderGatewayThread: comp_id='{}' provisioned for gateway instances primary={} backup={} -- "
                   "this is instance {} ({})",
                   session.client_comp_id, primary_instance, has_backup ? std::to_string(backup_instance) : std::string("(none)"), config_.instance_id,
                   config_.instance_id == primary_instance ? "primary" : "backup");
        report(pubsub_itc_fw_app::SessionProvisioned{session.client_comp_id, primary_instance, backup_instance, config_.instance_id});
    }

    // Cancel-on-disconnect for this comp id, provisioned in the database and delivered with
    // the authentication result. Absent leaves the optionals empty, which means this member
    // expressed no preference and the gateway's configured defaults apply.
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
                   "FixOrderGatewayThread: connection {} comp_id='{}' logon refused -- throttle limits out of range: new orders={} amends={} cancels={} "
                   "(each must be from 0 to {})",
                   session.connection_id.get_value(), session.client_comp_id, throttle_limits.max_place_per_second, throttle_limits.max_amend_per_second,
                   throttle_limits.max_cancel_per_second, fix_common::ThrottleLimits::max_permitted_per_second);
        FixMessage logout;
        logout.set(Tag::MsgType, MsgType::Logout);
        logout.set(Tag::Text, std::string("Session limits could not be applied"));
        send_fix_to_session(session, logout);
        report_logon_refused(session, pubsub_itc_fw_app::LogonRefusal::LimitsOutOfRange, 0, 0);
        disconnect_session(session, "throttle limits out of range");
        return;
    }
    session.throttles = fix_common::SessionThrottles(throttle_limits);
    // Logged for every logon, naming the numbers, because a hop that drops them leaves the
    // session unlimited, which looks the same as a member provisioned with no limits unless the
    // values themselves are visible.
    PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info,
               "FixOrderGatewayThread: comp_id='{}' throttle limits per second for this session: new orders={} amends={} cancels={} (0 means no limit)",
               session.client_comp_id, throttle_limits.max_place_per_second, throttle_limits.max_amend_per_second, throttle_limits.max_cancel_per_second);
    report(pubsub_itc_fw_app::ThrottleApplied{session.client_comp_id, throttle_limits.max_place_per_second, throttle_limits.max_amend_per_second,
                                              throttle_limits.max_cancel_per_second});

    // Authenticated and provisioned. Bind the session BEFORE replying, and wait for the
    // venue to say where its numbering stands.
    //
    // The Logon reply is itself a numbered message, so it cannot be sent until that is
    // known. Replying first and adjusting afterwards was the original mistake and it
    // defeated the whole mechanism: the member was sent a Logon at sequence 1 and everything
    // after it at 3065, so the one message that establishes the session was the one message
    // carrying a number the member could not accept.
    announce_session_bound(session);
    session.awaiting_sequence_state = true;
    session.sequence_state_timeout_timer_id = start_one_off_timer(sequence_state_timeout);

    if (session.cancel_on_disconnect_enabled.has_value() || session.cancel_on_disconnect_grace_period_seconds.has_value()) {
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info,
                   "FixOrderGatewayThread: comp_id='{}' cancel-on-disconnect provisioned: enabled={} grace_period={}", session.client_comp_id,
                   session.cancel_on_disconnect_enabled.has_value() ? (*session.cancel_on_disconnect_enabled ? "true" : "false") : "(gateway default)",
                   session.cancel_on_disconnect_grace_period_seconds.has_value() ? std::to_string(*session.cancel_on_disconnect_grace_period_seconds) + "s"
                                                                                 : std::string("(gateway default)"));
    }

    // If this comp id dropped and got back inside its grace period, its orders are still
    // resting and must not be cancelled. This is the case the whole feature exists for: a
    // gateway dies, the member reconnects to another instance, and its book survives.
    if (reclaim_grace_session(session.client_comp_id)) {
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info,
                   "FixOrderGatewayThread: comp_id='{}' reconnected within the grace period -- the venue leaves its orders resting", session.client_comp_id);
        report(pubsub_itc_fw_app::SessionReclaimed{session.client_comp_id});
    }
}

void FixOrderGatewayThread::complete_session_establishment(FixSession& session, SessionNumbering numbering) {
    if (!session.awaiting_sequence_state) {
        return;
    }
    session.awaiting_sequence_state = false;
    cancel_timer(session.sequence_state_timeout_timer_id);

    // Sent now that the session's numbering is settled, so this message and every one after
    // it belong to the same sequence -- which is what lets the member spot a gap and ask.
    FixMessage reply;
    reply.set(Tag::MsgType, MsgType::Logon);
    reply.set(Tag::EncryptMethod, 0);
    reply.set(Tag::HeartBtInt, session.heartbeat_interval);
    reply.set(Tag::DefaultApplVerID, std::string("9"));
    send_fix_to_session(session, reply);

    session.session_established = true;

    // Told at once what the venue is doing, so that a member logging on before the market opens, or after it closes,
    // knows why its orders would be refused (docs/venue/trading_day_plan.md, section 4.2).
    if (trading_session_.has_value()) {
        send_trading_session_status(session, {});
    }

    // Now that the numbering is settled, ask for the reports produced for this member while it had no
    // connection. The leading sequencer sends any there are as ordinary reports, which this gateway
    // numbers on from here (R-0005, docs/bug_list.md BUG-0088).
    pubsub_itc_fw_app::UndeliveredReportsRequest undelivered{};
    undelivered.comp_id = session.client_comp_id;
    undelivered.gateway_protocol_id = gateway_ids::fix_order_gateway;
    undelivered.gateway_instance_id = config_.instance_id;
    undelivered.gateway_session_connection_id = session.connection_id.get_value();
    forward_pdu_to_sequencers(pubsub_itc_fw_app::UndeliveredReportsRequest::message_pdu_id, undelivered);

    progress_metrics_.count_session_established();
    PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info,
               "FixOrderGatewayThread: connection {} authentication succeeded -- FIX session established comp_id='{}'", session.connection_id.get_value(),
               session.client_comp_id);
    report(
        pubsub_itc_fw_app::SessionEstablished{session.client_comp_id, session.connection_id.get_value(), numbering == SessionNumbering::ConfirmedBySequencer});
}

void FixOrderGatewayThread::report_logon_refused(const FixSession& session, pubsub_itc_fw_app::LogonRefusal reason, int16_t primary_instance,
                                                 int16_t backup_instance) {
    report(pubsub_itc_fw_app::LogonRefused{session.client_comp_id, session.connection_id.get_value(), reason, primary_instance, backup_instance});
}

// FIX session handlers

size_t FixOrderGatewayThread::members_admitted() const {
    size_t admitted = 0;
    for (const auto& [connection, session] : sessions_) {
        if (session.auth_pending || session.awaiting_sequence_state || session.session_established) {
            ++admitted;
        }
    }
    return admitted;
}

void FixOrderGatewayThread::handle_logon(FixSession& session, const ParsedFixMessage& message) {
    cancel_timer(session.logon_timeout_timer_id);
    // client_comp_id is stored as std::string for use beyond this callback;
    // the implicit conversion from string_view copies the bytes here.
    session.client_comp_id = message.get(Tag::SenderCompID);

    // Copy tag 554 (Password) while the string_view into the MirroredBuffer is valid.
    // Never logged: the field is intentionally absent from all log messages.
    const std::string_view password_view = message.get(Tag::Password);
    session.client_password.assign(password_view.data(), password_view.size());

    PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info,
               "FixOrderGatewayThread: connection {} Logon from SenderCompID='{}' -- initiating SCRAM authentication", session.connection_id.get_value(),
               session.client_comp_id);

    // ResetSeqNumFlag=Y: the member wants both sides to restart at 1. Read here, acted on
    // when the venue's remembered numbering arrives -- see handle_session_bound_ack.
    // Stashed, not checked. The venue does not yet know what to expect from this member -- that
    // comes back on SessionBoundAck -- so the Logon's own number is judged retrospectively, in
    // judge_logon_sequence. See docs/fix/inbound_sequence_checking.md.
    session.logon_seq_num = inbound_seq_num_of(message);
    const std::string_view logon_poss_dup = message.get(Tag::PossDupFlag);
    session.logon_poss_dup = (logon_poss_dup == "Y" || logon_poss_dup == "y");

    const std::string_view reset_flag = message.get(Tag::ResetSeqNumFlag);
    session.reset_seq_num_requested = (reset_flag == "Y" || reset_flag == "y");
    if (session.reset_seq_num_requested) {
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info,
                   "FixOrderGatewayThread: connection {} Logon requests ResetSeqNumFlag=Y -- starting this session's numbering at 1",
                   session.connection_id.get_value());
    }

    const std::string_view heartbeat_interval_text = message.get(Tag::HeartBtInt);
    session.heartbeat_interval = 30;
    if (!heartbeat_interval_text.empty()) {
        std::from_chars(heartbeat_interval_text.data(), heartbeat_interval_text.data() + heartbeat_interval_text.size(), session.heartbeat_interval);
    }

    // At most members_most_connected members, so that what the members can have waiting in this gateway stays within what
    // its queues are sized for (docs/availability/bounding_what_a_gateway_has_read.md).
    if (members_admitted() >= config_.members_most_connected) {
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Warning,
                   "FixOrderGatewayThread: connection {} Logon from SenderCompID='{}' refused -- this gateway instance already serves {} members, its most",
                   session.connection_id.get_value(), session.client_comp_id, config_.members_most_connected);
        FixMessage logout;
        logout.set(Tag::MsgType, MsgType::Logout);
        logout.set(Tag::Text,
                   "This gateway instance serves at most " + std::to_string(config_.members_most_connected) + " members; log on to another instance");
        send_fix_to_session(session, logout);
        disconnect_session(session, "this gateway instance serves its most members");
        return;
    }

    // The primary authentication service if it is answering, the secondary if it is not.
    const pubsub_itc_fw::ConnectionID auth_connection_id = authentication_connection_for_logon();
    if (auth_connection_id.is_valid() && auth_connection_id == auth_service_secondary_.connection_id()) {
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Warning,
                   "FixOrderGatewayThread: connection {} the primary authentication service is not connected and answering -- using the secondary",
                   session.connection_id.get_value());
    }
    if (!auth_connection_id.is_valid()) {
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Warning,
                   "FixOrderGatewayThread: connection {} Logon rejected -- no authentication service is connected and answering",
                   session.connection_id.get_value());
        FixMessage logout;
        logout.set(Tag::MsgType, MsgType::Logout);
        logout.set(Tag::Text, std::string("Authentication service unavailable"));
        send_fix_to_session(session, logout);
        disconnect_session(session, "authentication service not connected");
        return;
    }

    uint8_t nonce_bytes[scram_client_nonce_size];
    if (RAND_bytes(nonce_bytes, static_cast<int>(sizeof(nonce_bytes))) != 1) {
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Error, "FixOrderGatewayThread: connection {} RAND_bytes failed -- disconnecting",
                   session.connection_id.get_value());
        disconnect_session(session, "failed to generate client nonce");
        return;
    }
    session.scram_client_nonce.assign(nonce_bytes, nonce_bytes + sizeof(nonce_bytes));
    session.auth_pending = true;

    pubsub_itc_fw_app::AuthenticationRequest auth_request{};
    auth_request.request_id = static_cast<int64_t>(session.connection_id.get_value());
    auth_request.comp_id = session.client_comp_id;
    auth_request.client_nonce = pubsub_itc_fw_app::BytesView{session.scram_client_nonce.data(), session.scram_client_nonce.size()};
    send_pdu(auth_connection_id, pubsub_itc_fw_app::AuthenticationRequest::message_pdu_id, 0, auth_request);

    // Arm a timeout so the session is not left pending indefinitely if the
    // authentication service is slow or loses the request.
    session.scram_auth_timeout_timer_id = start_one_off_timer(config_.scram_auth_timeout);

    PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info,
               "FixOrderGatewayThread: connection {} AuthenticationRequest sent request_id={} comp_id='{}' timeout={}s", session.connection_id.get_value(),
               auth_request.request_id, session.client_comp_id, config_.scram_auth_timeout.count());
}

void FixOrderGatewayThread::handle_heartbeat(FixSession& session, [[maybe_unused]] const ParsedFixMessage& message) {
    PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Debug, "FixOrderGatewayThread: connection {} Heartbeat", session.connection_id.get_value());

    FixMessage reply;
    reply.set(Tag::MsgType, MsgType::Heartbeat);
    send_fix_to_session(session, reply);
}

void FixOrderGatewayThread::handle_test_request(FixSession& session, const ParsedFixMessage& message) {
    PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info, "FixOrderGatewayThread: connection {} TestRequest", session.connection_id.get_value());

    FixMessage reply;
    reply.set(Tag::MsgType, MsgType::Heartbeat);
    reply.set(112, message.get(112)); // TestReqID -- set(int, string_view) copies into the reply
    send_fix_to_session(session, reply);
}

void FixOrderGatewayThread::handle_logout(FixSession& session, const ParsedFixMessage& message) {
    PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info, "FixOrderGatewayThread: connection {} Logout: {}", session.connection_id.get_value(),
               message.get(Tag::Text));

    FixMessage reply;
    reply.set(Tag::MsgType, MsgType::Logout);
    send_fix_to_session(session, reply);
    // Read by note_session_ended and announce_session_unbound on the connection-lost path that follows: a member that
    // logs out of an established session has said what it wants, so the sequencers are told the session ended and its
    // orders are cancelled at once rather than waiting out a reconnect window it is not going to use. A Logout before
    // the session was established leaves nothing to tell them of (docs/bug_list.md, BUG-0289).
    session.clean_logout = session.session_established;
    session.session_established = false;
    disconnect_session(session, "client sent Logout");
}

void FixOrderGatewayThread::handle_resend_request(FixSession& session, const ParsedFixMessage& message) {
    int begin_seq = 1;
    const std::string_view begin_str = message.get(Tag::BeginSeqNo);
    if (!begin_str.empty()) {
        std::from_chars(begin_str.data(), begin_str.data() + begin_str.size(), begin_seq);
    }

    // EndSeqNo=0, or an absent EndSeqNo, means "everything from BeginSeqNo on". That is what
    // an engine sends after a disconnect, and it is the case that actually happens here.
    // A member is nonetheless entitled to ask for a bounded range, and the bound is honoured:
    // without it a request for fifty messages becomes a replay of every report the session
    // has ever had, read from the WAL on the path live traffic depends on. See BUG-0039.
    int end_seq = 0;
    const std::string_view end_str = message.get(Tag::EndSeqNo);
    if (!end_str.empty()) {
        std::from_chars(end_str.data(), end_str.data() + end_str.size(), end_seq);
    }

    // The member is asking for messages it missed. It gets them.
    //
    // This used to answer every ResendRequest with a blanket SequenceReset-GapFill: the gap
    // was declared administrative and skipped, the session survived, and the member was told
    // nothing about what had happened to its orders. That was the only option available,
    // because a gateway holds no record of what it has sent -- and the reports in question
    // may have been sent by a different gateway instance entirely.
    //
    // The reports are in the sequencer's WAL, each stamped with the session it belongs to,
    // so the answer is to ask for that session's slice and resend it. FIX's own rule is
    // followed: application messages are resent (with PossDupFlag=Y), and only the
    // administrative remainder is gap-filled, which is done when the replay completes.
    //
    // A resend already running is not restarted. A member that is still short of messages once
    // it ends will ask again, and restarting would send again sequence numbers the first pass is
    // still sending, which would make the member ask again, without end.
    if (session.replay_in_progress) {
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info,
                   "FixOrderGatewayThread: connection {} ResendRequest BeginSeqNo={} while a resend is already running -- ignoring the duplicate request",
                   session.connection_id.get_value(), begin_seq);
        return;
    }

    // Where the session had reached. The resend rewinds the outbound number to the start of
    // the gap and replays into it; whatever is left over is gap-filled up to here, so the
    // member ends at the number it would have been at anyway.
    session.replay_resume_seq_num = session.outbound_seq_num;

    // The last number that will be resent for real. A bound the member named is taken as long
    // as it falls inside what the session has actually sent; one at or past the end of the
    // stream asks for nothing the venue has, so it is treated as the open-ended case.
    //
    // The remainder above this, up to where the session had reached, is gap-filled when the
    // replay completes. That is not the member being denied what it asked for -- it asked for
    // no more than the bound -- but it is a consequence worth naming: this gateway holds no
    // store of what it sent, so it replays by rewinding its live outbound number, and the
    // number has to be returned to where it was before the next live report goes out. A
    // gap-fill over the unrequested remainder is the only in-band way to do that. A member
    // wanting the remainder asks for it, which is how a bounded resend is meant to proceed.
    const int last_sent_seq_num = session.replay_resume_seq_num - 1;
    session.replay_end_seq_num = (end_seq > 0 && end_seq < last_sent_seq_num) ? end_seq : last_sent_seq_num;

    session.outbound_seq_num = begin_seq;
    session.replay_in_progress = true;
    send_replay_request(session);

    PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info,
               "FixOrderGatewayThread: connection {} comp_id='{}' ResendRequest BeginSeqNo={} EndSeqNo={} -- requesting this session's reports from the "
               "sequencer (request_id={}, resending {}..{}, {} of those numbers held a report, will resume at {})",
               session.connection_id.get_value(), session.client_comp_id, begin_seq, end_seq, session.replay_request_id, begin_seq, session.replay_end_seq_num,
               fix_common::seq_num_ranges::count_in(session.report_seq_nums, begin_seq, session.replay_end_seq_num), session.replay_resume_seq_num);
    report(pubsub_itc_fw_app::ResendRequested{session.client_comp_id, session.connection_id.get_value(), begin_seq, end_seq,
                                              static_cast<int64_t>(session.replay_request_id), session.replay_resume_seq_num});
}

void FixOrderGatewayThread::send_replay_request(FixSession& session) {
    // A new identifier each time, so that records and completions still arriving for an earlier
    // request -- one sent before a change of leader -- find no session and are ignored.
    session.replay_request_id = ++next_replay_request_id_;
    session.replay_answer_from = pubsub_itc_fw::ConnectionID{};
    const int first_wanted = session.outbound_seq_num;

    pubsub_itc_fw_app::SessionReplayRequest request{};
    request.request_id = session.replay_request_id;
    request.comp_id = session.client_comp_id;
    request.gateway_protocol_id = gateway_ids::fix_order_gateway;
    // From the beginning of what the WAL still holds. A cursor per session would narrow this,
    // and is the obvious next move if replays ever become frequent enough to matter; the
    // member's own BeginSeqNo cannot serve as one, because it is a FIX session number and
    // the WAL is numbered by the venue's own sequence.
    request.from_seq_no = 0;
    // Ask for exactly the gap the member described, and no more. The sequencer returns the
    // most recent that many reports, which is what a member has missed -- it is the tail of
    // its stream that went undelivered, never the beginning. Asking for everything gets the
    // session's whole retained history: far more messages than the member has room for in
    // its gap, oldest first, so the messages it actually wants never arrive.
    // One report per number in the range that actually held one -- not one per number.
    //
    // Asking for one per number is BUG-0051: the surplus land on numbers that held a Logon or a
    // heartbeat, the member counts every message it is handed, and the two sides come out of
    // the resend one apart for each. What the record covers is what the venue can replay, and
    // the rest is gap-filled during placement.
    //
    // Counted from where the resend has reached, not from where it began. When this asks again
    // after a change of leader, the reports already placed on the member's numbers are not asked
    // for a second time, so the member never receives a number twice.
    const int wanted = fix_common::seq_num_ranges::count_in(session.report_seq_nums, first_wanted, session.replay_end_seq_num);
    request.max_records = wanted > 0 ? wanted : 1;

    // And which reports those are, rather than trusting the sequencer to guess the end of the
    // stream the member meant. The reports above this range are recent ones, so the record
    // covers them and they can be counted exactly. Without this a bounded request out of the
    // middle of a session's history is answered with the most recent reports wearing the
    // numbers asked for -- BUG-0053.
    request.skip_most_recent = fix_common::seq_num_ranges::count_in(session.report_seq_nums, session.replay_end_seq_num + 1, session.replay_resume_seq_num - 1);
    forward_pdu_to_sequencers(pubsub_itc_fw_app::SessionReplayRequest::message_pdu_id, request);
}

void FixOrderGatewayThread::send_waiting_replay_requests_again(int32_t new_epoch) {
    // Only the leader answers a request. One sent while no instance led was declined by every
    // sequencer, and one sent to a leader that stopped before finishing its answer will never be
    // finished, so each resend still waiting asks the new leader for what it has not yet placed.
    // A resend whose first request is still on its way to this same leader is asked for again as
    // well; the answer to the first request is then ignored, because it carries the old identifier.
    for (auto& [connection_id, session] : sessions_) {
        if (!session.replay_in_progress) {
            continue;
        }
        const int64_t previous_request_id = session.replay_request_id;
        send_replay_request(session);
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info,
                   "FixOrderGatewayThread: connection {} comp_id='{}' a new sequencer leads (epoch {}) while a resend waits -- asking it for {}..{} "
                   "(request_id={}, replacing request_id={})",
                   session.connection_id.get_value(), session.client_comp_id, new_epoch, session.outbound_seq_num, session.replay_end_seq_num,
                   session.replay_request_id, previous_request_id);
        report(pubsub_itc_fw_app::ReplayAskedAgain{session.client_comp_id, session.connection_id.get_value(), static_cast<int64_t>(session.replay_request_id)});
    }
}

void FixOrderGatewayThread::handle_command_refused(const pubsub_itc_fw::EventMessage& message) {
    auto& arena_buffer = decode_arena_buffer();
    pubsub_itc_fw::BumpAllocator arena(arena_buffer.data(), arena_buffer.size());
    arena.reset();
    size_t bytes_consumed = 0;
    size_t arena_bytes_needed = 0;

    pubsub_itc_fw_app::CommandRefusedView view{};
    if (!pubsub_itc_fw_app::decode(view, message.payload(), static_cast<size_t>(message.payload_size()), bytes_consumed, arena, arena_bytes_needed)) {
        PUBSUB_LOG_STR(get_logger(), pubsub_itc_fw::FwLogLevel::Warning, "FixOrderGatewayThread: failed to decode CommandRefused -- dropping");
        return;
    }

    // The refusal answers the command, whether or not the member can still be told: the venue has decided it, and it
    // is not sent again to a new leader.
    if (unanswered_commands_.has_value()) {
        static_cast<void>(unanswered_commands_->answered(view.sender_comp_id, view.cl_ord_id));
    }

    FixSession* session = find_session_by_conn_id(view.gateway_session_connection_id);
    if (session == nullptr || session->client_comp_id != view.sender_comp_id) {
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info,
                   "FixOrderGatewayThread: the sequencer refused comp_id='{}' ClOrdID={}, whose ClOrdID was first used by record {}, but the member is no "
                   "longer connected on connection {} -- it cannot be told",
                   view.sender_comp_id, view.cl_ord_id, view.first_seq_no, view.gateway_session_connection_id);
        return;
    }
    // A resend is running for this session: the refusal waits, as a report does, until it is complete, and then goes in
    // the order it came. Sent now, it would take a number the resend still needs (docs/bug_list.md, BUG-0290).
    if (session->replay_in_progress) {
        session->deferred_execution_reports.push_back(
            FixSession::DeferredReport{std::vector<uint8_t>(message.payload(), message.payload() + message.payload_size()), view.first_seq_no, false, true});
        return;
    }
    tell_member_of_refusal(*session, view, arena);
}

void FixOrderGatewayThread::tell_member_of_refusal(FixSession& session_ref, const pubsub_itc_fw_app::CommandRefusedView& view,
                                                   pubsub_itc_fw::BumpAllocator& arena) {
    FixSession* session = &session_ref;
    const auto [command, why_not] = fix_common::decode_refused_command(view, arena);
    const fix_common::SequencerRefusalAnswer refusal = fix_common::answer_to_sequencer_refusal(view.reason);
    if (!command.has_value()) {
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Warning,
                   "FixOrderGatewayThread: CommandRefused for comp_id='{}' ClOrdID={}: {} -- the member is not told", view.sender_comp_id, view.cl_ord_id,
                   why_not);
        return;
    }
    if (command->kind == fix_common::RefusedCommand::Kind::NewOrder) {
        const pubsub_itc_fw_app::NewOrderSingleView& order = command->order;
        ++orders_refused_;
        progress_metrics_.count_order_refused();
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info,
                   "FixOrderGatewayThread: connection {} comp_id='{}' NewOrderSingle ClOrdID={} refused by the sequencer ({}): {} (record {})",
                   session->connection_id.get_value(), session->client_comp_id, order.cl_ord_id, pubsub_itc_fw_app::to_string(view.reason), refusal.text,
                   view.first_seq_no);
        const char side = static_cast<char>(order.side);
        send_reject_execution_report(*session, order.cl_ord_id, order.symbol, std::string_view(&side, 1), order.order_qty, refusal.text, refusal.order_reason);
        return;
    }
    const pubsub_itc_fw_app::OrderCancelRequestView& request = command->cancel;
    ++cancels_refused_;
    PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info,
               "FixOrderGatewayThread: connection {} comp_id='{}' OrderCancelRequest ClOrdID={} OrigClOrdID={} refused by the sequencer ({}): {} "
               "(record {})",
               session->connection_id.get_value(), session->client_comp_id, request.cl_ord_id, request.orig_cl_ord_id,
               pubsub_itc_fw_app::to_string(view.reason), refusal.text, view.first_seq_no);
    refuse_cancel(*session, view.has_member_msg_seq_num ? view.member_msg_seq_num : 0, request.cl_ord_id, refusal.cancel_reason, refusal.text);
}

void FixOrderGatewayThread::handle_order_acceptance(const pubsub_itc_fw::EventMessage& message) {
    auto& arena_buffer = decode_arena_buffer();
    pubsub_itc_fw::BumpAllocator arena(arena_buffer.data(), arena_buffer.size());
    arena.reset();
    size_t bytes_consumed = 0;
    size_t arena_bytes_needed = 0;

    pubsub_itc_fw_app::OrderAcceptanceView view{};
    if (!pubsub_itc_fw_app::decode(view, message.payload(), static_cast<size_t>(message.payload_size()), bytes_consumed, arena, arena_bytes_needed)) {
        PUBSUB_LOG_STR(get_logger(), pubsub_itc_fw::FwLogLevel::Warning, "FixOrderGatewayThread: failed to decode OrderAcceptance -- dropping");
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
        send_waiting_replay_requests_again(view.leader_epoch);
    }
    // Only the leader sends this, so it says the leader is on this connection.
    if (unanswered_commands_.has_value()) {
        unanswered_commands_->on_leader_heard(message.connection_id());
    }

    note_trading_session(fix_common::TradingSessionState{view.day_started, view.trading_day, view.phase, view.halted});

    if (view.accepting == venue_accepting_orders_ && view.reason == venue_refusal_reason_) {
        // The sequencer repeats this while the venue is degraded, so most arrivals say nothing
        // new. Logged on the change, not on the arrival -- the same rule the heartbeats follow,
        // and for the same reason: a line per arrival buries the one that matters.
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Debug, "FixOrderGatewayThread: OrderAcceptance unchanged accepting={} held={} no_engine_for={}s",
                   view.accepting, view.held_order_count, view.no_engine_for_seconds);
        return;
    }
    venue_accepting_orders_ = view.accepting;
    venue_refusal_reason_ = view.reason;
    report(pubsub_itc_fw_app::OrderAcceptanceChanged{view.accepting, view.reason == pubsub_itc_fw_app::OrderAcceptanceReason::RecoveryTooLong,
                                                     view.reason == pubsub_itc_fw_app::OrderAcceptanceReason::Halted});

    if (view.accepting) {
        PUBSUB_LOG_STR(get_logger(), pubsub_itc_fw::FwLogLevel::Info, "FixOrderGatewayThread: the venue is accepting orders again");
        return;
    }
    if (view.reason == pubsub_itc_fw_app::OrderAcceptanceReason::RecoveryTooLong) {
        PUBSUB_LOG_STR(get_logger(), pubsub_itc_fw::FwLogLevel::Warning,
                       "FixOrderGatewayThread: the venue is halted -- no matching engine could be trading within the time it recovers by itself. New "
                       "orders and cancels are refused, saying so, until a matching engine trades again; after that new orders are refused until a "
                       "person lifts the halt");
        return;
    }
    if (view.reason == pubsub_itc_fw_app::OrderAcceptanceReason::Halted) {
        PUBSUB_LOG_STR(get_logger(), pubsub_itc_fw::FwLogLevel::Warning,
                       "FixOrderGatewayThread: trading is halted -- new orders are refused, saying so, and cancels are passed on, because the matching "
                       "engine carries them out while trading is halted. A person lifts the halt");
        return;
    }
    // Warning rather than Error: nothing is lost and nothing has failed. The venue has stopped
    // taking on work it cannot do, which is the correct response to the condition, and the
    // orders already held are in the WAL and go to the engine that next leads.
    PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Warning,
               "FixOrderGatewayThread: the venue is no longer accepting orders -- no matching engine has led for {}s, and {} order(s) and cancel(s) "
               "are held until one does. New orders and cancels are refused until it is",
               view.no_engine_for_seconds, view.held_order_count);
}

const char* FixOrderGatewayThread::venue_refusal_text() const {
    switch (venue_refusal_reason_) {
        case pubsub_itc_fw_app::OrderAcceptanceReason::RecoveryTooLong:
            return "Venue is halted: no matching engine could be trading within the time the venue recovers by itself";
        case pubsub_itc_fw_app::OrderAcceptanceReason::Halted:
            return "Venue is halted: new orders are refused until the halt is lifted; cancels are carried out";
        default:
            return "Venue is not accepting orders: no matching engine available";
    }
}

std::optional<pubsub_itc_fw_app::CommandRefusedReason> FixOrderGatewayThread::refusal_by_phase() const {
    if (!trading_session_.has_value()) {
        return std::nullopt;
    }
    return fix_common::refusal_by_phase(trading_session_->day_started, trading_session_->phase);
}

void FixOrderGatewayThread::note_trading_session(const fix_common::TradingSessionState& told) {
    if (trading_session_.has_value() && *trading_session_ == told) {
        return;
    }
    trading_session_ = told;
    int32_t members_told = 0;
    for (auto& [connection_id, session] : sessions_) {
        if (session.session_established) {
            send_trading_session_status(session, {});
            ++members_told;
        }
    }
    PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info,
               "FixOrderGatewayThread: the venue is now in {} -- {} logged-on member(s) sent TradingSessionStatus (35=h); orders and cancels are {}",
               fix_common::session_status_text(told), members_told,
               refusal_by_phase().has_value() ? "refused" : "passed on, unless refused for another reason");
    report(pubsub_itc_fw_app::TradingSessionChanged{told.day_started, told.trading_day, told.day_started ? static_cast<int32_t>(told.phase) : 0, told.halted,
                                                    members_told});
    note_phase_for_the_end_of_day(told);
}

void FixOrderGatewayThread::note_phase_for_the_end_of_day(const fix_common::TradingSessionState& told) {
    if (!told.day_started || last_phase_recorded_ == told.phase) {
        return;
    }
    last_state_.record(pubsub_itc_fw_app::to_string(told.phase));
    last_phase_recorded_ = told.phase;
    if (told.phase != pubsub_itc_fw_app::TradingPhase::EndOfDayEnd) {
        return;
    }
    // Members already know the session is closed, from the TradingSessionStatus sent at the close; the Logout tells them
    // why their connection is about to end. The connections close when the gateway stops, once the Logouts are written.
    const std::string text = fmt::format("The trading day {} has ended", told.trading_day);
    int32_t members_logged_out = 0;
    for (auto& [connection_id, session] : sessions_) {
        if (session.session_established) {
            FixMessage logout;
            logout.set(Tag::MsgType, MsgType::Logout);
            logout.set(Tag::Text, text);
            send_fix_to_session(session, logout);
            ++members_logged_out;
        }
    }
    PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info,
               "FixOrderGatewayThread: the end-of-day end of trading day {} -- {} logged-on member(s) sent Logout (35=5) saying the trading day has ended; "
               "stopping for the end of day",
               told.trading_day, members_logged_out);
    stop_for_end_of_day(fmt::format("the end-of-day end of trading day {}, every member logged out", told.trading_day));
}

void FixOrderGatewayThread::send_trading_session_status(FixSession& session, std::string_view request_id) {
    FixMessage status;
    status.set(Tag::MsgType, MsgType::TradingSessionStatus);
    if (!request_id.empty()) {
        status.set(Tag::TradSesReqID, request_id);
    }
    // The venue has one trading session a day; FIX names it Day.
    status.set(Tag::TradingSessionID, std::string_view("1"));
    status.set(Tag::UnsolicitedIndicator, std::string_view(request_id.empty() ? "Y" : "N"));
    if (!trading_session_.has_value()) {
        // Only in answer to a request: nothing is sent unasked until the sequencer has said what the venue is doing.
        status.set(Tag::TradSesStatus, std::string_view("0"));
        status.set(Tag::Text, std::string_view("the gateway has not yet been told what the venue is doing"));
        send_fix_to_session(session, status);
        return;
    }
    if (trading_session_->day_started) {
        status.set(Tag::TradeDate, std::to_string(trading_session_->trading_day));
    }
    status.set(Tag::TradSesStatus, std::string(1, static_cast<char>(fix_common::session_status(*trading_session_))));
    status.set(Tag::Text, fix_common::session_status_text(*trading_session_));
    send_fix_to_session(session, status);
}

void FixOrderGatewayThread::handle_trading_session_status_request(FixSession& session, const ParsedFixMessage& message) {
    const std::string_view request_id = message.get(Tag::TradSesReqID);
    PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info, "FixOrderGatewayThread: connection {} comp_id='{}' TradingSessionStatusRequest TradSesReqID={}",
               session.connection_id.get_value(), session.client_comp_id, request_id);
    // An empty TradSesReqID would make the answer look unsolicited; the codec refuses one before it reaches here, as the
    // field is required.
    send_trading_session_status(session, request_id.empty() ? std::string_view("-") : request_id);
}

pubsub_itc_fw_app::OrdRejReason FixOrderGatewayThread::venue_refusal_ord_rej_reason() const {
    const bool halted = venue_refusal_reason_ == pubsub_itc_fw_app::OrderAcceptanceReason::RecoveryTooLong ||
                        venue_refusal_reason_ == pubsub_itc_fw_app::OrderAcceptanceReason::Halted;
    return halted ? pubsub_itc_fw_app::OrdRejReason::ExchangeClosed : pubsub_itc_fw_app::OrdRejReason::Other;
}

void FixOrderGatewayThread::handle_session_bound_ack(const pubsub_itc_fw::EventMessage& message) {
    auto& arena_buffer = decode_arena_buffer();
    pubsub_itc_fw::BumpAllocator arena(arena_buffer.data(), arena_buffer.size());
    arena.reset();
    size_t bytes_consumed = 0;
    size_t arena_bytes_needed = 0;

    pubsub_itc_fw_app::SessionBoundAckView view{};
    if (!pubsub_itc_fw_app::decode(view, message.payload(), static_cast<size_t>(message.payload_size()), bytes_consumed, arena, arena_bytes_needed)) {
        PUBSUB_LOG_STR(get_logger(), pubsub_itc_fw::FwLogLevel::Warning, "FixOrderGatewayThread: failed to decode SessionBoundAck -- dropping");
        return;
    }
    FixSession* session = find_session_by_comp_id(view.comp_id);
    if (session == nullptr) {
        return; // the session went away between binding and the reply
    }
    // The member's instruction for its resting orders when its connection ends, as the venue holds it from an earlier
    // logon. A part this gateway was told at this logon stands; a part it was not told is taken from the venue, so that
    // the member's own instruction applies rather than this gateway's default (docs/bug_list.md, BUG-0091).
    if (!session->cancel_on_disconnect_enabled.has_value() && view.has_cancel_on_disconnect_enabled) {
        session->cancel_on_disconnect_enabled = view.cancel_on_disconnect_enabled;
    }
    if (!session->cancel_on_disconnect_grace_period_seconds.has_value() && view.has_cancel_on_disconnect_grace_period_seconds) {
        session->cancel_on_disconnect_grace_period_seconds = view.cancel_on_disconnect_grace_period_seconds;
    }
    if (!view.known) {
        // First time the venue has seen this session, so the defaults already apply -- but
        // the reply is still owed, and the session is not open until it goes out.
        establish_session_after_logon_sequence(*session, SessionNumbering::ConfirmedBySequencer);
        return;
    }
    if (session->reset_seq_num_requested) {
        // The member asked to start again at 1, so the numbering the venue remembered is not
        // restored. Continuing it against the member's explicit wish would put the two sides
        // permanently at odds: the venue would send numbers the member rejects as too high,
        // and the member would ask for a resend of messages it has just disclaimed. There is
        // nothing to restore -- but the session still has to be opened, and the reply still
        // has to go out.
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info,
                   "FixOrderGatewayThread: comp_id='{}' asked for a sequence reset -- discarding the venue's remembered outbound={}", session->client_comp_id,
                   view.outbound_seq_num);
        establish_session_after_logon_sequence(*session, SessionNumbering::ConfirmedBySequencer);
        return;
    }

    // Continue the member's numbering rather than restarting it. Without this a reconnect
    // looks to the member like the venue resetting to 1, which is a break it cannot
    // reconcile and which no amount of replay would fix.
    session->outbound_seq_num = view.outbound_seq_num;

    // And where the member's own numbering had reached. Never adjusted upward on the way out of
    // the sequencer, unlike the number above it, because expecting too high a number from a member
    // is how an innocent one gets disconnected. See docs/fix/inbound_sequence_checking.md.
    //
    // The higher of the two, not simply what was handed back, and the reason is an ordering that
    // is easy to miss: the member's Logon has ALREADY been seen by the time this reply arrives --
    // it is what caused the bind -- so the counter has advanced past it, while the sequencer's
    // figure predates it. Assigning would wind the counter back over a message the venue has
    // consumed, and the member's next message would then look like a gap of one.
    session->expected_inbound_seq_num = std::max(session->expected_inbound_seq_num, view.inbound_seq_num);

    // And which of the session's numbers held a report. This gateway may never have sent them
    // -- after a failover it certainly did not -- and this is the only surviving record of what
    // that numbering carried, so it is what a resend served here has to work from. Everything
    // it does not cover gets gap-filled rather than guessed at.
    session->report_seq_nums.clear();
    for (size_t index = 0; index < view.report_seq_nums.size; ++index) {
        session->report_seq_nums.push_back(fix_common::SeqNumRange{view.report_seq_nums.data[index].from_seq_num, view.report_seq_nums.data[index].to_seq_num});
    }
    session->report_seq_nums_shipped_to = view.outbound_seq_num - 1;

    PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info,
               "FixOrderGatewayThread: comp_id='{}' resuming the venue's sequence state -- outbound={} inbound={} (venue remembered inbound={}), {} report "
               "range(s) covering {} number(s)",
               session->client_comp_id, view.outbound_seq_num, session->expected_inbound_seq_num, view.inbound_seq_num, session->report_seq_nums.size(),
               fix_common::seq_num_ranges::count_in(session->report_seq_nums, 1, view.outbound_seq_num));
    report(pubsub_itc_fw_app::SessionResumed{session->client_comp_id, view.outbound_seq_num, session->expected_inbound_seq_num,
                                             static_cast<int64_t>(fix_common::seq_num_ranges::count_in(session->report_seq_nums, 1, view.outbound_seq_num))});
    establish_session_after_logon_sequence(*session, SessionNumbering::ConfirmedBySequencer);
}

void FixOrderGatewayThread::establish_session_after_logon_sequence(FixSession& session, SessionNumbering numbering) {
    // The order here is the specification's and matters. A Logon numbered above what the venue
    // expects is not grounds for refusing it: the logon completes, the reply goes out, and only
    // then is the gap asked about -- because a member that has lost messages is exactly the one
    // that needs the session in order to recover them.
    const LogonSequence outcome = judge_logon_sequence(session);
    if (outcome == LogonSequence::EndSession) {
        end_session_on_sequence_error(session, session.logon_seq_num);
        return;
    }

    complete_session_establishment(session, numbering);

    if (outcome == LogonSequence::ProceedThenAskForGap) {
        request_missing_messages(session, session.logon_seq_num);
    }
}

void FixOrderGatewayThread::handle_session_replay_record(const pubsub_itc_fw::EventMessage& message) {
    auto& arena_buffer = decode_arena_buffer();
    pubsub_itc_fw::BumpAllocator arena(arena_buffer.data(), arena_buffer.size());
    arena.reset();
    size_t bytes_consumed = 0;
    size_t arena_bytes_needed = 0;

    pubsub_itc_fw_app::SessionReplayRecordView view{};
    if (!pubsub_itc_fw_app::decode(view, message.payload(), static_cast<size_t>(message.payload_size()), bytes_consumed, arena, arena_bytes_needed)) {
        PUBSUB_LOG_STR(get_logger(), pubsub_itc_fw::FwLogLevel::Warning, "FixOrderGatewayThread: failed to decode SessionReplayRecord -- dropping");
        return;
    }

    FixSession* session = find_session_by_replay_request(view.request_id);
    if (session == nullptr) {
        // The session ended while its own replay was in flight, or the request was replaced by one
        // sent to a new leader. Nothing to deliver to.
        return;
    }
    if (!takes_replay_answer_from(*session, message.connection_id())) {
        return;
    }

    pubsub_itc_fw_app::ExecutionReportView report{};
    size_t report_consumed = 0;
    size_t report_needed = 0;
    if (!pubsub_itc_fw_app::decode(report, view.payload.data, view.payload.size, report_consumed, arena, report_needed)) {
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Warning, "FixOrderGatewayThread: replayed record seq={} did not decode as an ExecutionReport",
                   view.seq_no);
        return;
    }

    // Step over the numbers the venue cannot replay, gap-filling them where they stand, so this
    // report lands on a number that held one. Done before the bound is tested because the run
    // may reach the end of the range, in which case there is nothing left for this record and
    // the completion closes what remains.
    gap_fill_unreplayable_run(*session);

    // Nothing past the range the member asked for. The sequencer returns whole records and
    // can hand back more than the gap needs -- and where the member named an EndSeqNo, the
    // reports beyond it were not asked for at all. Sending them would consume the sequence
    // numbers the gap-fill below is about to account for, and the member would see its
    // numbering advance twice over the same range.
    if (session->outbound_seq_num > session->replay_end_seq_num) {
        return;
    }

    // PossDupFlag only within the gap the member actually asked about. A replay routinely
    // runs past it: the reports the venue could not deliver while the session was away are in
    // the same slice, and they have never been sent. Marking those as possible duplicates
    // would invite the member to discard news it is seeing for the first time.
    const bool inside_requested_gap = session->outbound_seq_num < session->replay_resume_seq_num;
    send_execution_report_to_session(*session, report, inside_requested_gap, view.wall_time_ns);
    ++execution_reports_replayed_;
}

void FixOrderGatewayThread::handle_session_replay_complete(const pubsub_itc_fw::EventMessage& message) {
    auto& arena_buffer = decode_arena_buffer();
    pubsub_itc_fw::BumpAllocator arena(arena_buffer.data(), arena_buffer.size());
    arena.reset();
    size_t bytes_consumed = 0;
    size_t arena_bytes_needed = 0;

    pubsub_itc_fw_app::SessionReplayCompleteView view{};
    if (!pubsub_itc_fw_app::decode(view, message.payload(), static_cast<size_t>(message.payload_size()), bytes_consumed, arena, arena_bytes_needed)) {
        PUBSUB_LOG_STR(get_logger(), pubsub_itc_fw::FwLogLevel::Warning, "FixOrderGatewayThread: failed to decode SessionReplayComplete -- dropping");
        return;
    }

    FixSession* session_ptr = find_session_by_replay_request(view.request_id);
    if (session_ptr == nullptr) {
        // Once for each answer, so that a resend that never finishes can be traced to an answer that arrived and matched
        // no resend in progress.
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info,
                   "FixOrderGatewayThread: SessionReplayComplete request_id={} records={} on sequencer connection {} matches no resend in progress -- ignored",
                   view.request_id, view.record_count, message.connection_id().get_value());
        return;
    }
    FixSession& session = *session_ptr;

    // A sequencer that does not lead sends no records, only this. The resend goes on waiting for
    // the leader's answer, and if no instance leads, for the next leader to announce itself.
    if (view.declined) {
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info,
                   "FixOrderGatewayThread: connection {} resend request_id={} declined on sequencer connection {}, which does not lead -- waiting for the "
                   "leader's answer",
                   session.connection_id.get_value(), view.request_id, message.connection_id().get_value());
        return;
    }
    if (!takes_replay_answer_from(session, message.connection_id())) {
        return;
    }
    finish_replay(session, view.record_count, view.truncated, view.last_seq_no);
}

void FixOrderGatewayThread::finish_replay(FixSession& session, int32_t record_count, bool truncated, int64_t last_seq_no) {
    auto& arena_buffer = decode_arena_buffer();

    // Close the gap. The replayed reports have consumed sequence numbers from the start of
    // the gap; whatever is still missing between here and where the session had reached was
    // administrative traffic -- heartbeats, and the session-level messages the venue is not
    // required to resend. FIX says to gap-fill exactly that remainder, and only it.
    //
    // Where the member named an EndSeqNo short of the end of the stream, this remainder also
    // covers what it did not ask for. See the note in handle_resend_request: the outbound
    // number has to return to where the session had reached, and with no store of what was
    // sent there is no other way to put it back.
    if (session.outbound_seq_num < session.replay_resume_seq_num) {
        const int gap_from = session.outbound_seq_num;
        FixMessage reset;
        reset.set(Tag::MsgType, MsgType::SequenceReset);
        reset.set(Tag::GapFillFlag, std::string("Y"));
        reset.set(Tag::NewSeqNo, std::to_string(session.replay_resume_seq_num));
        send_fix_to_session(session, reset);
        progress_metrics_.count_gap_fill_sent();
        session.outbound_seq_num = session.replay_resume_seq_num;
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info,
                   "FixOrderGatewayThread: connection {} resend complete -- {} report(s) resent, gap-filled {}..{} (administrative traffic)",
                   session.connection_id.get_value(), record_count, gap_from, session.replay_resume_seq_num);
        report(
            pubsub_itc_fw_app::ResendCompleted{session.connection_id.get_value(), static_cast<int64_t>(record_count), gap_from, session.replay_resume_seq_num});
    } else {
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info, "FixOrderGatewayThread: connection {} resend complete -- {} report(s) resent, no gap left",
                   session.connection_id.get_value(), record_count);
        report(pubsub_itc_fw_app::ResendCompleted{session.connection_id.get_value(), static_cast<int64_t>(record_count), 0, 0});
    }

    if (truncated) {
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Warning,
                   "FixOrderGatewayThread: comp_id='{}' resend was truncated at the sequencer's record cap (last_seq_no={}) -- "
                   "the member has been sent what fitted and gap-filled the rest",
                   session.client_comp_id, last_seq_no);
    }

    session.replay_in_progress = false;
    session.replay_request_id = 0;
    session.replay_answer_from = pubsub_itc_fw::ConnectionID{};

    // Live reports that arrived mid-resend, now delivered in order behind it.
    std::vector<FixSession::DeferredReport> deferred;
    deferred.swap(session.deferred_execution_reports);
    for (const FixSession::DeferredReport& held : deferred) {
        pubsub_itc_fw::BumpAllocator deferred_arena(arena_buffer.data(), arena_buffer.size());
        deferred_arena.reset();
        size_t deferred_consumed = 0;
        size_t deferred_needed = 0;
        if (held.is_refusal) {
            pubsub_itc_fw_app::CommandRefusedView refused{};
            if (pubsub_itc_fw_app::decode(refused, held.payload.data(), held.payload.size(), deferred_consumed, deferred_arena, deferred_needed)) {
                tell_member_of_refusal(session, refused, deferred_arena);
            }
            continue;
        }
        pubsub_itc_fw_app::ExecutionReportView report{};
        if (!pubsub_itc_fw_app::decode(report, held.payload.data(), held.payload.size(), deferred_consumed, deferred_arena, deferred_needed)) {
            continue;
        }
        // The possible-repeat mark travels with a held report, as it does with one sent at once.
        if (send_execution_report_to_session(session, report, /*poss_dup=*/false, 0, held.possible_repeat)) {
            session.last_report_delivered = std::max(session.last_report_delivered, held.log_seq_no);
        }
    }
    if (!deferred.empty()) {
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info, "FixOrderGatewayThread: connection {} delivered {} report(s) held during the resend",
                   session.connection_id.get_value(), deferred.size());
    }
}

void FixOrderGatewayThread::handle_new_order_single(FixSession& session, const ParsedFixMessage& message, const fix_codec::FixMessageReader& reader) {
    PUBSUB_LOG_STR(get_logger(), pubsub_itc_fw::FwLogLevel::Debug, "entered handle_new_order_single");

    const std::string_view cl_ord_id = message.get(Tag::ClOrdID);
    const std::string_view symbol = message.get(Tag::Symbol);
    const std::string_view side_str = message.get(Tag::Side);
    const std::string_view ord_type_str = message.get(Tag::OrdType);
    const std::string_view order_qty = message.get(Tag::OrderQty);
    const std::string_view price_str = message.get(Tag::Price);

    ++orders_received_;
    progress_metrics_.count_order_received();
    PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Debug, "GW-NOS-RECV connection={} ClOrdID={} Symbol={} Side={}", session.connection_id.get_value(),
               cl_ord_id, symbol, side_str);

    // Validate required fields.
    const std::string missing =
        missing_field_names({{"ClOrdID", cl_ord_id}, {"Symbol", symbol}, {"Side", side_str}, {"OrdType", ord_type_str}, {"OrderQty", order_qty}});
    if (!missing.empty()) {
        // Answered, not dropped. A member whose order vanishes without a reply cannot tell
        // refusal from loss, and will reasonably assume the order is live -- which is the
        // more dangerous of the two readings. The over-length path a little further down
        // already rejects rather than dropping; this now matches it.
        //
        // A reject needs a ClOrdID to echo, so a message without one cannot be answered at
        // all. That is logged at Warning because it is unanswerable rather than merely wrong.
        if (cl_ord_id.empty()) {
            PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Warning,
                       "FixOrderGatewayThread: connection {} NewOrderSingle has no ClOrdID (missing: {}) -- cannot reject, dropping",
                       session.connection_id.get_value(), missing);
            return;
        }
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info,
                   "FixOrderGatewayThread: connection {} NewOrderSingle ClOrdID={} missing required field(s): {} -- rejecting",
                   session.connection_id.get_value(), cl_ord_id, missing);
        send_reject_execution_report(session, message, "missing required field(s): " + missing);
        return;
    }

    // Validate field lengths against runtime-configured limits.
    // An over-length ClOrdID is rejected with an ExecutionReport (Rejected); it is checked
    // against the single shared bound (fix_order_limits::max_cl_ord_id_length) that also sizes
    // the open-order pool entry and the matching-engine book key. Over-length symbol/qty below
    // keep their FIX BusinessReject. Limits are documented in the gateway connectivity spec.
    if (cl_ord_id.size() > fix_order_limits::max_cl_ord_id_length) {
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info, "FixOrderGatewayThread: connection {} NOS ClOrdID length {} exceeds limit {} -- rejecting",
                   session.connection_id.get_value(), cl_ord_id.size(), fix_order_limits::max_cl_ord_id_length);
        send_reject_execution_report(session, message, "ClOrdID exceeds maximum length of " + std::to_string(fix_order_limits::max_cl_ord_id_length));
        return;
    }
    if (symbol.size() > static_cast<size_t>(config_.max_symbol_length)) {
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info,
                   "FixOrderGatewayThread: connection {} NOS Symbol length {} exceeds limit {} -- sending BusinessReject", session.connection_id.get_value(),
                   symbol.size(), config_.max_symbol_length);
        send_business_reject(session, message, "Symbol exceeds maximum length of " + std::to_string(config_.max_symbol_length));
        return;
    }
    if (order_qty.size() > static_cast<size_t>(config_.max_order_qty_length)) {
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info,
                   "FixOrderGatewayThread: connection {} NOS OrderQty length {} exceeds limit {} -- sending BusinessReject", session.connection_id.get_value(),
                   order_qty.size(), config_.max_order_qty_length);
        send_business_reject(session, message, "OrderQty exceeds maximum length of " + std::to_string(config_.max_order_qty_length));
        return;
    }

    // If no sequencer is connected, reject the order locally with an ExecutionReport
    // rather than silently dropping it. The client gets a definitive response per
    // order and the FIX session stays up so subsequent orders can be tried once
    // connectivity is restored. During failover the secondary takes over as leader,
    // so orders are forwarded as long as either sequencer connection is alive.
    if (!sequencer_primary_connection_id_.is_valid() && !sequencer_secondary_connection_id_.is_valid()) {
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Warning,
                   "FixOrderGatewayThread: connection {} NewOrderSingle ClOrdID={} rejected "
                   "locally -- no sequencer connected",
                   session.connection_id.get_value(), cl_ord_id);
        send_reject_execution_report(session, message, "Sequencer unavailable");
        return;
    }

    // The venue has told this gateway it cannot process what it is given. Refuse rather than
    // acknowledge: a member holding an order it believes is live, cannot cancel, and may have
    // hedged against is worse off than one whose order was turned away. The order never enters
    // the venue, so nothing has to be recovered for it.
    //
    // An ExecutionReport with OrdStatus=Rejected, not a BusinessReject: this is an outcome for
    // the order, not a fault in the member's message. Its risk systems see the order as dead
    // rather than pending, and it is a response every member already handles.
    //
    // Logged at Debug. The condition is reported once, at Warning, when it changes -- see
    // handle_order_acceptance -- and the running count rides on GW-PROGRESS every five seconds.
    // A line per refused order would reproduce the 1,087,912-line flood this bug is about.
    // Refused by the phase before anything else about the venue: the sequencer would refuse it by the same rule (R-0171).
    if (const std::optional<pubsub_itc_fw_app::CommandRefusedReason> refusal = refusal_by_phase(); refusal.has_value()) {
        ++orders_refused_;
        progress_metrics_.count_order_refused();
        const fix_common::SequencerRefusalAnswer answer = fix_common::answer_to_sequencer_refusal(*refusal);
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Debug, "FixOrderGatewayThread: connection {} NewOrderSingle ClOrdID={} refused by the phase: {}",
                   session.connection_id.get_value(), cl_ord_id, answer.text);
        send_reject_execution_report(session, message, std::string(answer.text), answer.order_reason);
        return;
    }

    if (!venue_accepting_orders_) {
        ++orders_refused_;
        progress_metrics_.count_order_refused();
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Debug,
                   "FixOrderGatewayThread: connection {} NewOrderSingle ClOrdID={} refused -- the venue is not accepting orders ({} refused so far)",
                   session.connection_id.get_value(), cl_ord_id, orders_refused_);
        send_reject_execution_report(session, message, venue_refusal_text(), venue_refusal_ord_rej_reason());
        return;
    }

    // Checked last, immediately before the order is passed on, so that only an order the venue
    // would otherwise accept counts towards the session's limit.
    if (!admit_throttled_command(session, fix_common::ThrottledCommand::Place)) {
        send_reject_execution_report(session, message, session.throttles.refusal_text(fix_common::ThrottledCommand::Place));
        return;
    }

    // Build the DSL struct. All string fields use string_view pointing into
    // the FIX message -- safe because the struct is only live for this call.
    pubsub_itc_fw_app::NewOrderSingle nos{};
    nos.cl_ord_id = cl_ord_id;
    nos.symbol = symbol;
    nos.side = static_cast<pubsub_itc_fw_app::Side>(side_str[0]);
    nos.ord_type = static_cast<pubsub_itc_fw_app::OrdType>(ord_type_str[0]);
    nos.transact_time = parse_fix_utc_timestamp(message.get(Tag::SendingTime));
    nos.order_qty = order_qty;

    if (!price_str.empty()) {
        nos.has_price = true;
        nos.price = price_str;
    }

    const std::string_view tif_str = message.get(Tag::TimeInForce);
    if (!tif_str.empty()) {
        nos.has_time_in_force = true;
        nos.time_in_force = static_cast<pubsub_itc_fw_app::TimeInForce>(tif_str[0]);
    }

    // Exchange instrument identification (tag 48 + tag 22): futures/derivatives venues key on a
    // numeric exchange instrument id rather than Symbol alone. Carry both through so the ME can
    // echo them on the ExecutionReport and downstream topic subscribers (e.g. topic_probe) see them.
    const std::string_view security_id = message.get(Tag::SecurityID);
    if (!security_id.empty()) {
        nos.has_security_id = true;
        nos.security_id = security_id;
    }
    const std::string_view security_id_source = message.get(Tag::SecurityIDSource);
    if (!security_id_source.empty()) {
        nos.has_security_id_source = true;
        nos.security_id_source = security_id_source;
    }

    // Remaining optional order attributes, carried through so the ExecutionReport echoes them back.
    const std::string_view stop_px = message.get(Tag::StopPx);
    if (!stop_px.empty()) {
        nos.has_stop_px = true;
        nos.stop_px = stop_px;
    }
    const std::string_view account = message.get(Tag::Account);
    if (!account.empty()) {
        nos.has_account = true;
        nos.account = account;
    }
    const std::string_view ex_destination = message.get(Tag::ExDestination);
    if (!ex_destination.empty()) {
        nos.has_ex_destination = true;
        nos.ex_destination = ex_destination;
    }
    const std::string_view exec_inst_str = message.get(Tag::ExecInst);
    if (!exec_inst_str.empty()) {
        nos.has_exec_inst = true;
        nos.exec_inst = exec_inst_str; // ExecInst is MULTIPLECHARVALUE -- carried verbatim as a string
    }
    const std::string_view min_qty = message.get(Tag::MinQty);
    if (!min_qty.empty()) {
        nos.has_min_qty = true;
        nos.min_qty = min_qty;
    }
    const std::string_view max_floor = message.get(Tag::MaxFloor);
    if (!max_floor.empty()) {
        nos.has_max_floor = true;
        nos.max_floor = max_floor;
    }
    const std::string_view expire_time = message.get(Tag::ExpireTime);
    if (!expire_time.empty()) {
        nos.has_expire_time = true;
        nos.expire_time = parse_fix_utc_timestamp(expire_time);
    }
    const std::string_view text = message.get(Tag::Text);
    if (!text.empty()) {
        nos.has_text = true;
        nos.text = text;
    }

    // Repeating groups (NoUnderlyings, NoPartyIDs, nested NoPartySubIDs) cannot be
    // represented by the flat ParsedFixMessage, so they are extracted straight from the
    // framed FIX bytes into the NOS's ListViews. The element arrays live in the reusable
    // group_arena_buffer_ (string_views point into the reader's buffer); both stay valid
    // through forward_order_in_envelope, which encodes synchronously. The arena is sized
    // to need, not a fixed cap: extract, and if the arena was too small (bytes_used
    // exceeds it) grow to the requirement and retry, so a large group set is never
    // silently dropped. bytes_used reports the true need even when an allocation was
    // refused, so doubling converges.
    for (;;) {
        pubsub_itc_fw::BumpAllocator group_arena(group_arena_buffer_.data(), group_arena_buffer_.size());
        nos.no_underlyings = {};
        nos.no_party_i_ds = {};
        extract_new_order_single_groups(reader, group_arena, nos);
        if (group_arena.bytes_used() <= group_arena_buffer_.size() || group_arena_buffer_.size() >= max_group_arena_size) {
            break;
        }
        group_arena_buffer_.resize(std::max(group_arena.bytes_used(), group_arena_buffer_.size() * 2));
    }

    // The originating session's connection id (so the sequencer can route the ER
    // back to this exact FIX session -- unique per TCP connection, avoiding the
    // ClOrdID collision problem) and its SenderCompID (for audit) travel on the
    // WalRecord envelope, not inside the DD-derived PDU. Forward the pure NOS
    // wrapped in that envelope to both sequencer instances.
    const fix_common::GatewayRefusal refusal =
        forward_order_in_envelope(static_cast<int16_t>(pubsub_itc_fw_app::PduId::PduIdTag::NewOrderSingle), nos, session.connection_id.get_value(),
                                  session.client_comp_id, current_read_ingress_ns_, inbound_seq_num_of(message));
    if (refusal == fix_common::GatewayRefusal::StoreFull) {
        // So many commands wait for an answer that the venue is not answering them. Refused with a
        // reply, never dropped.
        ++orders_refused_;
        progress_metrics_.count_order_refused();
        send_reject_execution_report(session, message, "the venue is busy: too many commands are waiting to be answered");
        return;
    }
    if (refusal == fix_common::GatewayRefusal::IdentifierHeldUnanswered) {
        // Info: the member's mistake, which the gateway handles correctly.
        ++orders_refused_;
        progress_metrics_.count_order_refused();
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info,
                   "FixOrderGatewayThread: connection {} comp_id='{}' NewOrderSingle ClOrdID={} refused: a command with this ClOrdID is already waiting "
                   "for its answer",
                   session.connection_id.get_value(), session.client_comp_id, nos.cl_ord_id);
        send_reject_execution_report(session, message, std::string(fix_common::identifier_already_used_text), pubsub_itc_fw_app::OrdRejReason::DuplicateOrder);
        return;
    }

    // Do NOT record the order here. We record it when the ME sends back a
    // non-terminal ExecutionReport (OrdStatus=New), which confirms the order
    // is actually on the book. Tracking from NOS time would include every
    // in-flight order and flood the sequencer with OCRs on disconnect.

    PUBSUB_LOG_STR(get_logger(), pubsub_itc_fw::FwLogLevel::Debug, "exit handle_new_order_single");
}

void FixOrderGatewayThread::handle_order_cancel_request(FixSession& session, const ParsedFixMessage& message) {
    const std::string_view cl_ord_id = message.get(Tag::ClOrdID);
    const std::string_view orig_cl_ord_id = message.get(Tag::OrigClOrdID);
    const std::string_view symbol = message.get(Tag::Symbol);
    const std::string_view side_str = message.get(Tag::Side);
    const std::string_view order_qty = message.get(Tag::OrderQty);

    // At Debug, because it is written for every cancel, as the gateway's line for each new order is.
    PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Debug,
               "FixOrderGatewayThread: connection {} OrderCancelRequest ClOrdID={} "
               "OrigClOrdID={} Symbol={}",
               session.connection_id.get_value(), cl_ord_id, orig_cl_ord_id, symbol);

    // OrderQty is deliberately absent from this list. FIX 5.0 SP2 marks OrderQtyData
    // optional on an OrderCancelRequest, the binary gateway accepts a cancel without it,
    // and a cancel applies to the whole of an order, so the quantity cannot change what
    // the venue does with the request. Requiring it here refused cancels from any client
    // that follows the specification. See R-0142 in the book's applications chapter.
    const std::string missing = missing_field_names({{"ClOrdID", cl_ord_id}, {"OrigClOrdID", orig_cl_ord_id}, {"Symbol", symbol}, {"Side", side_str}});
    if (!missing.empty()) {
        // RefTagID holds one tag, so it names the first missing; the text names them all.
        int first_missing_tag = Tag::Side;
        if (cl_ord_id.empty()) {
            first_missing_tag = Tag::ClOrdID;
        } else if (orig_cl_ord_id.empty()) {
            first_missing_tag = Tag::OrigClOrdID;
        } else if (symbol.empty()) {
            first_missing_tag = Tag::Symbol;
        }
        // Same reasoning as the NewOrderSingle path above. This one matters more: a member
        // who believes a cancel was accepted, and whose order is in fact still live, is
        // exposed to a market they think they have left.
        //
        // OrigClOrdID is a venue requirement rather than a FIX one: FIX lets a member name
        // the order by the OrderID the venue assigned instead, and the venue does not offer
        // that, because the matching engine's book is keyed on the member's own identifier.
        // See R-0142 and R-0143 in the book's applications chapter.
        //
        // A request with no ClOrdID is refused too: the Reject names the refused message by its MsgSeqNum, not by
        // ClOrdID.
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info,
                   "FixOrderGatewayThread: connection {} OrderCancelRequest ClOrdID={} missing required field(s): {} -- rejecting",
                   session.connection_id.get_value(), cl_ord_id, missing);
        refuse_cancel(session, message, fix_common::RefusalReason::RequiredFieldMissing, "missing required field(s): " + missing, first_missing_tag);
        return;
    }

    // Both ClOrdID and OrigClOrdID come from outside; refuse an over-length one (the same
    // shared bound the matching-engine book key uses -- see fix_order_limits).
    if (cl_ord_id.size() > fix_order_limits::max_cl_ord_id_length || orig_cl_ord_id.size() > fix_order_limits::max_cl_ord_id_length) {
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Warning,
                   "FixOrderGatewayThread: connection {} OrderCancelRequest ClOrdID/OrigClOrdID exceeds limit {} -- rejecting",
                   session.connection_id.get_value(), fix_order_limits::max_cl_ord_id_length);
        const bool cl_ord_id_too_long = cl_ord_id.size() > fix_order_limits::max_cl_ord_id_length;
        refuse_cancel(session, message, fix_common::RefusalReason::ValueIncorrect,
                      std::string(cl_ord_id_too_long ? "ClOrdID" : "OrigClOrdID") + " exceeds maximum length of " +
                          std::to_string(fix_order_limits::max_cl_ord_id_length),
                      cl_ord_id_too_long ? Tag::ClOrdID : Tag::OrigClOrdID);
        return;
    }

    // If no sequencer is connected, reject the cancel locally. See
    // handle_new_order_single for the rationale.
    if (!sequencer_primary_connection_id_.is_valid() && !sequencer_secondary_connection_id_.is_valid()) {
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Warning,
                   "FixOrderGatewayThread: connection {} OrderCancelRequest ClOrdID={} "
                   "OrigClOrdID={} rejected locally -- no sequencer connected",
                   session.connection_id.get_value(), cl_ord_id, orig_cl_ord_id);
        refuse_cancel(session, message, fix_common::RefusalReason::VenueUnavailable, "Sequencer unavailable");
        return;
    }

    // Cancels are refused too, and that deserves saying out loud because it reads as the wrong
    // way round -- surely a member should always be allowed to reduce its exposure. A cancel
    // needs the matching engine exactly as an order does. Accepting one the venue cannot act on
    // would repeat this bug in a worse place: a member believing it had cancelled would be more
    // dangerously wrong than one believing it had traded, because it would stop watching.
    //
    // The original order is untouched by this, and the text says so. Whether it is resting in the
    // book or still deferred, the refusal changes nothing about it.
    //
    // The exception is a halt while an engine leads (OrderAcceptanceReason::Halted): the engine carries out cancels
    // while trading is halted, so a cancel is passed on and only new orders are refused.
    // Refused by the phase, as a new order is: after the close the close has cancelled every order, and before pre-open
    // no member has one (R-0171).
    if (const std::optional<pubsub_itc_fw_app::CommandRefusedReason> refusal = refusal_by_phase(); refusal.has_value()) {
        ++cancels_refused_;
        const fix_common::SequencerRefusalAnswer answer = fix_common::answer_to_sequencer_refusal(*refusal);
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Debug,
                   "FixOrderGatewayThread: connection {} OrderCancelRequest ClOrdID={} OrigClOrdID={} refused by the phase: {}",
                   session.connection_id.get_value(), cl_ord_id, orig_cl_ord_id, answer.text);
        refuse_cancel(session, message, answer.cancel_reason, answer.text);
        return;
    }

    if (!venue_accepting_orders_ && venue_refusal_reason_ != pubsub_itc_fw_app::OrderAcceptanceReason::Halted) {
        ++cancels_refused_;
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Debug,
                   "FixOrderGatewayThread: connection {} OrderCancelRequest ClOrdID={} OrigClOrdID={} refused -- the venue is not accepting orders "
                   "({} cancels refused so far)",
                   session.connection_id.get_value(), cl_ord_id, orig_cl_ord_id, cancels_refused_);
        refuse_cancel(session, message, fix_common::RefusalReason::VenueUnavailable,
                      venue_refusal_reason_ == pubsub_itc_fw_app::OrderAcceptanceReason::RecoveryTooLong
                          ? "Venue is halted while it recovers and cannot process cancels now. The order is unchanged"
                          : "Venue cannot process cancels: no matching engine available. The order is unchanged");
        return;
    }

    if (!admit_throttled_command(session, fix_common::ThrottledCommand::Cancel)) {
        refuse_cancel(session, message, fix_common::RefusalReason::ThrottleLimitExceeded, session.throttles.refusal_text(fix_common::ThrottledCommand::Cancel));
        return;
    }

    pubsub_itc_fw_app::OrderCancelRequest ocr{};
    ocr.orig_cl_ord_id = orig_cl_ord_id;
    ocr.cl_ord_id = cl_ord_id;
    ocr.symbol = symbol;
    ocr.side = static_cast<pubsub_itc_fw_app::Side>(side_str[0]);
    ocr.transact_time = parse_fix_utc_timestamp(message.get(Tag::SendingTime));
    // Optional, so forward it only when the member sent one -- the same guard the
    // cancel-on-disconnect path uses when it has no stored quantity to pass on.
    if (!order_qty.empty()) {
        ocr.has_order_qty = true;
        ocr.order_qty = order_qty;
    }

    // Connection id (cancel-ER routing) and SenderCompID (audit) ride on the
    // WalRecord envelope, not inside the PDU (same mechanism as NOS).
    const fix_common::GatewayRefusal refusal =
        forward_order_in_envelope(static_cast<int16_t>(pubsub_itc_fw_app::PduId::PduIdTag::OrderCancelRequest), ocr, session.connection_id.get_value(),
                                  session.client_comp_id, current_read_ingress_ns_, inbound_seq_num_of(message), ocr.orig_cl_ord_id);
    if (refusal == fix_common::GatewayRefusal::StoreFull) {
        ++cancels_refused_;
        refuse_cancel(session, message, fix_common::RefusalReason::VenueUnavailable, "the venue is busy: too many commands are waiting to be answered");
        return;
    }
    if (refusal == fix_common::GatewayRefusal::IdentifierHeldUnanswered) {
        ++cancels_refused_;
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info,
                   "FixOrderGatewayThread: connection {} comp_id='{}' OrderCancelRequest ClOrdID={} OrigClOrdID={} refused: a command with this ClOrdID is "
                   "already waiting for its answer",
                   session.connection_id.get_value(), session.client_comp_id, cl_ord_id, orig_cl_ord_id);
        refuse_cancel(session, message, fix_common::RefusalReason::Other, fix_common::identifier_already_used_text);
    }
}

pubsub_itc_fw::ConnectionID FixOrderGatewayThread::authentication_connection_for_logon() const {
    if (auth_service_primary_.is_usable()) {
        return auth_service_primary_.connection_id();
    }
    if (config_.ha_enabled && auth_service_secondary_.is_usable()) {
        return auth_service_secondary_.connection_id();
    }
    return pubsub_itc_fw::ConnectionID{};
}

void FixOrderGatewayThread::note_heard_from_authentication_service(fix_common::AuthenticationServiceLink& link, const char* which) {
    if (link.on_heard(std::chrono::steady_clock::now())) {
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info,
                   "FixOrderGatewayThread: {} authentication service connection {} is answering -- logons may be sent to it", which,
                   link.connection_id().get_value());
    }
}

void FixOrderGatewayThread::send_authentication_heartbeat(const pubsub_itc_fw::ConnectionID& connection_id) {
    pubsub_itc_fw_app::AuthenticationHeartbeat heartbeat{};
    heartbeat.heartbeat_number = ++authentication_heartbeats_sent_;
    send_pdu(connection_id, pubsub_itc_fw_app::AuthenticationHeartbeat::message_pdu_id, 0, heartbeat);
}

void FixOrderGatewayThread::on_authentication_heartbeat_timer() {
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
                       "FixOrderGatewayThread: nothing received from the {} authentication service on connection {} for {}ms, longer than {}ms -- "
                       "closing the connection and connecting again; logons go to the other instance meanwhile",
                       which, connection_id.get_value(), heard_ago.count(),
                       std::chrono::duration_cast<std::chrono::milliseconds>(link->silence_limit()).count());
            close_and_reconnect(connection_id);
        }
    }
}

void FixOrderGatewayThread::disconnect_session(const FixSession& session, const std::string& reason) {
    PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info, "FixOrderGatewayThread: disconnecting connection {}: {}", session.connection_id.get_value(),
               reason);

    pubsub_itc_fw::ReactorControlCommand command(pubsub_itc_fw::ReactorControlCommand::CommandTag::Disconnect);
    command.connection_id_ = session.connection_id;
    get_reactor().enqueue_control_command(command);
}

void FixOrderGatewayThread::send_fix_to_session(FixSession& session, const FixMessage& message) {
    const std::string wire = serialiser_.serialise(message, session.outbound_seq_num++, session.client_comp_id);
    if (capture_ != nullptr) {
        capture_->capture(FixCapture::Direction::Outbound, reinterpret_cast<const uint8_t*>(wire.data()), wire.size(), config_.wall_clock->now_ns());
    }
    // Diagnostic: log outbound FIX message with SOH replaced by '|' for readability.
    std::string readable = wire;
    for (char& c : readable) {
        if (c == '\x01')
            c = '|';
    }
    // At Debug, because it is written for every session-level message sent, heartbeats included, and
    // heartbeats are logged at Debug. The events these messages carry are logged where the gateway
    // decides on them: the session being established at Info, a ResendRequest the gateway sends at
    // Warning, and the Logons, Logouts and ResendRequests a member sends at Info.
    PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Debug, "FixOrderGatewayThread: connection {} FIX OUT ({} bytes): {}", session.connection_id.get_value(),
               wire.size(), readable);
    send_raw(session.connection_id, wire.data(), static_cast<uint32_t>(wire.size()));
}

void FixOrderGatewayThread::send_reject_execution_report(FixSession& session, const ParsedFixMessage& inbound, const std::string& reason,
                                                         pubsub_itc_fw_app::OrdRejReason ord_rej_reason) {
    // The string_views are valid for the duration of this call; the FixMessage built from them copies each value.
    send_reject_execution_report(session, inbound.get(Tag::ClOrdID), inbound.get(Tag::Symbol), inbound.get(Tag::Side), inbound.get(Tag::OrderQty), reason,
                                 ord_rej_reason);
}

void FixOrderGatewayThread::send_reject_execution_report(FixSession& session, std::string_view cl_ord_id, std::string_view symbol, std::string_view side_str,
                                                         std::string_view order_qty, std::string_view reason, pubsub_itc_fw_app::OrdRejReason ord_rej_reason) {
    // The matching engine never sees this order, so the gateway makes its own
    // identifiers from per-session counters, with a GW- prefix, which no
    // identifier of the matching engine's has, so that the origin is plain in
    // logs and downstream audit trails.
    const std::string order_id = "GW-ORD-" + std::to_string(session.order_id_counter++);
    const std::string exec_id = "GW-EXEC-" + std::to_string(session.exec_id_counter++);

    const FixMessage execution_report = make_reject_execution_report(order_id, exec_id, cl_ord_id, symbol, side_str, order_qty, reason, ord_rej_reason);

    // Debug, because every caller has already logged why, at the level its reason deserves. A
    // line here at Info would log every order refused to a member over its limit, which is the
    // flood the throttle's own logging is designed to avoid.
    PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Debug,
               "FixOrderGatewayThread: connection {} sending reject ExecutionReport "
               "OrderID={} ExecID={} ClOrdID={} reason='{}'",
               session.connection_id.get_value(), order_id, exec_id, cl_ord_id, reason);

    send_fix_to_session(session, execution_report);
}

void FixOrderGatewayThread::refuse_cancel(FixSession& session, const ParsedFixMessage& inbound, fix_common::RefusalReason reason, std::string_view text,
                                          int ref_tag) {
    const std::string_view ref_seq_num = inbound.get(Tag::MsgSeqNum);
    const FixMessage reject =
        make_request_reject(ref_seq_num.empty() ? std::string_view("0") : ref_seq_num, MsgType::OrderCancelRequest, ref_tag, static_cast<int>(reason), text);

    // Debug, for the reason given in send_reject_execution_report.
    PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Debug,
               "FixOrderGatewayThread: connection {} sending Reject (35=3) for OrderCancelRequest MsgSeqNum={} ClOrdID={} SessionRejectReason={} reason='{}'",
               session.connection_id.get_value(), ref_seq_num, inbound.get(Tag::ClOrdID), static_cast<int>(reason), text);

    send_fix_to_session(session, reject);
}

void FixOrderGatewayThread::refuse_cancel(FixSession& session, int64_t member_msg_seq_num, std::string_view cl_ord_id, fix_common::RefusalReason reason,
                                          std::string_view text) {
    if (member_msg_seq_num <= 0) {
        // Every command this gateway sends carries the number, so this is a defect, logged as one. The member is still
        // answered, with RefSeqNum 0, rather than left with no answer at all.
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Error,
                   "FixOrderGatewayThread: connection {} the refusal of OrderCancelRequest ClOrdID={} carries no MsgSeqNum -- the Reject names "
                   "RefSeqNum 0",
                   session.connection_id.get_value(), cl_ord_id);
    }
    const std::string ref_seq_num = std::to_string(std::max<int64_t>(member_msg_seq_num, 0));
    const FixMessage reject = make_request_reject(ref_seq_num, MsgType::OrderCancelRequest, 0, static_cast<int>(reason), text);

    // Debug, for the reason given in send_reject_execution_report.
    PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Debug,
               "FixOrderGatewayThread: connection {} sending Reject (35=3) for OrderCancelRequest MsgSeqNum={} ClOrdID={} SessionRejectReason={} reason='{}'",
               session.connection_id.get_value(), ref_seq_num, cl_ord_id, static_cast<int>(reason), text);

    send_fix_to_session(session, reject);
}

void FixOrderGatewayThread::log_throttling_ended_by_disconnection(const FixSession& session) {
    using fix_common::ThrottledCommand;
    for (const ThrottledCommand command : {ThrottledCommand::Place, ThrottledCommand::Amend, ThrottledCommand::Cancel}) {
        const int64_t refused = session.throttles.refusals_in_current_run(command);
        if (refused > 0) {
            PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info,
                       "FixOrderGatewayThread: connection {} comp_id='{}' stopped being throttled for kind '{}': the session ended after {} refused",
                       session.connection_id.get_value(), session.client_comp_id, fix_common::throttled_command_name(command), refused);
            report(pubsub_itc_fw_app::ThrottleStopped{session.client_comp_id, throttled_kind(command), refused, pubsub_itc_fw_app::ThrottleEnd::SessionEnded});
        }
    }
}

bool FixOrderGatewayThread::admit_throttled_command(FixSession& session, fix_common::ThrottledCommand command) {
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
                       "FixOrderGatewayThread: connection {} comp_id='{}' stopped being throttled for kind '{}': accepted again after {} refused",
                       session.connection_id.get_value(), session.client_comp_id, fix_common::throttled_command_name(command),
                       session.throttles.refusals_in_last_run(command));
            report(pubsub_itc_fw_app::ThrottleStopped{session.client_comp_id, throttled_kind(command), session.throttles.refusals_in_last_run(command),
                                                      pubsub_itc_fw_app::ThrottleEnd::AcceptedAgain});
            return true;
        case fix_common::ThrottleOutcome::FirstRefusal:
            PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info,
                       "FixOrderGatewayThread: connection {} comp_id='{}' started being throttled for kind '{}': the limit of {} per second for this session "
                       "was reached, and further refusals are not logged until one is accepted",
                       session.connection_id.get_value(), session.client_comp_id, fix_common::throttled_command_name(command),
                       session.throttles.max_per_second(command));
            report(pubsub_itc_fw_app::ThrottleStarted{session.client_comp_id, throttled_kind(command), session.throttles.max_per_second(command)});
            throttle_refusal_metrics_.count_refusal(command);
            return false;
        case fix_common::ThrottleOutcome::FurtherRefusal:
            throttle_refusal_metrics_.count_refusal(command);
            return false;
    }
    return false;
}

void FixOrderGatewayThread::send_business_reject(FixSession& session, const ParsedFixMessage& inbound, const std::string& reason) {
    FixMessage bmr{};
    bmr.set(Tag::MsgType, std::string("j"));
    bmr.set(Tag::RefSeqNum, inbound.get(Tag::MsgSeqNum).empty() ? std::string("0") : std::string(inbound.get(Tag::MsgSeqNum)));
    bmr.set(Tag::RefMsgType, std::string(inbound.get(Tag::MsgType)));
    bmr.set(Tag::BusinessRejectReason, std::string("0")); // 0 = Other
    bmr.set(Tag::Text, reason);
    PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info, "FixOrderGatewayThread: connection {} BusinessReject: {}", session.connection_id.get_value(),
               reason);
    send_fix_to_session(session, bmr);
}

void FixOrderGatewayThread::send_fix_reject(FixSession& session, const ParsedFixMessage& inbound, const fix_codec::FixReject& reject) {
    char text[128];
    const std::string_view description = reject.describe(text, sizeof(text));

    FixMessage response{};
    response.set(Tag::MsgType, MsgType::Reject); // 35=3
    response.set(Tag::RefSeqNum, inbound.get(Tag::MsgSeqNum).empty() ? std::string("0") : std::string(inbound.get(Tag::MsgSeqNum)));
    response.set(Tag::RefTagID, reject.ref_tag);
    response.set(Tag::RefMsgType, std::string(reject.ref_msg_type));
    response.set(Tag::SessionRejectReason, static_cast<int>(reject.reason));
    response.set(Tag::Text, std::string(description));
    PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info, "FixOrderGatewayThread: connection {} Reject (35=3): {}", session.connection_id.get_value(),
               description);
    send_fix_to_session(session, response);
}

// PDU forwarding

// forward_pdu_to_sequencers is a template so it can accept any DSL message
// struct. It calls send_pdu on both the primary and secondary sequencer
// connections. send_pdu handles all slab allocation, PduHeader framing, and
// two-pass encode/write internally.
//
// If a sequencer connection is not currently established (e.g. not yet
// reconnected after a failure), the PDU is dropped for that sequencer and a
// Warning is logged. The other sequencer still receives the PDU so the leader
// can continue operating. When connection retry re-establishes the lost
// connection the follower will resync from the leader's state.

void FixOrderGatewayThread::report_order_progress() {
    // Every execution report is either delivered or dropped because its client has gone, and
    // since BUG-0009 step 4 an order may also be refused outright. The three together account
    // for every order. That total is what tells a reader -- or the perf harness -- how far a run
    // has got.
    //
    // A refused order counts here because the member has a definitive answer, which is exactly
    // what refusing buys over deferring. Leaving it out would make `awaiting` grow for the life
    // of the outage and claim orders were pending when they had been turned away.
    const int64_t accounted = execution_reports_sent_ + execution_reports_dropped_ + orders_refused_;
    if (accounted % order_progress_interval != 0) {
        return;
    }
    emit_order_progress(accounted);
}

void FixOrderGatewayThread::report_order_progress_on_timer() {
    // Why this exists: the line above is emitted once per N orders ACCOUNTED, so when accounting
    // stalls the reporting stalls with it. **A line driven by progress cannot report the absence
    // of progress.** In the incident behind BUG-0009 it went silent for 2 minutes 19 seconds and
    // then caught up in three lines inside 0.2 seconds, while 230,572 orders arrived and 14,000
    // were accounted for. An operator watching a terminal saw the last healthy line and nothing
    // after it.
    //
    // Skipped when the count-driven line has just spoken, so a busy venue is not reported twice
    // and a quiet one is still reported at all.
    if (std::chrono::steady_clock::now() - last_order_progress_report_ < order_progress_report_interval) {
        return;
    }
    emit_order_progress(execution_reports_sent_ + execution_reports_dropped_ + orders_refused_);
}

void FixOrderGatewayThread::emit_order_progress(int64_t accounted) {
    last_order_progress_report_ = std::chrono::steady_clock::now();

    // awaiting = orders taken from members and not yet resolved -- no execution report accounted
    // for them, and not refused either. A refused order leaves this pool at the moment it is
    // refused, which is the point: it has a definitive answer and nobody is waiting on it.
    //
    // It is the figure that was missing when it mattered most: `dropped` stayed at zero throughout
    // the incident and was not lying -- nothing was dropped, the orders were queued behind a
    // matching engine that no longer existed. The gap between what arrived and what has
    // been accounted for already carried that, and was thrown away.
    //
    // Only reports that answer a new order are subtracted. `accounted` also holds every report of a cancel, and subtracting
    // those would take the figure below zero.
    const int64_t awaiting = orders_received_ - orders_answered_ - orders_refused_;

    PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info,
               "GW-PROGRESS accounted={} sent={} dropped={} nos_received={} awaiting={} refused={} refused_cancels={}", accounted, execution_reports_sent_,
               execution_reports_dropped_, orders_received_, awaiting, orders_refused_, cancels_refused_);
    report(pubsub_itc_fw_app::ProgressReported{accounted, execution_reports_sent_, execution_reports_dropped_, orders_received_, awaiting, orders_refused_,
                                               cancels_refused_});
}

void FixOrderGatewayThread::note_session_ended(FixSession& session) {
    if (session.client_comp_id.empty()) {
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
                   "FixOrderGatewayThread: connection {} (comp_id='{}') disconnected -- cancel-on-disconnect is disabled, so the venue leaves its orders "
                   "resting",
                   session.connection_id.get_value(), session.client_comp_id);
        report(pubsub_itc_fw_app::SessionDisconnected{session.client_comp_id, session.connection_id.get_value(), false, 0});
        return;
    }

    // A clean Logout means the member has said what it wants, so there is nothing to wait for. An unexpected drop has
    // said nothing, and gets its full window to come back -- which is what stops a gateway failure from flattening every
    // book on the instance. GoodTillCancel and GoodTillDate orders are left resting either way, by the venue.
    if (session.clean_logout || grace_period.count() == 0) {
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info, "FixOrderGatewayThread: connection {} (comp_id='{}') {} -- the venue cancels its orders now",
                   session.connection_id.get_value(), session.client_comp_id, session.clean_logout ? "logged out" : "disconnected");
        report(pubsub_itc_fw_app::SessionDisconnected{session.client_comp_id, session.connection_id.get_value(), true, 0});
        return;
    }

    DeadSession dead;
    dead.client_comp_id = session.client_comp_id;
    dead.cancel_due = std::chrono::steady_clock::now() + grace_period;
    PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info,
               "FixOrderGatewayThread: connection {} (comp_id='{}') disconnected -- the venue cancels its orders in {}s unless the member logs on again "
               "first",
               session.connection_id.get_value(), dead.client_comp_id, grace_period.count());
    report(pubsub_itc_fw_app::SessionDisconnected{dead.client_comp_id, session.connection_id.get_value(), true, static_cast<int64_t>(grace_period.count())});
    // In deadline order: members may have different grace periods, so a later disconnection can be due sooner.
    const auto place = std::upper_bound(grace_sessions_.begin(), grace_sessions_.end(), dead.cancel_due,
                                        [](const std::chrono::steady_clock::time_point& due, const DeadSession& entry) { return due < entry.cancel_due; });
    const bool new_front = place == grace_sessions_.begin();
    grace_sessions_.insert(place, std::move(dead));
    if (new_front && grace_timer_active_) {
        // The timer is set for a later deadline than this one: set it again for this one.
        cancel_timer(grace_timer_id_);
        grace_timer_active_ = false;
    }
    arm_grace_timer();
}

void FixOrderGatewayThread::arm_grace_timer() {
    if (grace_timer_active_ || grace_sessions_.empty()) {
        return;
    }
    // The entries are kept in deadline order, so the front is always the earliest due. A deadline
    // already in the past asks for the shortest timer the reactor will honour rather than a negative one.
    const auto now = std::chrono::steady_clock::now();
    const auto due = grace_sessions_.front().cancel_due;
    // Rounded up, not down: a timer that fires before the earliest deadline finds nothing due, and is armed again for what
    // remains (docs/bug_list.md, BUG-0239).
    const auto delay = due > now ? std::chrono::ceil<std::chrono::milliseconds>(due - now) : std::chrono::milliseconds{1};
    grace_timer_id_ = start_one_off_timer(delay);
    grace_timer_active_ = true;
}

fix_common::GatewayRefusal FixOrderGatewayThread::keep_until_answered(const pubsub_itc_fw_app::WalRecord& envelope, std::string_view comp_id,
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
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Error,
                   "FixOrderGatewayThread: could not encode the command ClOrdID={} to keep it -- sent without a copy, so it is not sent again after a change "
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

void FixOrderGatewayThread::ResendLinks::send_again(const pubsub_itc_fw::ConnectionID& connection, const uint8_t* kept, size_t size) {
    pubsub_itc_fw::BumpAllocator arena(owner_.resend_arena_buffer_.data(), owner_.resend_arena_buffer_.size());
    size_t bytes_consumed = 0;
    size_t arena_bytes_needed = 0;
    pubsub_itc_fw_app::WalRecordView kept_envelope{};
    if (!pubsub_itc_fw_app::decode(kept_envelope, kept, size, bytes_consumed, arena, arena_bytes_needed)) {
        PUBSUB_LOG_STR(owner_.get_logger(), pubsub_itc_fw::FwLogLevel::Error, "FixOrderGatewayThread: a kept command could not be decoded -- not sent again");
        return;
    }
    const pubsub_itc_fw_app::WalRecord again = fix_common::envelope_to_send_again(kept_envelope);
    owner_.send_pdu(connection, pubsub_itc_fw_app::WalRecord::message_pdu_id, 0, again,
                    pubsub_itc_fw::SendLatencyClass{pubsub_itc_fw::SendLatencyClass::Waited});
}

void FixOrderGatewayThread::ResendLinks::request_writable_notification(const pubsub_itc_fw::ConnectionID& connection) {
    owner_.request_writable_notification(connection);
}

void FixOrderGatewayThread::ResendLinks::stop_reading_commands() {
    owner_.set_member_reading(MemberReading::stopped);
}

void FixOrderGatewayThread::ResendLinks::read_commands_again() {
    owner_.set_member_reading(MemberReading::reading);
}

void FixOrderGatewayThread::set_member_reading(MemberReading reading) {
    const bool paused = reading == MemberReading::stopped;
    members_paused_ = paused;
    for (const pubsub_itc_fw::ConnectionID& connection : member_connections_) {
        if (paused) {
            pause_reading(connection);
        } else {
            resume_reading(connection);
            // The bytes read and not yet taken while paused are handed back now, whether or not the member has sent
            // anything since: a member waiting for answers to what it sent may send nothing more.
            deliver_raw_bytes_again(connection);
        }
    }
    report(pubsub_itc_fw::CommandReadingChanged{paused, static_cast<int64_t>(unanswered_commands_->unanswered()),
                                                static_cast<int64_t>(unanswered_commands_->most_unanswered())});
}

void FixOrderGatewayThread::on_connection_writable(pubsub_itc_fw::ConnectionID id) {
    if (unanswered_commands_.has_value()) {
        static_cast<void>(unanswered_commands_->on_connection_writable(id));
    }
}

void FixOrderGatewayThread::expire_grace_sessions() {
    grace_timer_active_ = false;

    const auto now = std::chrono::steady_clock::now();
    size_t expired_sessions = 0;
    while (!grace_sessions_.empty() && grace_sessions_.front().cancel_due <= now) {
        ++expired_sessions;
        // The session has ended for good, so its unanswered commands are not sent again.
        if (unanswered_commands_.has_value()) {
            static_cast<void>(unanswered_commands_->drop_session(grace_sessions_.front().client_comp_id));
        }
        grace_sessions_.pop_front();
    }

    if (expired_sessions > 0) {
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info,
                   "FixOrderGatewayThread: grace period expired for {} session(s) -- the venue cancels their orders; no reconnect arrived", expired_sessions);
    }

    arm_grace_timer();
}

bool FixOrderGatewayThread::reclaim_grace_session(std::string_view comp_id) {
    bool reclaimed = false;
    for (auto it = grace_sessions_.begin(); it != grace_sessions_.end();) {
        if (it->client_comp_id != comp_id) {
            ++it;
            continue;
        }
        // Back inside the window: the venue leaves the orders resting, which is the whole reason the grace period exists.
        reclaimed = true;
        it = grace_sessions_.erase(it);
    }
    return reclaimed;
}

void FixOrderGatewayThread::report_session_sequence_numbers() {
    // One small PDU per established session per interval. Cheap, and bounded by the number of
    // sessions rather than by traffic -- an idle session still advances its outbound number
    // through heartbeats, which is precisely the drift the sequencer cannot see.
    std::vector<std::pair<pubsub_itc_fw::ConnectionID, int>> shipped;
    for (const auto& [connection_id, session] : sessions_) {
        if (!session.session_established || session.client_comp_id.empty()) {
            continue;
        }
        pubsub_itc_fw_app::SessionSequenceUpdate update{};
        update.comp_id = session.client_comp_id;
        update.gateway_protocol_id = gateway_ids::fix_order_gateway;
        update.gateway_instance_id = config_.instance_id;
        update.gateway_session_connection_id = session.connection_id.get_value();
        update.outbound_seq_num = session.outbound_seq_num;
        update.inbound_seq_num = session.expected_inbound_seq_num;
        std::vector<pubsub_itc_fw_app::SeqNumRange> wire_ranges = unreported_report_seq_nums(session);
        update.report_seq_nums = pubsub_itc_fw_app::ListView<pubsub_itc_fw_app::SeqNumRange>{wire_ranges.data(), wire_ranges.size()};
        update.has_last_report_delivered = true;
        update.last_report_delivered = session.last_report_delivered;
        forward_pdu_to_sequencers(pubsub_itc_fw_app::SessionSequenceUpdate::message_pdu_id, update);
        shipped.emplace_back(connection_id, session.outbound_seq_num - 1);
    }

    // Advanced only after the PDUs are away, and in a second pass because the loop above holds
    // const references into the map. A range reported twice would cost nothing -- the sequencer
    // merges -- but a watermark moved before a failed send would lose it for good.
    for (const auto& [connection_id, shipped_to] : shipped) {
        const auto entry = sessions_.find(connection_id);
        if (entry != sessions_.end()) {
            entry->second.report_seq_nums_shipped_to = shipped_to;
        }
    }
}

void FixOrderGatewayThread::announce_session_bound(const FixSession& session) {
    if (session.client_comp_id.empty()) {
        return;
    }
    pubsub_itc_fw_app::SessionBound bound{};
    bound.comp_id = session.client_comp_id;
    bound.gateway_protocol_id = gateway_ids::fix_order_gateway;
    bound.gateway_instance_id = config_.instance_id;
    bound.gateway_session_connection_id = session.connection_id.get_value();
    // Told at bind time, not left to be inferred. The gateway discards what it is handed when
    // the member asked for a reset, but the sequencer would otherwise keep it -- and keep the
    // report-number ranges with it, which then describe a numbering that no longer exists.
    bound.reset_seq_nums = session.reset_seq_num_requested;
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
    PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info, "FixOrderGatewayThread: announced session comp_id='{}' bound to instance {} connection {}",
               session.client_comp_id, config_.instance_id, session.connection_id.get_value());
    report(pubsub_itc_fw_app::SessionAnnounced{session.client_comp_id, session.connection_id.get_value(), true});
}

void FixOrderGatewayThread::GatewayTestEventLinks::send_test_event(const pubsub_itc_fw::ConnectionID& connection, int16_t pdu_id, const uint8_t* bytes,
                                                                   size_t size) {
    owner_.send_pdu_payload(connection, pdu_id, 0, bytes, size);
}

void FixOrderGatewayThread::announce_sessions_on_new_link(pubsub_itc_fw::ConnectionID sequencer_connection_id) {
    int32_t announced = 0;
    for (auto& [connection_id, session] : sessions_) {
        if (session.client_comp_id.empty()) {
            continue; // never got as far as an identity, so there is nothing to bind
        }
        pubsub_itc_fw_app::SessionBound bound{};
        bound.comp_id = session.client_comp_id;
        bound.gateway_protocol_id = gateway_ids::fix_order_gateway;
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
        if (session.awaiting_sequence_state) {
            // Its numbering is still unsettled, so it is asked for again, as at its logon.
            send_pdu(sequencer_connection_id, pubsub_itc_fw_app::SessionBound::message_pdu_id, 0, bound);
            PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info,
                       "FixOrderGatewayThread: sequencer connection {} came up with comp_id='{}' still awaiting its numbering -- re-announcing the binding",
                       sequencer_connection_id.get_value(), session.client_comp_id);
        } else if (session.session_established) {
            // Settled already. The sequencer is told only where the session is connected.
            bound.still_connected = true;
            send_pdu(sequencer_connection_id, pubsub_itc_fw_app::SessionBound::message_pdu_id, 0, bound);
            PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info,
                       "FixOrderGatewayThread: sequencer connection {} came up -- announced again that comp_id='{}' is still connected here, connection {}",
                       sequencer_connection_id.get_value(), session.client_comp_id, session.connection_id.get_value());
        }
        if (!session.client_comp_id.empty()) {
            ++announced;
        }
    }
    // The end of the announcements, sent even when there were none, so that the sequencer knows it has been told of
    // every session this instance holds.
    pubsub_itc_fw_app::SessionsAnnounced done{};
    done.gateway_protocol_id = gateway_ids::fix_order_gateway;
    done.gateway_instance_id = config_.instance_id;
    done.sessions_announced = announced;
    send_pdu(sequencer_connection_id, pubsub_itc_fw_app::SessionsAnnounced::message_pdu_id, 0, done);
}

void FixOrderGatewayThread::announce_sessions_when_due(pubsub_itc_fw::ConnectionID sequencer_connection_id, pubsub_itc_fw::TimerID& delay_timer_id) {
    // A test can delay the announcements, to make a sequencer lead before it has been told of the sessions.
    if (config_.test_events.delay_session_announcements_ms > 0) {
        delay_timer_id = start_one_off_timer(std::chrono::milliseconds{config_.test_events.delay_session_announcements_ms});
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info,
                   "FixOrderGatewayThread: sequencer connection {} came up -- announcing the sessions in {} ms, as the test asked",
                   sequencer_connection_id.get_value(), config_.test_events.delay_session_announcements_ms);
        return;
    }
    announce_sessions_on_new_link(sequencer_connection_id);
}

int FixOrderGatewayThread::inbound_seq_num_of(const ParsedFixMessage& message) {
    const std::string_view field = message.get(Tag::MsgSeqNum);
    if (field.empty()) {
        return 0;
    }
    int seq_num = 0;
    if (std::from_chars(field.data(), field.data() + field.size(), seq_num).ec != std::errc{} || seq_num <= 0) {
        return 0;
    }
    return seq_num;
}

int FixOrderGatewayThread::new_seq_no_of(const ParsedFixMessage& message) {
    const std::string_view field = message.get(Tag::NewSeqNo);
    int new_seq_no = 0;
    if (field.empty() || std::from_chars(field.data(), field.data() + field.size(), new_seq_no).ec != std::errc{} || new_seq_no <= 0) {
        return 0;
    }
    return new_seq_no;
}

bool FixOrderGatewayThread::is_gap_fill(const ParsedFixMessage& message) {
    const std::string_view flag = message.get(Tag::GapFillFlag);
    return flag == "Y" || flag == "y";
}

void FixOrderGatewayThread::advance_expected_inbound(FixSession& session, int new_seq_no, std::string_view what) {
    if (new_seq_no > session.expected_inbound_seq_num) {
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info,
                   "FixOrderGatewayThread: connection {} comp_id='{}' {} -- the next MsgSeqNum expected from the member moves from {} to {}",
                   session.connection_id.get_value(), session.client_comp_id, what, session.expected_inbound_seq_num, new_seq_no);
        session.expected_inbound_seq_num = new_seq_no;
        return;
    }
    if (new_seq_no < session.expected_inbound_seq_num) {
        // A member's numbering never goes back. FIXT.1.1 answers such a request with a session-level Reject, which this
        // gateway does not send for it (docs/bug_list.md, BUG-0309); the request is refused by being ignored.
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Warning,
                   "FixOrderGatewayThread: connection {} comp_id='{}' {} asked for NewSeqNo={}, below the {} expected -- ignored, since a member's "
                   "numbering never goes back",
                   session.connection_id.get_value(), session.client_comp_id, what, new_seq_no, session.expected_inbound_seq_num);
    }
}

void FixOrderGatewayThread::reset_inbound_sequence(FixSession& session, const ParsedFixMessage& message) {
    advance_expected_inbound(session, new_seq_no_of(message), "SequenceReset");
    if (session.inbound_gap_open && session.expected_inbound_seq_num > session.inbound_gap_through) {
        session.inbound_gap_open = false;
        cancel_timer(session.resend_request_timer_id);
        session.resend_request_timer_id = pubsub_itc_fw::TimerID{};
        publish_open_gaps();
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info,
                   "FixOrderGatewayThread: connection {} comp_id='{}' the gap is closed by a SequenceReset -- the next MsgSeqNum expected is {}",
                   session.connection_id.get_value(), session.client_comp_id, session.expected_inbound_seq_num);
    }
}

FixOrderGatewayThread::InboundSequence FixOrderGatewayThread::classify_inbound_sequence(const FixSession& session, const ParsedFixMessage& message) {
    // No side effects, so both inbound paths can ask the same question and then do different
    // things about the answer. See docs/fix/inbound_sequence_checking.md.
    const int seq_num = inbound_seq_num_of(message);
    if (seq_num == 0) {
        return InboundSequence::Unnumbered;
    }
    if (seq_num == session.expected_inbound_seq_num) {
        return InboundSequence::InSequence;
    }
    if (seq_num > session.expected_inbound_seq_num) {
        // Missing, not late. A single connection is already ordered by TCP, so a number above
        // what was expected means the member skipped those numbers rather than that they are
        // still in flight behind this one.
        return InboundSequence::Gap;
    }

    // Below what was expected. PossDupFlag=Y is the member saying "you may already have this",
    // which is a retransmission of something the venue has processed and can simply be dropped.
    // Without it, the member has gone backwards, and FIXT.1.1 calls that a serious error: its
    // state can no longer be trusted, whatever the message says.
    const std::string_view poss_dup = message.get(Tag::PossDupFlag);
    return (poss_dup == "Y" || poss_dup == "y") ? InboundSequence::Duplicate : InboundSequence::TooLow;
}

void FixOrderGatewayThread::request_missing_messages(FixSession& session, int revealed_by_seq_num) {
    // Once per gap, not once per message. The member's later messages keep arriving until it
    // acts on the request, and every one of them looks like the same gap; asking again for each
    // would flood a member that is already doing what was asked.
    if (session.inbound_gap_open) {
        // Still open until the counter passes what revealed it, so a further message arriving
        // mid-resend does not provoke a second request. A member that gets one while answering
        // the first ignores it, and the session then waits on an answer that never comes.
        session.inbound_gap_through = std::max(session.inbound_gap_through, revealed_by_seq_num);
        return;
    }
    session.inbound_gap_open = true;
    session.inbound_gap_opened_at_ns = config_.wall_clock->now_ns();
    session.inbound_gap_through = revealed_by_seq_num;
    session.resend_requests_sent = 0;
    publish_open_gaps();

    PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Warning,
               "FixOrderGatewayThread: connection {} comp_id='{}' expected MsgSeqNum={} from the member and received {} -- messages are missing, asking for "
               "everything from {} on. No further orders from this member are processed until it answers",
               session.connection_id.get_value(), session.client_comp_id, session.expected_inbound_seq_num, revealed_by_seq_num,
               session.expected_inbound_seq_num);

    send_resend_request(session);
}

void FixOrderGatewayThread::publish_open_gaps() {
    int64_t awaiting = 0;
    int64_t oldest_ns = 0;
    for (const auto& [connection, session] : sessions_) {
        if (session.inbound_gap_open) {
            ++awaiting;
            oldest_ns = oldest_ns == 0 ? session.inbound_gap_opened_at_ns : std::min(oldest_ns, session.inbound_gap_opened_at_ns);
        }
    }
    sessions_awaiting_resend_gauge_.set(static_cast<double>(awaiting));
    oldest_open_gap_started_gauge_.set(static_cast<double>(oldest_ns) / 1e9);
}

void FixOrderGatewayThread::send_resend_request(FixSession& session) {
    // EndSeqNo=0 -- everything from here on. The message that revealed the gap was discarded
    // rather than held, so it has to come again, and it will, in order behind what preceded it.
    FixMessage request;
    request.set(Tag::MsgType, MsgType::ResendRequest);
    request.set(Tag::BeginSeqNo, std::to_string(session.expected_inbound_seq_num));
    request.set(Tag::EndSeqNo, std::string("0"));
    send_fix_to_session(session, request);
    ++session.resend_requests_sent;

    // Armed every time, so an unanswered request is bounded rather than waited on forever. A
    // member that never answers would otherwise have its flow stopped for as long as it stayed
    // connected, while looking healthy to anyone not reading the log.
    cancel_timer(session.resend_request_timer_id);
    session.resend_request_timer_id = start_one_off_timer(resend_request_retry_interval);
}

void FixOrderGatewayThread::retry_or_abandon_resend_request(FixSession& session) {
    if (!session.inbound_gap_open) {
        return; // answered while the timer was running
    }

    if (session.resend_requests_sent >= max_resend_requests) {
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Error,
                   "FixOrderGatewayThread: connection {} comp_id='{}' asked {} times for everything from MsgSeqNum={} and was not answered in {}s -- ending "
                   "the session. The member reconnects against the numbering the venue still holds, so this is recoverable",
                   session.connection_id.get_value(), session.client_comp_id, session.resend_requests_sent, session.expected_inbound_seq_num,
                   resend_request_retry_interval.count() * max_resend_requests);

        FixMessage logout;
        logout.set(Tag::MsgType, MsgType::Logout);
        logout.set(Tag::Text,
                   fmt::format("ResendRequest from {} unanswered after {} attempts", session.expected_inbound_seq_num, session.resend_requests_sent));
        send_fix_to_session(session, logout);
        session.session_established = false;
        disconnect_session(session, "ResendRequest unanswered");
        return;
    }

    PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Warning,
               "FixOrderGatewayThread: connection {} comp_id='{}' still waiting for MsgSeqNum={} after {}s -- asking again (attempt {} of {})",
               session.connection_id.get_value(), session.client_comp_id, session.expected_inbound_seq_num, resend_request_retry_interval.count(),
               session.resend_requests_sent + 1, max_resend_requests);
    send_resend_request(session);
}

void FixOrderGatewayThread::end_session_on_sequence_error(FixSession& session, int received_seq_num) {
    // FIXT.1.1 treats a number below what was expected, unmarked, as a serious error: the far
    // side has gone backwards and its state cannot be trusted. Ending the session is recoverable
    // -- the venue keeps the session's numbering, so the member reconnects and resynchronises
    // from it -- whereas continuing to accept orders through a session whose numbering the venue
    // does not believe is not.
    PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Error,
               "FixOrderGatewayThread: connection {} comp_id='{}' received MsgSeqNum={} when expecting {}, with no PossDupFlag -- the member's numbering has "
               "gone backwards, ending the session",
               session.connection_id.get_value(), session.client_comp_id, received_seq_num, session.expected_inbound_seq_num);

    FixMessage logout;
    logout.set(Tag::MsgType, MsgType::Logout);
    logout.set(Tag::Text, fmt::format("MsgSeqNum too low, expecting {} but received {}", session.expected_inbound_seq_num, received_seq_num));
    send_fix_to_session(session, logout);
    session.session_established = false;
    disconnect_session(session, "inbound MsgSeqNum below expected without PossDupFlag");
}

FixOrderGatewayThread::LogonSequence FixOrderGatewayThread::judge_logon_sequence(FixSession& session) {
    // The Logon is judged here rather than on arrival because the venue did not know what to
    // expect when it arrived: the expected number comes back on SessionBoundAck, which is what
    // has just happened. Everything below runs before the Logon reply goes out, so a session that
    // must not open never opens.
    if (session.logon_seq_num == 0) {
        // A Logon with no readable number would have failed validation before reaching here, so
        // this is defensive. Nothing to place it by, so nothing to conclude.
        return LogonSequence::Proceed;
    }
    if (session.logon_seq_num == session.expected_inbound_seq_num) {
        session.expected_inbound_seq_num = session.logon_seq_num + 1;
        return LogonSequence::Proceed;
    }
    if (session.logon_seq_num > session.expected_inbound_seq_num) {
        // Explicitly NOT grounds for refusing the logon. FIXT.1.1 says to complete it and then
        // ask for the gap, and a venue that refused here would lock out precisely the member
        // that has lost messages and needs to recover them.
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Warning,
                   "FixOrderGatewayThread: connection {} comp_id='{}' Logon carried MsgSeqNum={} when {} was expected -- completing the logon first, then "
                   "asking for what is missing",
                   session.connection_id.get_value(), session.client_comp_id, session.logon_seq_num, session.expected_inbound_seq_num);
        return LogonSequence::ProceedThenAskForGap;
    }
    if (session.logon_poss_dup) {
        return LogonSequence::Proceed; // a retransmitted Logon; the venue has already had it
    }
    return LogonSequence::EndSession;
}

void FixOrderGatewayThread::gap_fill_unreplayable_run(FixSession& session) {
    // How far the run of numbers the venue cannot replay reaches from where the replay stands.
    // Taken as a run rather than one at a time so a quiet spell -- several heartbeats in a row
    // with no orders between them -- costs the member one SequenceReset instead of one each.
    int run_end = session.outbound_seq_num;
    while (run_end <= session.replay_end_seq_num && !fix_common::seq_num_ranges::covers(session.report_seq_nums, run_end)) {
        ++run_end;
    }
    if (run_end == session.outbound_seq_num) {
        return;
    }

    const int gap_from = session.outbound_seq_num;
    FixMessage reset;
    reset.set(Tag::MsgType, MsgType::SequenceReset);
    reset.set(Tag::GapFillFlag, std::string("Y"));
    reset.set(Tag::NewSeqNo, std::to_string(run_end));
    send_fix_to_session(session, reset);
    progress_metrics_.count_gap_fill_sent();
    session.outbound_seq_num = run_end;

    PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info,
               "FixOrderGatewayThread: connection {} resend gap-filled {}..{} -- those numbers held something the venue cannot replay",
               session.connection_id.get_value(), gap_from, run_end - 1);
}

std::vector<pubsub_itc_fw_app::SeqNumRange> FixOrderGatewayThread::unreported_report_seq_nums(const FixSession& session) {
    // Only what has happened since the last report. The sequencer merges, so re-sending the
    // whole history every interval would be correct and would also make an update grow with
    // the session's age; this keeps it proportional to the traffic since the last one.
    const std::vector<fix_common::SeqNumRange> tail = fix_common::seq_num_ranges::from_seq_num(session.report_seq_nums, session.report_seq_nums_shipped_to + 1);

    std::vector<pubsub_itc_fw_app::SeqNumRange> wire;
    wire.reserve(tail.size());
    for (const fix_common::SeqNumRange& range : tail) {
        wire.push_back(pubsub_itc_fw_app::SeqNumRange{range.from_seq_num, range.to_seq_num});
    }
    return wire;
}

void FixOrderGatewayThread::announce_session_unbound(const FixSession& session) {
    // Only a session that was announced needs unannouncing. An unauthenticated connection
    // that dies during logon never had an identity, so there is nothing to unbind and
    // sending one would name an empty comp id. A session that logged out is no longer
    // established, but was, and must be unannounced like any other (docs/bug_list.md, BUG-0289).
    if ((!session.session_established && !session.clean_logout) || session.client_comp_id.empty()) {
        return;
    }
    pubsub_itc_fw_app::SessionUnbound unbound{};
    unbound.comp_id = session.client_comp_id;
    unbound.gateway_protocol_id = gateway_ids::fix_order_gateway;
    unbound.gateway_instance_id = config_.instance_id;
    unbound.gateway_session_connection_id = session.connection_id.get_value();
    // Where this session's numbering reached, so the next gateway to hold it carries on from
    // here rather than restarting the member at 1.
    unbound.outbound_seq_num = session.outbound_seq_num;
    unbound.inbound_seq_num = session.expected_inbound_seq_num;
    // And which of those numbers held a report, for the part not already reported. The next
    // gateway to hold this session answers its resends from this.
    std::vector<pubsub_itc_fw_app::SeqNumRange> wire_ranges = unreported_report_seq_nums(session);
    unbound.report_seq_nums = pubsub_itc_fw_app::ListView<pubsub_itc_fw_app::SeqNumRange>{wire_ranges.data(), wire_ranges.size()};
    unbound.has_last_report_delivered = true;
    unbound.last_report_delivered = session.last_report_delivered;
    // Whether the member said it was going, which decides whether its orders wait out the grace period.
    unbound.logged_out = session.clean_logout;
    forward_pdu_to_sequencers(pubsub_itc_fw_app::SessionUnbound::message_pdu_id, unbound);
    PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info, "FixOrderGatewayThread: announced session comp_id='{}' unbound from instance {} connection {}",
               session.client_comp_id, config_.instance_id, session.connection_id.get_value());
    report(pubsub_itc_fw_app::SessionAnnounced{session.client_comp_id, session.connection_id.get_value(), false});
}

FixSession* FixOrderGatewayThread::find_session_by_conn_id(int32_t gateway_session_connection_id) {
    auto it = sessions_.find(pubsub_itc_fw::ConnectionID{gateway_session_connection_id});
    if (it == sessions_.end()) {
        return nullptr;
    }
    return &it->second;
}

FixSession* FixOrderGatewayThread::find_session_by_comp_id(const std::string& comp_id) {
    for (auto& [connection_id, session] : sessions_) {
        if (session.client_comp_id == comp_id) {
            return &session;
        }
    }
    return nullptr;
}

} // namespaces

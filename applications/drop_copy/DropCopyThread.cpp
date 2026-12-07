// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include "DropCopyThread.hpp"
#include "CancelRejection.hpp"
#include "ScramClientProof.hpp"

#include <openssl/rand.h>

#include <algorithm>
#include <cctype>
#include <charconv>
#include <cstring>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>

#include <fmt/format.h>

#include <pubsub_itc_fw/AllocatorConfiguration.hpp>
#include <pubsub_itc_fw/ApplicationThreadConfiguration.hpp>
#include <pubsub_itc_fw/BumpAllocator.hpp>
#include <pubsub_itc_fw/FwLogLevel.hpp>
#include <pubsub_itc_fw/LoggingMacros.hpp>
#include <pubsub_itc_fw/QueueConfiguration.hpp>
#include <pubsub_itc_fw/ReactorControlCommand.hpp>
#include <pubsub_itc_fw/ThreadID.hpp>

#include <InboundSequence.hpp>

namespace drop_copy {

namespace {

using fix_session::FixMessage;
using fix_session::InboundSequence;
using fix_session::ParsedFixMessage;
namespace MsgType = fix_codec::msg_type;
namespace Tag = fix_codec::tag;

// How often the sessions' heartbeats, test requests and the timeouts of logons are looked at.
constexpr auto session_timer_interval = std::chrono::seconds{1};
// The bytes of a SCRAM client nonce, as the FIX gateway sends.
constexpr size_t scram_client_nonce_size = 16;
// Scratch space for decoding one execution report from a record.
constexpr size_t report_arena_size = 64 * 1024;

pubsub_itc_fw::QueueConfiguration make_queue_config() {
    pubsub_itc_fw::QueueConfiguration configuration{};
    configuration.low_watermark = 1;
    configuration.high_watermark = 64;
    return configuration;
}

pubsub_itc_fw::AllocatorConfiguration make_allocator_config(const DropCopyConfiguration& config, pubsub_itc_fw::QuillLogger& logger) {
    pubsub_itc_fw::AllocatorConfiguration configuration{};
    configuration.pool_name = "DropCopyPool";
    configuration.objects_per_pool = config.event_queue_pool_objects_per_slab;
    configuration.initial_pools = config.event_queue_pool_initial_slabs;
    configuration.handler_for_pool_exhausted = [&logger](void* /*context*/, int objects_per_pool) {
        PUBSUB_LOG(logger, pubsub_itc_fw::FwLogLevel::Error, "DropCopyPool exhausted: chaining new pool slab ({} objects)", objects_per_pool);
    };
    return configuration;
}

pubsub_itc_fw::ApplicationThreadConfiguration make_thread_config() {
    pubsub_itc_fw::ApplicationThreadConfiguration configuration;
    configuration.metrics_scope = "drop_copy_thread";
    return configuration;
}

bool is_yes(std::string_view flag) {
    return flag == "Y" || flag == "y";
}

int positive_number_or_zero(std::string_view text) {
    int number = 0;
    if (text.empty() || std::from_chars(text.data(), text.data() + text.size(), number).ec != std::errc{} || number < 0) {
        return 0;
    }
    return number;
}

std::string readable(std::string_view wire) {
    std::string text(wire);
    std::replace(text.begin(), text.end(), '\x01', '|');
    return text;
}

} // namespaces

DropCopyThread::DropCopyThread(ConstructorToken token, pubsub_itc_fw::QuillLogger& logger, pubsub_itc_fw::Reactor& reactor, const DropCopyConfiguration& config,
                               DropCopyScope scope, std::vector<SessionNumbers> numbers)
    : ApplicationThread(token, logger, reactor, "DropCopyThread", pubsub_itc_fw::ThreadID{1}, make_queue_config(), make_allocator_config(config, logger),
                        make_thread_config())
    , config_(config)
    , scope_(std::move(scope))
    , serialiser_(config.sender_comp_id, "CLIENT", *config.wall_clock)
    , authentication_primary_(config.authentication_heartbeat_interval)
    , authentication_secondary_(config.authentication_heartbeat_interval) {
    sessions_.resize(config.sessions.size());
    for (size_t index = 0; index < config.sessions.size(); ++index) {
        sessions_[index].config = config.sessions[index];
        sessions_[index].index = index;
        sessions_[index].numbers = std::move(numbers.at(index));
        sessions_[index].falling_behind = FallingBehind(config.falling_behind_limit_records);
    }
    report_buffer_.resize(fix_session::execution_report_initial_buffer_size);
    report_arena_.resize(report_arena_size);
}

// --- the framework's events ---------------------------------------------------------------------------------------

void DropCopyThread::on_app_ready_event() {
    connect_to_service(authentication_service_primary);
    if (config_.ha_enabled) {
        connect_to_service(authentication_service_secondary);
    }
    session_timer_id_ = start_recurring_timer(session_timer_interval);
    authentication_heartbeat_timer_id_ = start_recurring_timer(config_.authentication_heartbeat_interval);
    for (Session& session : sessions_) {
        // One gauge for each session, its scope the session's comp id. A metric's scope may hold only letters, digits and
        // underscores, so any other character of the comp id is written as an underscore.
        std::string scope = session.config.comp_id;
        std::replace_if(scope.begin(), scope.end(), [](char character) { return std::isalnum(static_cast<unsigned char>(character)) == 0; }, '_');
        session.records_behind_gauge = get_reactor().metrics().register_gauge(
            scope.c_str(), "drop_copy_session_records_behind",
            "How many records of the publishers' WAL a drop copy session is behind, as the last page its subscription received said");
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info,
                   "DropCopyThread: drop copy session {} receives the reports of {} comp id(s); its numbers: next outbound {}, next expected from the "
                   "client {}, topic records looked at up to {}",
                   session.config.comp_id, scope_.comp_id_count(session.index), session.numbers.next_outbound(), session.numbers.expected_inbound(),
                   session.numbers.position());
    }
}

void DropCopyThread::on_itc_message([[maybe_unused]] const pubsub_itc_fw::EventMessage& message) {}

void DropCopyThread::on_connection_established(pubsub_itc_fw::ConnectionID id) {
    const std::string_view service = id.service_name();
    if (service == authentication_service_primary || service == authentication_service_secondary) {
        const bool primary = service == authentication_service_primary;
        fix_common::AuthenticationServiceLink& link = primary ? authentication_primary_ : authentication_secondary_;
        link.on_established(id, Clock::now());
        send_authentication_heartbeat(id);
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info,
                   "DropCopyThread: {} authentication service connection {} established -- logons are sent to it once it answers",
                   primary ? "primary" : "secondary", id.get_value());
        return;
    }

    Session* session = nullptr;
    Feed* feed = nullptr;
    if (feed_service(service, session, feed)) {
        // A connection the session no longer wants, made by a retry the reactor had waiting, or a second one to the
        // same publisher, is closed again.
        const bool already_connected = std::any_of(feed->connections.begin(), feed->connections.end(),
                                                   [&](const pubsub_itc_fw::ConnectionID& existing) { return existing.service_name() == service; });
        if (feed->channel == nullptr || already_connected) {
            disconnect(id, "a connection to a publisher this drop copy session does not need now");
            return;
        }
        feed->connections.push_back(id);
        // Not read while the client has more waiting, nor, for the ordinary subscription, while a resend is answered.
        if (feed->paused_for_client || (feed == &session->live && session->resend.has_value())) {
            pause_reading(id);
        }
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Debug, "DropCopyThread: session {} connected to '{}', asking for records after {}",
                   session->config.comp_id, service, feed->channel->last_applied_seq_no());
        feed->channel->on_connected(id);
        return;
    }

    // A drop copy client.
    Client client;
    client.connection_id = id;
    client.connected_at = Clock::now();
    client.parser = std::make_unique<fix_session::FixParser>(
        get_logger(), [this, id](const ParsedFixMessage& message, const fix_codec::FixMessageReader&) { on_client_message(id, message); },
        [this, id](const ParsedFixMessage& message, const fix_codec::FixReject& reject) {
            char description[256];
            PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Warning,
                       "DropCopyThread: connection {} sent MsgType={}, which fails the FIX checks ({}) -- not acted on", id.get_value(), message.msg_type(),
                       reject.describe(description, sizeof(description)));
        });
    clients_.emplace(id, std::move(client));
    PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info, "DropCopyThread: drop copy client connection {} established", id.get_value());
}

void DropCopyThread::on_connection_lost(const pubsub_itc_fw::ConnectionID& id, const std::string& reason) {
    for (auto* link : {&authentication_primary_, &authentication_secondary_}) {
        const fix_common::AuthenticationServiceLink::LossCause cause = link->on_lost(id);
        if (cause != fix_common::AuthenticationServiceLink::LossCause::NotThisConnection) {
            PUBSUB_LOG(get_logger(),
                       cause == fix_common::AuthenticationServiceLink::LossCause::ClosedByPeer ? pubsub_itc_fw::FwLogLevel::Warning
                                                                                               : pubsub_itc_fw::FwLogLevel::Info,
                       "DropCopyThread: {} authentication service connection {} lost: {}", link == &authentication_primary_ ? "primary" : "secondary",
                       id.get_value(), reason);
            return;
        }
    }

    Session* session = nullptr;
    Feed* feed = nullptr;
    if (find_feed(id, session, feed)) {
        feed->connections.erase(std::remove(feed->connections.begin(), feed->connections.end(), id), feed->connections.end());
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info,
                   "DropCopyThread: session {} lost a connection to a publisher ({}) -- the reactor connects again", session->config.comp_id, reason);
        return;
    }

    if (clients_.count(id) != 0) {
        on_client_lost(id, reason);
    }
}

void DropCopyThread::on_connection_writable(pubsub_itc_fw::ConnectionID id) {
    for (Session& session : sessions_) {
        if (!session.client.has_value() || !(*session.client == id)) {
            continue;
        }
        // The client has taken what it was sent: read the next page for it.
        if (session.resend_feed.paused_for_client) {
            session.resend_feed.paused_for_client = false;
            resume_feed(session.resend_feed);
        }
        if (session.live.paused_for_client) {
            session.live.paused_for_client = false;
            if (!session.resend.has_value()) {
                resume_feed(session.live);
            }
        }
        return;
    }
}

void DropCopyThread::on_raw_socket_message(const pubsub_itc_fw::EventMessage& message) {
    const pubsub_itc_fw::ConnectionID id = message.connection_id();
    Client* client = find_client(id);
    if (client == nullptr || message.payload() == nullptr || message.payload_size() <= 0) {
        return;
    }
    const fix_session::InboundByteCursor::NewBytes fresh =
        client->cursor.on_event(message.payload(), static_cast<size_t>(message.payload_size()), message.tail_position());
    if (fresh.inconsistent) {
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Error,
                   "DropCopyThread: connection {} the positions of its bytes contradict what has been read -- disconnecting", id.get_value());
        disconnect(id, "the positions of the connection's bytes are inconsistent");
        return;
    }
    if (fresh.size == 0) {
        return;
    }
    if (!client->preamble_verified) {
        const std::string_view preamble = fix_session::expected_preamble;
        const size_t to_check = std::min(fresh.size, preamble.size());
        if (std::memcmp(fresh.data, preamble.data(), to_check) != 0) {
            PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info, "DropCopyThread: connection {} does not begin as a FIXT.1.1 session -- disconnecting",
                       id.get_value());
            commit_raw_bytes(id, static_cast<int64_t>(fresh.size));
            client->cursor.note_committed(fresh.size);
            disconnect(id, "not a FIXT.1.1 session");
            return;
        }
        if (fresh.size < preamble.size()) {
            return;
        }
        client->preamble_verified = true;
    }
    const size_t consumed = client->parser->feed(fresh.data, fresh.size);
    // The parser's callbacks may have refused the client, but a client is only forgotten when its connection is lost,
    // so it is still there to commit for.
    commit_raw_bytes(id, static_cast<int64_t>(consumed));
    client->cursor.note_committed(consumed);
}

void DropCopyThread::on_framework_pdu_message(const pubsub_itc_fw::EventMessage& message) {
    const pubsub_itc_fw::ConnectionID id = message.connection_id();
    const bool from_primary = authentication_primary_.owns(id);
    if (from_primary || authentication_secondary_.owns(id)) {
        fix_common::AuthenticationServiceLink& link = from_primary ? authentication_primary_ : authentication_secondary_;
        if (link.on_heard(Clock::now())) {
            PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info, "DropCopyThread: {} authentication service connection {} is answering",
                       from_primary ? "primary" : "secondary", id.get_value());
        }
        if (message.pdu_id() == pubsub_itc_fw_app::AuthenticationChallenge::message_pdu_id) {
            handle_authentication_challenge(message);
            return;
        }
        if (message.pdu_id() == pubsub_itc_fw_app::AuthenticationResult::message_pdu_id) {
            handle_authentication_result(message);
            return;
        }
        release_pdu_payload(message);
        return;
    }

    Session* session = nullptr;
    Feed* feed = nullptr;
    if (!find_feed(id, session, feed) || feed->channel == nullptr) {
        release_pdu_payload(message);
        return;
    }

    std::vector<uint8_t>& arena_buffer = decode_arena_buffer();
    pubsub_itc_fw::BumpAllocator arena(arena_buffer.data(), arena_buffer.capacity());
    if (message.pdu_id() == pubsub_itc_fw::TopicSubscribeAck::message_pdu_id) {
        pubsub_itc_fw::TopicSubscribeAckView view{};
        size_t consumed = 0;
        size_t arena_needed = 0;
        if (pubsub_itc_fw::decode(view, message.payload(), static_cast<size_t>(message.payload_size()), consumed, arena, arena_needed)) {
            feed->channel->on_subscribe_ack(view);
            PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info, "DropCopyThread: session {} subscribed{} on '{}', which leads, after record {}",
                       session->config.comp_id, feed == &session->resend_feed ? " for a resend" : "", id.service_name(), view.accepted_from_seq_no);
        }
    } else if (message.pdu_id() == pubsub_itc_fw::TopicPage::message_pdu_id) {
        const int64_t sent_before = session->messages_sent;
        feed->channel->on_page_from(id, message.payload(), static_cast<size_t>(message.payload_size()), arena);
        if (feed->close_after_page) {
            stop_feed(*feed);
        }
        if (feed == &session->live && feed->channel != nullptr) {
            if (!session->numbers.note_position(feed->channel->last_applied_seq_no())) {
                stop_for_a_file_that_cannot_be_written(*session);
            }
            note_how_far_behind(*session);
        }
        // Not read again until the client's connection has taken what the page brought (docs/venue/drop_copy.md,
        // section 7). The ordinary subscription is paused too when a resend has just finished, because the resend's
        // messages are still waiting to be taken.
        if (session->messages_sent != sent_before && session->client.has_value()) {
            for (Feed* waiting : {&session->live, &session->resend_feed}) {
                if (waiting->channel != nullptr && !waiting->paused_for_client) {
                    waiting->paused_for_client = true;
                    pause_feed(*waiting);
                }
            }
            request_writable_notification(*session->client);
        }
    } else if (message.pdu_id() == pubsub_itc_fw::TopicNotLeader::message_pdu_id) {
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Debug, "DropCopyThread: session {}: '{}' does not lead", session->config.comp_id,
                   id.service_name());
    }
    release_pdu_payload(message);
}

void DropCopyThread::note_how_far_behind(Session& session) {
    const FallingBehind::Change change =
        session.falling_behind.note(session.live.channel->publisher_newest_seq_no(), session.live.channel->last_applied_seq_no());
    session.records_behind_gauge.set(static_cast<double>(session.falling_behind.records_behind()));
    if (change == FallingBehind::Change::FellBehind) {
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Warning,
                   "DropCopyThread: drop copy session {} is {} records behind the publisher, more than the limit of {}; its client is reading "
                   "more slowly than the venue writes. It is not disconnected, and is sent everything as it catches up",
                   session.config.comp_id, session.falling_behind.records_behind(), session.falling_behind.limit_records());
    } else if (change == FallingBehind::Change::CaughtUp) {
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info,
                   "DropCopyThread: drop copy session {} has caught up: {} records behind, within the limit of {}", session.config.comp_id,
                   session.falling_behind.records_behind(), session.falling_behind.limit_records());
    }
}

void DropCopyThread::on_timer_event(pubsub_itc_fw::TimerID id) {
    if (id == session_timer_id_) {
        on_session_timer();
    } else if (id == authentication_heartbeat_timer_id_) {
        on_authentication_heartbeat_timer();
    }
}

void DropCopyThread::topic_send_subscribe_request(pubsub_itc_fw::ConnectionID connection_id, const pubsub_itc_fw::TopicSubscribeRequest& request) {
    send_pdu(connection_id, pubsub_itc_fw::TopicSubscribeRequest::message_pdu_id, 0, request);
}

void DropCopyThread::topic_send_ack(pubsub_itc_fw::ConnectionID connection_id, const pubsub_itc_fw::TopicAck& ack) {
    // The records acknowledged are written down as looked at first, so that a restart between the two cannot lose them
    // (docs/venue/drop_copy.md, section 4.2).
    Session* session = nullptr;
    Feed* feed = nullptr;
    if (find_feed(connection_id, session, feed) && feed == &session->live) {
        if (!session->numbers.note_position(ack.last_seq_no)) {
            stop_for_a_file_that_cannot_be_written(*session);
            return;
        }
    }
    send_pdu(connection_id, pubsub_itc_fw::TopicAck::message_pdu_id, 0, ack);
}

// --- clients and sessions -----------------------------------------------------------------------------------------

DropCopyThread::Client* DropCopyThread::find_client(const pubsub_itc_fw::ConnectionID& id) {
    const auto found = clients_.find(id);
    return found == clients_.end() ? nullptr : &found->second;
}

DropCopyThread::Session* DropCopyThread::session_of_client(const Client& client) {
    if (!client.session_index.has_value()) {
        return nullptr;
    }
    return &sessions_.at(*client.session_index);
}

void DropCopyThread::on_client_message(const pubsub_itc_fw::ConnectionID& id, const ParsedFixMessage& message) {
    Client* client = find_client(id);
    if (client == nullptr || client->closing) {
        return;
    }
    const std::string_view type = message.msg_type();
    PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Debug, "DropCopyThread: connection {} FIX IN: MsgType={} MsgSeqNum={}", id.get_value(), type,
               message.get(Tag::MsgSeqNum));
    if (!client->logged_on) {
        if (type == MsgType::Logon && !client->logon_received) {
            handle_logon(*client, message);
            return;
        }
        if (!client->logon_received) {
            PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Warning, "DropCopyThread: connection {} sent MsgType={} before a Logon -- disconnecting",
                       id.get_value(), type);
            client->closing = true;
            disconnect(id, "first message was not a Logon");
        }
        // Anything else sent while the logon is being authenticated is not read.
        return;
    }
    Session* session = session_of_client(*client);
    if (session != nullptr) {
        handle_session_message(*session, *client, message);
    }
}

void DropCopyThread::handle_logon(Client& client, const ParsedFixMessage& message) {
    client.logon_received = true;
    client.comp_id = std::string(message.get(Tag::SenderCompID));
    const std::string_view password = message.get(Tag::Password);
    client.password.assign(password.data(), password.size());
    client.logon_seq_num = fix_session::inbound_seq_num_of(message);
    client.logon_poss_dup = is_yes(message.get(Tag::PossDupFlag));
    client.reset_requested = is_yes(message.get(Tag::ResetSeqNumFlag));
    const int heartbeat_interval = positive_number_or_zero(message.get(Tag::HeartBtInt));
    client.heartbeat_interval_seconds = heartbeat_interval > 0 ? heartbeat_interval : 30;

    PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info, "DropCopyThread: connection {} Logon from SenderCompID='{}'{}", client.connection_id.get_value(),
               client.comp_id, client.reset_requested ? " asking for both directions' numbers to start again at 1" : "");

    const auto configured = std::find_if(sessions_.begin(), sessions_.end(), [&](const Session& session) { return session.config.comp_id == client.comp_id; });
    if (configured == sessions_.end()) {
        refuse_logon(client, "Not a drop copy session of this venue", "the comp id is not a configured drop copy session");
        return;
    }
    const size_t index = configured->index;
    const bool another_client = configured->client.has_value() || std::any_of(clients_.begin(), clients_.end(), [&](const auto& entry) {
                                    const Client& other = entry.second;
                                    return &other != &client && other.session_index == index && !other.closing;
                                });
    if (another_client) {
        refuse_logon(client, "This drop copy session is already logged on", "the session is already logged on, or logging on, on another connection");
        return;
    }
    client.session_index = index;

    const pubsub_itc_fw::ConnectionID authentication = authentication_connection();
    if (!authentication.is_valid()) {
        refuse_logon(client, "Authentication service unavailable", "no authentication service is connected and answering");
        return;
    }
    uint8_t nonce[scram_client_nonce_size];
    if (RAND_bytes(nonce, static_cast<int>(sizeof(nonce))) != 1) {
        refuse_logon(client, "Logon could not be processed", "a client nonce could not be generated");
        return;
    }
    client.client_nonce.assign(nonce, nonce + sizeof(nonce));
    client.authenticating = true;
    client.authentication_started = Clock::now();

    pubsub_itc_fw_app::AuthenticationRequest request{};
    request.request_id = static_cast<int64_t>(client.connection_id.get_value());
    request.comp_id = client.comp_id;
    request.client_nonce = pubsub_itc_fw_app::BytesView{client.client_nonce.data(), client.client_nonce.size()};
    send_pdu(authentication, pubsub_itc_fw_app::AuthenticationRequest::message_pdu_id, 0, request);
}

void DropCopyThread::complete_logon(Client& client, Session& session) {
    // Where the client's own numbering stands against what is expected of it (docs/fix/inbound_sequence_checking.md).
    int32_t expected_after = session.numbers.expected_inbound();
    bool ask_for_gap = false;
    if (client.reset_requested) {
        if (!session.numbers.note_reset()) {
            stop_for_a_file_that_cannot_be_written(session);
            return;
        }
        expected_after = client.logon_seq_num + 1;
    } else if (client.logon_seq_num == 0) {
        refuse_logon(client, "Logon has no MsgSeqNum", "the Logon carries no MsgSeqNum");
        return;
    } else if (client.logon_seq_num == session.numbers.expected_inbound()) {
        expected_after = client.logon_seq_num + 1;
    } else if (client.logon_seq_num > session.numbers.expected_inbound()) {
        ask_for_gap = true;
    } else if (!client.logon_poss_dup) {
        refuse_logon(client, fmt::format("MsgSeqNum too low, expecting {} but received {}", session.numbers.expected_inbound(), client.logon_seq_num),
                     "the Logon's MsgSeqNum is below the number expected");
        return;
    }
    if (!session.numbers.note_expected_inbound(expected_after)) {
        stop_for_a_file_that_cannot_be_written(session);
        return;
    }

    client.logged_on = true;
    session.client = client.connection_id;
    session.heartbeat_interval_seconds = client.heartbeat_interval_seconds;
    session.last_sent = Clock::now();
    session.last_received = Clock::now();
    session.test_request_outstanding = false;
    session.inbound_gap_requested = false;
    session.deferred_test_request_id.reset();

    FixMessage reply;
    reply.set(Tag::MsgType, MsgType::Logon);
    reply.set(Tag::EncryptMethod, 0);
    reply.set(Tag::HeartBtInt, session.heartbeat_interval_seconds);
    if (client.reset_requested) {
        reply.set(Tag::ResetSeqNumFlag, std::string("Y"));
    }
    reply.set(Tag::DefaultApplVerID, std::string("9"));
    if (!send_session_message(session, reply)) {
        return;
    }
    PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info,
               "DropCopyThread: drop copy session {} logged on, on connection {} -- sending the reports after topic record {}, from outbound number {}",
               session.config.comp_id, client.connection_id.get_value(), session.numbers.position(), session.numbers.next_outbound());

    if (ask_for_gap) {
        FixMessage resend_request;
        resend_request.set(Tag::MsgType, MsgType::ResendRequest);
        resend_request.set(Tag::BeginSeqNo, session.numbers.expected_inbound());
        resend_request.set(Tag::EndSeqNo, 0);
        session.inbound_gap_requested = true;
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Warning,
                   "DropCopyThread: drop copy session {} logged on at MsgSeqNum {} when {} was expected -- asking for the messages missed",
                   session.config.comp_id, client.logon_seq_num, session.numbers.expected_inbound());
        if (!send_session_message(session, resend_request)) {
            return;
        }
    }
    start_feed(session, FeedKind::Live, session.numbers.position());
}

void DropCopyThread::handle_session_message(Session& session, Client& client, const ParsedFixMessage& message) {
    session.last_received = Clock::now();
    session.test_request_outstanding = false;
    const std::string_view type = message.msg_type();

    // A SequenceReset that is not a gap fill sets the number expected next, whatever its own number (FIXT.1.1).
    if (type == MsgType::SequenceReset && !fix_session::is_gap_fill(message)) {
        const int new_seq_no = fix_session::new_seq_no_of(message);
        if (new_seq_no > session.numbers.expected_inbound()) {
            if (!session.numbers.note_expected_inbound(new_seq_no)) {
                stop_for_a_file_that_cannot_be_written(session);
                return;
            }
            session.inbound_gap_requested = false;
        } else {
            PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Warning,
                       "DropCopyThread: drop copy session {} sent a SequenceReset to {}, not above the {} expected -- ignored", session.config.comp_id,
                       new_seq_no, session.numbers.expected_inbound());
        }
        return;
    }

    switch (fix_session::classify_inbound_sequence(session.numbers.expected_inbound(), message)) {
        case InboundSequence::InSequence: {
            int32_t expected = session.numbers.expected_inbound() + 1;
            if (type == MsgType::SequenceReset) {
                expected = std::max(expected, static_cast<int32_t>(fix_session::new_seq_no_of(message)));
            }
            if (!session.numbers.note_expected_inbound(expected)) {
                stop_for_a_file_that_cannot_be_written(session);
                return;
            }
            break;
        }
        case InboundSequence::Gap:
            // A drop copy client sends only session messages, so they are acted on while the gap is filled.
            if (!session.inbound_gap_requested) {
                session.inbound_gap_requested = true;
                FixMessage resend_request;
                resend_request.set(Tag::MsgType, MsgType::ResendRequest);
                resend_request.set(Tag::BeginSeqNo, session.numbers.expected_inbound());
                resend_request.set(Tag::EndSeqNo, 0);
                PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Warning,
                           "DropCopyThread: drop copy session {} sent MsgSeqNum {} when {} was expected -- asking for the messages missed",
                           session.config.comp_id, fix_session::inbound_seq_num_of(message), session.numbers.expected_inbound());
                if (!send_session_message(session, resend_request)) {
                    return;
                }
            }
            break;
        case InboundSequence::Duplicate:
            return;
        case InboundSequence::TooLow: {
            const std::string text =
                fmt::format("MsgSeqNum too low, expecting {} but received {}", session.numbers.expected_inbound(), fix_session::inbound_seq_num_of(message));
            FixMessage logout;
            logout.set(Tag::MsgType, MsgType::Logout);
            logout.set(Tag::Text, text);
            static_cast<void>(send_session_message(session, logout));
            end_session(session, text);
            return;
        }
        case InboundSequence::Unnumbered:
            PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Warning, "DropCopyThread: drop copy session {} sent MsgType={} with no MsgSeqNum -- ignored",
                       session.config.comp_id, type);
            return;
    }

    if (type == MsgType::Heartbeat || type == MsgType::SequenceReset) {
        return;
    }
    if (type == MsgType::TestRequest) {
        const std::string test_request_id(message.get(Tag::TestReqID));
        if (session.resend.has_value()) {
            session.deferred_test_request_id = test_request_id;
            return;
        }
        FixMessage heartbeat;
        heartbeat.set(Tag::MsgType, MsgType::Heartbeat);
        heartbeat.set(Tag::TestReqID, test_request_id);
        static_cast<void>(send_session_message(session, heartbeat));
        return;
    }
    if (type == MsgType::ResendRequest) {
        handle_resend_request(session, message);
        return;
    }
    if (type == MsgType::Logout) {
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info, "DropCopyThread: drop copy session {} logged out", session.config.comp_id);
        FixMessage logout;
        logout.set(Tag::MsgType, MsgType::Logout);
        static_cast<void>(send_session_message(session, logout));
        end_session(session, "the client logged out");
        return;
    }
    if (type == MsgType::Logon) {
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Warning, "DropCopyThread: drop copy session {} sent a second Logon -- ignored",
                   session.config.comp_id);
        return;
    }
    // A drop copy session only receives: it sends no orders, cancels or requests of any other kind.
    PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Warning,
               "DropCopyThread: drop copy session {} sent MsgType={} -- refused, as a drop copy session sends only session messages", session.config.comp_id,
               type);
    FixMessage reject;
    reject.set(Tag::MsgType, MsgType::BusinessMessageReject);
    reject.set(Tag::RefSeqNum, fix_session::inbound_seq_num_of(message));
    reject.set(Tag::RefMsgType, type);
    reject.set(Tag::BusinessRejectReason, 3); // unsupported message type
    reject.set(Tag::Text, std::string("A drop copy session sends only session messages"));
    static_cast<void>(send_session_message(session, reject));
    static_cast<void>(client);
}

void DropCopyThread::handle_resend_request(Session& session, const ParsedFixMessage& message) {
    const int32_t last_sent = session.numbers.next_outbound() - 1;
    int32_t begin = positive_number_or_zero(message.get(Tag::BeginSeqNo));
    int32_t end = positive_number_or_zero(message.get(Tag::EndSeqNo));
    if (begin < 1) {
        begin = 1;
    }
    if (end == 0 || end > last_sent) {
        end = last_sent;
    }
    if (session.resend.has_value()) {
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Warning,
                   "DropCopyThread: drop copy session {} asked for {} to {} while a resend is still being answered -- ignored", session.config.comp_id, begin,
                   end);
        return;
    }
    if (begin > end) {
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Warning,
                   "DropCopyThread: drop copy session {} asked for messages from {}, and the last sent was {} -- nothing to send again", session.config.comp_id,
                   begin, last_sent);
        return;
    }

    Resend resend;
    resend.begin = begin;
    resend.end = end;
    for (int32_t outbound = begin; outbound <= end; ++outbound) {
        const int64_t record = session.numbers.record_of_outbound(outbound);
        if (record > 0) {
            resend.reports.push_back(Resend::Report{outbound, record});
        }
    }
    PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info,
               "DropCopyThread: drop copy session {} asked for {} to {}: {} report(s) to send again, the rest gap-filled", session.config.comp_id, begin, end,
               resend.reports.size());
    if (resend.reports.empty()) {
        send_gap_fill(session, begin, end + 1);
        return;
    }
    if (resend.reports.front().outbound > begin) {
        send_gap_fill(session, begin, resend.reports.front().outbound);
    }
    const int64_t first_record = resend.reports.front().record;
    session.resend = std::move(resend);
    // No new number is used while the resend is answered.
    pause_feed(session.live);
    start_feed(session, FeedKind::Resend, first_record - 1);
}

void DropCopyThread::end_session(Session& session, const std::string& reason) {
    if (session.client.has_value()) {
        Client* client = find_client(*session.client);
        if (client != nullptr) {
            client->closing = true;
        }
        disconnect(*session.client, reason);
    }
    PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info, "DropCopyThread: drop copy session {} ended: {}", session.config.comp_id, reason);
    session.client.reset();
    session.resend.reset();
    // A session with no client is not reading, so it is not measured; it is reported afresh if it logs on still behind.
    session.falling_behind.reset();
    session.records_behind_gauge.set(0.0);
    stop_feed(session.live);
    stop_feed(session.resend_feed);
}

void DropCopyThread::refuse_logon(Client& client, const std::string& text, const std::string& reason) {
    PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Warning, "DropCopyThread: connection {} Logon from '{}' refused: {}", client.connection_id.get_value(),
               client.comp_id, reason);
    FixMessage logout;
    logout.set(Tag::MsgType, MsgType::Logout);
    logout.set(Tag::Text, text);
    send_to_client_unnumbered(client, logout);
    std::fill(client.password.begin(), client.password.end(), '\0');
    client.password.clear();
    client.authenticating = false;
    client.closing = true;
    disconnect(client.connection_id, reason);
}

void DropCopyThread::disconnect(const pubsub_itc_fw::ConnectionID& id, const std::string& reason) {
    PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Debug, "DropCopyThread: closing connection {}: {}", id.get_value(), reason);
    pubsub_itc_fw::ReactorControlCommand command(pubsub_itc_fw::ReactorControlCommand::CommandTag::Disconnect);
    command.connection_id_ = id;
    get_reactor().enqueue_control_command(command);
}

void DropCopyThread::on_client_lost(const pubsub_itc_fw::ConnectionID& id, const std::string& reason) {
    for (Session& session : sessions_) {
        if (session.client.has_value() && *session.client == id) {
            PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info, "DropCopyThread: drop copy session {} disconnected ({})", session.config.comp_id, reason);
            session.client.reset();
            session.resend.reset();
            session.falling_behind.reset();
            session.records_behind_gauge.set(0.0);
            stop_feed(session.live);
            stop_feed(session.resend_feed);
        }
    }
    clients_.erase(id);
    PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info, "DropCopyThread: drop copy client connection {} closed: {}", id.get_value(), reason);
}

// --- sending to a client ------------------------------------------------------------------------------------------

bool DropCopyThread::send_session_message(Session& session, const FixMessage& message) {
    const int32_t seq_num = session.numbers.next_outbound();
    if (!session.numbers.note_sent(0)) {
        stop_for_a_file_that_cannot_be_written(session);
        return false;
    }
    send_raw_to(session, serialiser_.serialise(message, seq_num, session.config.comp_id));
    return true;
}

void DropCopyThread::send_session_message_on(Session& session, const FixMessage& message, int32_t seq_num) {
    send_raw_to(session, serialiser_.serialise(message, seq_num, session.config.comp_id));
}

void DropCopyThread::send_to_client_unnumbered(Client& client, const FixMessage& message) {
    const std::string wire = serialiser_.serialise(message, 1, client.comp_id.empty() ? std::string("CLIENT") : client.comp_id);
    PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Debug, "DropCopyThread: connection {} FIX OUT: {}", client.connection_id.get_value(), readable(wire));
    send_raw(client.connection_id, wire.data(), static_cast<uint32_t>(wire.size()));
}

bool DropCopyThread::send_copy(Session& session, const pubsub_itc_fw::TopicRecordView& record, std::optional<int32_t> resend_seq_num) {
    pubsub_itc_fw::BumpAllocator arena(report_arena_.data(), report_arena_.size());
    pubsub_itc_fw_app::ExecutionReportView view{};
    size_t consumed = 0;
    size_t arena_needed = 0;
    if (!pubsub_itc_fw_app::decode(view, record.payload.data, record.payload.size, consumed, arena, arena_needed)) {
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Error, "DropCopyThread: topic record {} is not an execution report that decodes -- not copied",
                   record.seq_no);
        return false;
    }
    const bool resending = resend_seq_num.has_value();
    const int32_t seq_num = resending ? *resend_seq_num : session.numbers.next_outbound();
    const bool cancel_rejection = fix_common::is_cancel_rejection(view);
    const auto encode = [&]() {
        return cancel_rejection ? fix_session::encode_order_cancel_reject(view, config_.sender_comp_id, session.config.comp_id, seq_num, *config_.wall_clock,
                                                                          report_buffer_.data(), report_buffer_.size(), resending, record.wall_time_ns,
                                                                          record.poss_resend, record.sender_comp_id)
                                : fix_session::encode_execution_report(view, config_.sender_comp_id, session.config.comp_id, seq_num, *config_.wall_clock,
                                                                       report_buffer_.data(), report_buffer_.size(), resending, record.wall_time_ns,
                                                                       record.poss_resend, record.sender_comp_id);
    };
    std::string_view wire = encode();
    while (wire.empty() && report_buffer_.size() < fix_session::max_execution_report_buffer_size) {
        report_buffer_.resize(report_buffer_.size() * 2);
        wire = encode();
    }
    if (wire.empty()) {
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Error, "DropCopyThread: topic record {} is too large to encode -- not copied", record.seq_no);
        return false;
    }
    if (!resending && !session.numbers.note_sent(record.seq_no)) {
        stop_for_a_file_that_cannot_be_written(session);
        return false;
    }
    send_raw_to(session, wire);
    return true;
}

void DropCopyThread::send_gap_fill(Session& session, int32_t from, int32_t new_seq_no) {
    FixMessage gap_fill;
    gap_fill.set(Tag::MsgType, MsgType::SequenceReset);
    gap_fill.set(Tag::GapFillFlag, std::string("Y"));
    gap_fill.set(Tag::NewSeqNo, std::to_string(new_seq_no));
    send_session_message_on(session, gap_fill, from);
}

void DropCopyThread::send_raw_to(Session& session, std::string_view wire) {
    if (!session.client.has_value() || wire.empty()) {
        return;
    }
    PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Debug, "DropCopyThread: session {} FIX OUT: {}", session.config.comp_id, readable(wire));
    send_raw(*session.client, wire.data(), static_cast<uint32_t>(wire.size()));
    session.last_sent = Clock::now();
    ++session.messages_sent;
}

// --- the topic ----------------------------------------------------------------------------------------------------

void DropCopyThread::start_feed(Session& session, FeedKind kind, int64_t after_record) {
    const bool resend = kind == FeedKind::Resend;
    Feed& feed = resend ? session.resend_feed : session.live;
    stop_feed(feed);
    const size_t index = session.index;
    pubsub_itc_fw::TopicSubscriberChannel::RecordSink sink;
    if (resend) {
        sink = [this, index](const pubsub_itc_fw::TopicRecordView& record) { on_resend_record(index, record); };
    } else {
        sink = [this, index](const pubsub_itc_fw::TopicRecordView& record) { on_live_record(index, record); };
    }
    ++subscriptions_made_;
    const std::string subscriber_id = fmt::format("drop_copy.{}.{}.{}", session.config.comp_id, resend ? "resend" : "live", subscriptions_made_);
    feed.channel = std::make_unique<pubsub_itc_fw::TopicSubscriberChannel>(*this, subscriber_id, config_.topic_name, after_record, std::move(sink));
    feed.paused_for_client = false;
    connect_to_service(publisher_service_name(kind, index, Publisher::Primary));
    if (config_.ha_enabled) {
        connect_to_service(publisher_service_name(kind, index, Publisher::Secondary));
    }
}

void DropCopyThread::stop_feed(Feed& feed) {
    for (const pubsub_itc_fw::ConnectionID& id : feed.connections) {
        disconnect(id, "the drop copy session no longer needs its subscription");
    }
    feed.connections.clear();
    feed.channel.reset();
    feed.paused_for_client = false;
    feed.close_after_page = false;
}

void DropCopyThread::pause_feed(Feed& feed) {
    for (const pubsub_itc_fw::ConnectionID& id : feed.connections) {
        pause_reading(id);
    }
}

void DropCopyThread::resume_feed(Feed& feed) {
    for (const pubsub_itc_fw::ConnectionID& id : feed.connections) {
        resume_reading(id);
    }
}

void DropCopyThread::on_live_record(size_t session_index, const pubsub_itc_fw::TopicRecordView& record) {
    Session& session = sessions_.at(session_index);
    if (!session.client.has_value() || record.pdu_id != pubsub_itc_fw_app::ExecutionReport::message_pdu_id) {
        return;
    }
    if (!record.has_sender_comp_id || record.sender_comp_id.empty()) {
        // Belongs to no member's session, so to no firm (docs/venue/drop_copy.md, section 5).
        ++records_with_no_comp_id_;
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Debug, "DropCopyThread: topic record {} names no comp id -- copied to no session ({} so far)",
                   record.seq_no, records_with_no_comp_id_);
        return;
    }
    if (!scope_.receives(session_index, record.sender_comp_id)) {
        return;
    }
    // Already sent before the service was started again.
    if (record.seq_no <= session.numbers.last_report_record()) {
        return;
    }
    static_cast<void>(send_copy(session, record, std::nullopt));
}

void DropCopyThread::on_resend_record(size_t session_index, const pubsub_itc_fw::TopicRecordView& record) {
    Session& session = sessions_.at(session_index);
    if (!session.resend.has_value() || !session.client.has_value()) {
        return;
    }
    Resend& resend = *session.resend;
    // A record wanted that the publisher did not send is gap-filled, so that the client is not left waiting for it.
    while (resend.next < resend.reports.size() && resend.reports[resend.next].record < record.seq_no) {
        const Resend::Report missing = resend.reports[resend.next];
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Error,
                   "DropCopyThread: drop copy session {}: topic record {}, sent on {}, did not come back from the publisher -- gap-filled",
                   session.config.comp_id, missing.record, missing.outbound);
        send_gap_fill(session, missing.outbound, missing.outbound + 1);
        ++resend.next;
    }
    if (resend.next >= resend.reports.size()) {
        finish_resend(session);
        return;
    }
    const Resend::Report wanted = resend.reports[resend.next];
    if (record.seq_no != wanted.record) {
        return;
    }
    static_cast<void>(send_copy(session, record, wanted.outbound));
    ++resend.next;
    const int32_t following = resend.next < resend.reports.size() ? resend.reports[resend.next].outbound : resend.end + 1;
    if (wanted.outbound + 1 < following) {
        send_gap_fill(session, wanted.outbound + 1, following);
    }
    if (resend.next >= resend.reports.size()) {
        finish_resend(session);
    }
}

void DropCopyThread::finish_resend(Session& session) {
    PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info, "DropCopyThread: drop copy session {} resend of {} to {} sent", session.config.comp_id,
               session.resend.has_value() ? session.resend->begin : 0, session.resend.has_value() ? session.resend->end : 0);
    session.resend.reset();
    // Closed by the caller once the page that finished the resend has been handled.
    session.resend_feed.close_after_page = true;
    if (!session.live.paused_for_client) {
        resume_feed(session.live);
    }
    if (session.deferred_test_request_id.has_value()) {
        FixMessage heartbeat;
        heartbeat.set(Tag::MsgType, MsgType::Heartbeat);
        heartbeat.set(Tag::TestReqID, *session.deferred_test_request_id);
        session.deferred_test_request_id.reset();
        static_cast<void>(send_session_message(session, heartbeat));
    }
}

bool DropCopyThread::find_feed(const pubsub_itc_fw::ConnectionID& id, Session*& session, Feed*& feed) {
    for (Session& candidate : sessions_) {
        for (Feed* candidate_feed : {&candidate.live, &candidate.resend_feed}) {
            if (std::find(candidate_feed->connections.begin(), candidate_feed->connections.end(), id) != candidate_feed->connections.end()) {
                session = &candidate;
                feed = candidate_feed;
                return true;
            }
        }
    }
    return false;
}

bool DropCopyThread::feed_service(std::string_view service_name, Session*& session, Feed*& feed) {
    for (Session& candidate : sessions_) {
        for (const Publisher publisher : {Publisher::Primary, Publisher::Secondary}) {
            if (service_name == publisher_service_name(FeedKind::Live, candidate.index, publisher)) {
                session = &candidate;
                feed = &candidate.live;
                return true;
            }
            if (service_name == publisher_service_name(FeedKind::Resend, candidate.index, publisher)) {
                session = &candidate;
                feed = &candidate.resend_feed;
                return true;
            }
        }
    }
    return false;
}

// --- authentication -----------------------------------------------------------------------------------------------

pubsub_itc_fw::ConnectionID DropCopyThread::authentication_connection() const {
    if (authentication_primary_.is_usable()) {
        return authentication_primary_.connection_id();
    }
    if (config_.ha_enabled && authentication_secondary_.is_usable()) {
        return authentication_secondary_.connection_id();
    }
    return pubsub_itc_fw::ConnectionID{};
}

void DropCopyThread::handle_authentication_challenge(const pubsub_itc_fw::EventMessage& message) {
    std::vector<uint8_t>& arena_buffer = decode_arena_buffer();
    pubsub_itc_fw::BumpAllocator arena(arena_buffer.data(), arena_buffer.size());
    pubsub_itc_fw_app::AuthenticationChallengeView view{};
    size_t consumed = 0;
    size_t arena_needed = 0;
    const bool decoded = pubsub_itc_fw_app::decode(view, message.payload(), static_cast<size_t>(message.payload_size()), consumed, arena, arena_needed);
    const pubsub_itc_fw::ConnectionID authentication = message.connection_id();
    if (!decoded) {
        release_pdu_payload(message);
        PUBSUB_LOG_STR(get_logger(), pubsub_itc_fw::FwLogLevel::Error, "DropCopyThread: an AuthenticationChallenge did not decode -- dropped");
        return;
    }
    const std::vector<uint8_t> server_nonce(view.server_nonce.data, view.server_nonce.data + view.server_nonce.size);
    const std::vector<uint8_t> salt(view.salt.data, view.salt.data + view.salt.size);
    const int32_t iterations = view.iterations;
    const int64_t request_id = view.request_id;
    release_pdu_payload(message);

    Client* client = nullptr;
    for (auto& [id, candidate] : clients_) {
        if (id.get_value() == request_id && candidate.authenticating) {
            client = &candidate;
        }
    }
    if (client == nullptr) {
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Warning, "DropCopyThread: AuthenticationChallenge for request {} matches no logon -- dropped",
                   request_id);
        return;
    }
    const fix_common::ScramClientProof derived =
        fix_common::compute_scram_client_proof(client->comp_id, client->password, client->client_nonce, server_nonce, salt.data(), salt.size(), iterations);
    std::fill(client->password.begin(), client->password.end(), '\0');
    client->password.clear();
    client->expected_server_signature = derived.expected_server_signature;

    pubsub_itc_fw_app::AuthenticationProof proof{};
    proof.request_id = request_id;
    proof.client_proof = pubsub_itc_fw_app::BytesView{derived.client_proof.data(), derived.client_proof.size()};
    send_pdu(authentication, pubsub_itc_fw_app::AuthenticationProof::message_pdu_id, 0, proof);
}

void DropCopyThread::handle_authentication_result(const pubsub_itc_fw::EventMessage& message) {
    std::vector<uint8_t>& arena_buffer = decode_arena_buffer();
    pubsub_itc_fw::BumpAllocator arena(arena_buffer.data(), arena_buffer.size());
    pubsub_itc_fw_app::AuthenticationResultView view{};
    size_t consumed = 0;
    size_t arena_needed = 0;
    const bool decoded = pubsub_itc_fw_app::decode(view, message.payload(), static_cast<size_t>(message.payload_size()), consumed, arena, arena_needed);
    if (!decoded) {
        release_pdu_payload(message);
        PUBSUB_LOG_STR(get_logger(), pubsub_itc_fw::FwLogLevel::Error, "DropCopyThread: an AuthenticationResult did not decode -- dropped");
        return;
    }
    const int64_t request_id = view.request_id;
    const bool granted = view.outcome == pubsub_itc_fw_app::AuthenticationOutcome::Granted;
    const int32_t outcome = static_cast<int32_t>(view.outcome);
    const std::vector<uint8_t> signature(view.server_signature.data, view.server_signature.data + view.server_signature.size);
    // Read before the payload is released: the list's names are views into it.
    const bool permitted_here = std::find(view.gateway_types.begin(), view.gateway_types.end(), std::string_view("drop_copy")) != view.gateway_types.end();
    release_pdu_payload(message);

    Client* client = nullptr;
    for (auto& [id, candidate] : clients_) {
        if (id.get_value() == request_id && candidate.authenticating) {
            client = &candidate;
        }
    }
    if (client == nullptr) {
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Warning, "DropCopyThread: AuthenticationResult for request {} matches no logon -- dropped",
                   request_id);
        return;
    }
    client->authenticating = false;
    if (!granted) {
        refuse_logon(*client, "Authentication failed", fmt::format("the authentication service refused it (outcome {})", outcome));
        return;
    }
    if (signature != client->expected_server_signature) {
        refuse_logon(*client, "Authentication service identity could not be verified", "the authentication service's signature is not the one expected");
        return;
    }
    // The comp id must be permitted to use the drop copy service: its gateway types, held in the database, must include
    // "drop_copy". Checked after the signature, because only then can the list be trusted.
    if (!permitted_here) {
        refuse_logon(*client, "Comp id not permitted to use the drop copy service", "its gateway types do not include \"drop_copy\"");
        return;
    }
    Session* session = session_of_client(*client);
    if (session == nullptr || session->client.has_value()) {
        refuse_logon(*client, "This drop copy session is already logged on", "the session logged on on another connection meanwhile");
        return;
    }
    complete_logon(*client, *session);
}

void DropCopyThread::send_authentication_heartbeat(const pubsub_itc_fw::ConnectionID& connection_id) {
    pubsub_itc_fw_app::AuthenticationHeartbeat heartbeat{};
    heartbeat.heartbeat_number = ++authentication_heartbeats_sent_;
    send_pdu(connection_id, pubsub_itc_fw_app::AuthenticationHeartbeat::message_pdu_id, 0, heartbeat);
}

void DropCopyThread::on_authentication_heartbeat_timer() {
    const auto now = Clock::now();
    for (auto* link : {&authentication_primary_, &authentication_secondary_}) {
        const pubsub_itc_fw::ConnectionID connection_id = link->connection_id();
        const fix_common::AuthenticationServiceLink::HeartbeatAction action = link->on_heartbeat_timer(now);
        if (action == fix_common::AuthenticationServiceLink::HeartbeatAction::SendHeartbeat) {
            send_authentication_heartbeat(connection_id);
        } else if (action == fix_common::AuthenticationServiceLink::HeartbeatAction::CloseAsSilent) {
            PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Warning,
                       "DropCopyThread: the {} authentication service has not answered on connection {} -- closing it and connecting again",
                       link == &authentication_primary_ ? "primary" : "secondary", connection_id.get_value());
            close_and_reconnect(connection_id);
        }
    }
}

// --- timers -------------------------------------------------------------------------------------------------------

void DropCopyThread::on_session_timer() {
    const auto now = Clock::now();
    for (auto& [id, client] : clients_) {
        if (client.closing || client.logged_on) {
            continue;
        }
        if (!client.logon_received && now - client.connected_at > config_.logon_timeout) {
            PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info, "DropCopyThread: connection {} sent no Logon within {}s -- disconnecting", id.get_value(),
                       config_.logon_timeout.count());
            client.closing = true;
            disconnect(id, "no Logon");
        } else if (client.authenticating && now - client.authentication_started > config_.scram_auth_timeout) {
            refuse_logon(client, "Authentication service timeout", "the authentication service did not answer in time");
        }
    }
    for (Session& session : sessions_) {
        if (!session.client.has_value()) {
            continue;
        }
        const auto interval = std::chrono::seconds{session.heartbeat_interval_seconds};
        // No new number is used while a resend is answered.
        if (session.resend.has_value()) {
            continue;
        }
        if (now - session.last_sent >= interval) {
            FixMessage heartbeat;
            heartbeat.set(Tag::MsgType, MsgType::Heartbeat);
            if (!send_session_message(session, heartbeat)) {
                return;
            }
        }
        if (now - session.last_received >= interval + interval / 5) {
            if (!session.test_request_outstanding) {
                FixMessage test_request;
                test_request.set(Tag::MsgType, MsgType::TestRequest);
                test_request.set(Tag::TestReqID, fmt::format("DROPCOPY-{}", session.numbers.next_outbound()));
                session.test_request_outstanding = true;
                session.test_request_sent = now;
                if (!send_session_message(session, test_request)) {
                    return;
                }
            } else if (now - session.test_request_sent >= interval) {
                const std::string text = "No answer to a TestRequest";
                FixMessage logout;
                logout.set(Tag::MsgType, MsgType::Logout);
                logout.set(Tag::Text, text);
                static_cast<void>(send_session_message(session, logout));
                end_session(session, text);
            }
        }
    }
}

void DropCopyThread::stop_for_a_file_that_cannot_be_written(const Session& session) {
    PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Critical,
               "DropCopyThread: the file of numbers of drop copy session {}, {}, cannot be written -- the service stops, because it can no longer say "
               "which number each message took",
               session.config.comp_id, session.numbers.path());
    shutdown("the file of numbers of a drop copy session cannot be written");
}

} // namespaces

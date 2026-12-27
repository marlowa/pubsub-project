// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include "DropCopyThread.hpp"
#include "CancelRejection.hpp"
#include "DropCopyConfiguration.hpp"
#include "DropCopyScope.hpp"
#include "ScramClientProof.hpp"
#include "SessionNumbers.hpp"

#include <openssl/rand.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <cstdint>
#include <cstring>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <fmt/format.h>

#include <FixErEncoder.hpp>
#include <FixMessage.hpp>
#include <FixParser.hpp>
#include <FixSessionLayer.hpp>
#include <InboundByteCursor.hpp>
#include <ResendSummary.hpp>
#include <authentication.hpp>
#include <fix_codec/FixMessageReader.hpp>
#include <fix_codec/FixReject.hpp>
#include <fix_codec/fix_dictionary.hpp>
#include <fix_orders.hpp>
#include <pubsub_itc_fw/AllocatorConfiguration.hpp>
#include <pubsub_itc_fw/ApplicationThread.hpp>
#include <pubsub_itc_fw/ApplicationThreadConfiguration.hpp>
#include <pubsub_itc_fw/BumpAllocator.hpp>
#include <pubsub_itc_fw/ConnectionID.hpp>
#include <pubsub_itc_fw/DeadlineID.hpp>
#include <pubsub_itc_fw/EventMessage.hpp>
#include <pubsub_itc_fw/FwLogLevel.hpp>
#include <pubsub_itc_fw/LoggingMacros.hpp>
#include <pubsub_itc_fw/QueueConfiguration.hpp>
#include <pubsub_itc_fw/QuillLogger.hpp>
#include <pubsub_itc_fw/Reactor.hpp>
#include <pubsub_itc_fw/ReactorControlCommand.hpp>
#include <pubsub_itc_fw/TechnicalEventsSubscription.hpp>
#include <pubsub_itc_fw/ThreadID.hpp>
#include <pubsub_itc_fw/TimerType.hpp>
#include <topics.hpp>

#include <InboundSequence.hpp>

namespace drop_copy_gateway {

namespace {

using fix_session::FixMessage;
using fix_session::FixSessionLayer;
using fix_session::ParsedFixMessage;
namespace MsgType = fix_codec::msg_type;
namespace Tag = fix_codec::tag;

// How often the timeouts of authentication are looked at.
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
    , authentication_secondary_(config.authentication_heartbeat_interval)
    , technical_events_(*this, fmt::format("drop_copy_gateway_{}", config.listen_port), std::string(pubsub_itc_fw::TechnicalEventsSubscription::topic_name), 0,
                        [this](const pubsub_itc_fw::TopicRecordView& record) { on_technical_event(record); }) {
    sessions_.resize(config.sessions.size());
    for (size_t index = 0; index < config.sessions.size(); ++index) {
        sessions_[index].config = config.sessions[index];
        sessions_[index].index = index;
        sessions_[index].numbers = std::move(numbers.at(index));
        sessions_[index].falling_behind = FallingBehind(config.falling_behind_limit_records);
    }
    report_buffer_.resize(fix_session::execution_report_initial_buffer_size);
    report_arena_.resize(report_arena_size);
    session_layer_settings_.log_name = "DropCopyThread";
    session_layer_settings_.logon_timeout = config.logon_timeout;
    session_layer_settings_.resend_request_retry_interval = std::chrono::seconds{5};
    session_layer_settings_.resend_requests_most = 3;
}

// --- the framework's events ---------------------------------------------------------------------------------------

void DropCopyThread::on_app_ready_event() {
    connect_to_service(authentication_service_primary);
    if (config_.ha_enabled) {
        connect_to_service(authentication_service_secondary);
    }
    for (const std::string& service : config_.technical_events.publisher_services()) {
        connect_to_service(service);
    }
    session_deadlines_.create_timer(*this);
    session_timer_id_ = create_timer(pubsub_itc_fw::TimerType(pubsub_itc_fw::TimerType::Recurring));
    start_timer(session_timer_id_, session_timer_interval);
    authentication_heartbeat_timer_id_ = create_timer(pubsub_itc_fw::TimerType(pubsub_itc_fw::TimerType::Recurring));
    start_timer(authentication_heartbeat_timer_id_, config_.authentication_heartbeat_interval);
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
    if (service == pubsub_itc_fw::TechnicalEventsSubscription::primary_service || service == pubsub_itc_fw::TechnicalEventsSubscription::secondary_service) {
        technical_events_connections_.push_back(id);
        technical_events_.on_connected(id);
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

    // A drop copy client. Its session layer starts the logon timeout.
    Client client;
    client.connection_id = id;
    client.layer = std::make_unique<FixSessionLayer>(id, session_layer_links_, serialiser_, get_logger(), session_layer_settings_);
    client.parser = std::make_unique<fix_session::FixParser>(
        get_logger(), [this, id](const ParsedFixMessage& message, const fix_codec::FixMessageReader&) { on_client_message(id, message); },
        [this, id](const ParsedFixMessage& message, const fix_codec::FixReject& reject) {
            // Placed against the number expected, then answered with a session-level Reject, or, before the session is
            // open, by closing the connection.
            Client* rejected_by = find_client(id);
            if (rejected_by != nullptr && !rejected_by->closing) {
                rejected_by->layer->on_rejected_message(message, reject);
            }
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
    if (is_technical_events_connection(id)) {
        technical_events_connections_.erase(std::remove(technical_events_connections_.begin(), technical_events_connections_.end(), id),
                                            technical_events_connections_.end());
        return;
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
    if (is_technical_events_connection(id)) {
        on_technical_events_message(message);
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
            if (feed == &session->live) {
                // Every record the publisher held when it accepted the subscription was published before the logon.
                session->published_before_logon.note_subscribed(view.newest_seq_no);
            }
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
        return;
    }
    if (id == authentication_heartbeat_timer_id_) {
        on_authentication_heartbeat_timer();
        return;
    }
    // A logon timeout, the wait for an answer to a ResendRequest, or the liveness check, of one client's session layer.
    static_cast<void>(session_deadlines_.on_timer(id, [this](pubsub_itc_fw::DeadlineID deadline, int64_t connection) {
        Client* client = find_client(pubsub_itc_fw::ConnectionID{static_cast<int>(connection)});
        if (client != nullptr) {
            static_cast<void>(client->layer->on_deadline(deadline));
        }
    }));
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

DropCopyThread::Session* DropCopyThread::session_on(const pubsub_itc_fw::ConnectionID& id) {
    for (Session& session : sessions_) {
        if (session.client.has_value() && *session.client == id) {
            return &session;
        }
    }
    return nullptr;
}

FixSessionLayer* DropCopyThread::layer_of(const Session& session) {
    if (!session.client.has_value()) {
        return nullptr;
    }
    Client* client = find_client(*session.client);
    return client == nullptr ? nullptr : client->layer.get();
}

void DropCopyThread::on_client_message(const pubsub_itc_fw::ConnectionID& id, const ParsedFixMessage& message) {
    Client* client = find_client(id);
    if (client == nullptr || client->closing) {
        return;
    }
    PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Debug, "DropCopyThread: connection {} FIX IN: MsgType={} MsgSeqNum={}", id.get_value(),
               message.msg_type(), message.get(Tag::MsgSeqNum));
    switch (client->layer->on_message(message)) {
        case FixSessionLayer::Disposition::Handled:
            return;
        case FixSessionLayer::Disposition::LogonReceived:
            handle_logon(*client, message);
            return;
        case FixSessionLayer::Disposition::ForProgram:
            refuse_application_message(*client, message);
            return;
    }
}
void DropCopyThread::handle_logon(Client& client, const ParsedFixMessage& message) {
    // The session layer has read the Logon's numbering fields; the password is the program's.
    const std::string_view password = message.get(Tag::Password);
    client.password.assign(password.data(), password.size());
    const std::string& comp_id = client.layer->comp_id();

    PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info, "DropCopyThread: connection {} Logon from SenderCompID='{}'{}", client.connection_id.get_value(),
               comp_id, client.layer->reset_requested() ? " asking for both directions' numbers to start again at 1" : "");

    const auto configured = std::find_if(sessions_.begin(), sessions_.end(), [&](const Session& session) { return session.config.comp_id == comp_id; });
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
    std::array<uint8_t, scram_client_nonce_size> nonce{};
    if (RAND_bytes(nonce.data(), static_cast<int>(nonce.size())) != 1) {
        refuse_logon(client, "Logon could not be processed", "a client nonce could not be generated");
        return;
    }
    client.client_nonce.assign(nonce.begin(), nonce.end());
    client.authenticating = true;
    client.authentication_started = Clock::now();

    pubsub_itc_fw_app::AuthenticationRequest request{};
    request.request_id = static_cast<int64_t>(client.connection_id.get_value());
    request.comp_id = comp_id;
    request.client_nonce = pubsub_itc_fw_app::BytesView{client.client_nonce.data(), client.client_nonce.size()};
    send_pdu(authentication, pubsub_itc_fw_app::AuthenticationRequest::message_pdu_id, 0, request);
}

void DropCopyThread::complete_logon(Client& client, Session& session) {
    // A Logon asking for both directions' numbers to start again at 1 is written to the file first, so that the
    // numbers the session layer is given, and every one it uses from here, belong to the new series.
    if (client.layer->reset_requested() && !session.numbers.note_reset()) {
        stop_for_a_file_that_cannot_be_written(session);
        return;
    }
    session.client = client.connection_id;
    // The session layer judges the Logon's own number against the one expected (docs/fix/inbound_sequence_checking.md),
    // and either sends the Logon reply, then asks for any messages missing, or ends the session for a number too low.
    client.layer->open(session.numbers.next_outbound(), session.numbers.expected_inbound());
}

void DropCopyThread::refuse_application_message(Client& client, const ParsedFixMessage& message) {
    const std::string_view type = message.msg_type();
    PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info,
               "DropCopyThread: drop copy session {} sent MsgType={} -- refused, as a drop copy session sends only session messages", client.layer->comp_id(),
               type);
    FixMessage reject;
    reject.set(Tag::MsgType, MsgType::BusinessMessageReject);
    reject.set(Tag::RefSeqNum, fix_session::inbound_seq_num_of(message));
    reject.set(Tag::RefMsgType, type);
    reject.set(Tag::BusinessRejectReason, 3); // unsupported message type
    reject.set(Tag::Text, std::string("A drop copy session sends only session messages"));
    static_cast<void>(client.layer->send(reject));
}
void DropCopyThread::detach_session(Session& session, const std::string& reason) {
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
    PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info, "DropCopyThread: connection {} Logon from '{}' refused: {}", client.connection_id.get_value(),
               client.layer->comp_id(), reason);
    std::fill(client.password.begin(), client.password.end(), '\0');
    client.password.clear();
    client.authenticating = false;
    // A Logout carrying the text, then the connection is closed.
    client.layer->refuse_logon(text, reason);
}
void DropCopyThread::disconnect(const pubsub_itc_fw::ConnectionID& id, const std::string& reason) {
    PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Debug, "DropCopyThread: closing connection {}: {}", id.get_value(), reason);
    pubsub_itc_fw::ReactorControlCommand command(pubsub_itc_fw::ReactorControlCommand::CommandTag::Disconnect);
    command.connection_id_ = id;
    get_reactor().enqueue_control_command(command);
}

void DropCopyThread::on_client_lost(const pubsub_itc_fw::ConnectionID& id, const std::string& reason) {
    Session* session = session_on(id);
    if (session != nullptr) {
        detach_session(*session, fmt::format("disconnected ({})", reason));
    }
    Client* client = find_client(id);
    if (client != nullptr) {
        client->layer->remove_deadlines();
    }
    clients_.erase(id);
    PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info, "DropCopyThread: drop copy client connection {} closed: {}", id.get_value(), reason);
}
// --- sending to a client ------------------------------------------------------------------------------------------

bool DropCopyThread::send_copy(Session& session, FixSessionLayer& layer, const pubsub_itc_fw::TopicRecordView& record, CopyKind kind) {
    const std::string_view wire = encode_copy(session, record, layer.next_outbound(), kind);
    if (wire.empty()) {
        return false;
    }
    // The record goes with it, so that the number it takes is written to the file as one that carried this record.
    return layer.send_encoded(wire, record.seq_no);
}

bool DropCopyThread::send_copy_again(Session& session, FixSessionLayer& layer, const pubsub_itc_fw::TopicRecordView& record, int32_t seq_num) {
    const std::string_view wire = encode_copy(session, record, seq_num, CopyKind::SentAgain);
    if (wire.empty()) {
        return false;
    }
    layer.send_resent(wire);
    return true;
}

std::string_view DropCopyThread::encode_copy(const Session& session, const pubsub_itc_fw::TopicRecordView& record, int32_t seq_num, CopyKind kind) {
    const bool poss_dup = kind == CopyKind::SentAgain;
    // Marked PossResend if the report itself was sent again by the venue, or if the other instance may have copied it.
    const bool poss_resend = record.poss_resend || kind == CopyKind::PossiblySentBefore;
    pubsub_itc_fw::BumpAllocator arena(report_arena_.data(), report_arena_.size());
    pubsub_itc_fw_app::ExecutionReportView view{};
    size_t consumed = 0;
    size_t arena_needed = 0;
    if (!pubsub_itc_fw_app::decode(view, record.payload.data, record.payload.size, consumed, arena, arena_needed)) {
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Error, "DropCopyThread: topic record {} is not an execution report that decodes -- not copied",
                   record.seq_no);
        return {};
    }
    const bool cancel_rejection = fix_common::is_cancel_rejection(view);
    const auto encode = [&]() {
        return cancel_rejection ? fix_session::encode_order_cancel_reject(view, config_.sender_comp_id, session.config.comp_id, seq_num, *config_.wall_clock,
                                                                          report_buffer_.data(), report_buffer_.size(), poss_dup, record.wall_time_ns,
                                                                          poss_resend, record.sender_comp_id)
                                : fix_session::encode_execution_report(view, config_.sender_comp_id, session.config.comp_id, seq_num, *config_.wall_clock,
                                                                       report_buffer_.data(), report_buffer_.size(), poss_dup, record.wall_time_ns, poss_resend,
                                                                       record.sender_comp_id);
    };
    std::string_view wire = encode();
    while (wire.empty() && report_buffer_.size() < fix_session::max_execution_report_buffer_size) {
        report_buffer_.resize(report_buffer_.size() * 2);
        wire = encode();
    }
    if (wire.empty()) {
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Error, "DropCopyThread: topic record {} is too large to encode -- not copied", record.seq_no);
    }
    return wire;
}

void DropCopyThread::send_wire(const pubsub_itc_fw::ConnectionID& id, std::string_view wire) {
    if (wire.empty()) {
        return;
    }
    PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Debug, "DropCopyThread: connection {} FIX OUT: {}", id.get_value(), readable(wire));
    send_raw(id, wire.data(), static_cast<uint32_t>(wire.size()));
    Session* session = session_on(id);
    if (session != nullptr) {
        ++session->messages_sent;
    }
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
    const std::string subscriber_id = fmt::format("drop_copy_gateway.{}.{}.{}", session.config.comp_id, resend ? "resend" : "live", subscriptions_made_);
    feed.channel = std::make_unique<pubsub_itc_fw::TopicSubscriberChannel>(*this, subscriber_id, config_.topic_name, after_record, std::move(sink));
    feed.paused_for_client = false;
    if (!resend) {
        // A live subscription starts only when the client logs on.
        session.published_before_logon.start();
    }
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
    FixSessionLayer* layer = layer_of(session);
    if (layer == nullptr || !layer->is_open()) {
        return;
    }
    const bool before_logon = session.published_before_logon.published_before_logon(record.seq_no);
    static_cast<void>(send_copy(session, *layer, record, before_logon ? CopyKind::PossiblySentBefore : CopyKind::New));
}

void DropCopyThread::on_resend_record(size_t session_index, const pubsub_itc_fw::TopicRecordView& record) {
    Session& session = sessions_.at(session_index);
    FixSessionLayer* layer = layer_of(session);
    if (!session.resend.has_value() || layer == nullptr || !layer->resending()) {
        return;
    }
    Resend& resend = *session.resend;
    // A record wanted that the publisher did not send is passed over; the session layer gap-fills its number when it
    // places the next report, or when the resend ends, so that the client is not left waiting for it.
    while (resend.next < resend.reports.size() && resend.reports[resend.next].record < record.seq_no) {
        const Resend::Report missing = resend.reports[resend.next];
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Error,
                   "DropCopyThread: drop copy session {}: topic record {}, sent on {}, did not come back from the publisher -- gap-filled",
                   session.config.comp_id, missing.record, missing.outbound);
        ++resend.next;
    }
    if (resend.next >= resend.reports.size()) {
        layer->finish_resend(resend.sent_again);
        return;
    }
    const Resend::Report wanted = resend.reports[resend.next];
    if (record.seq_no != wanted.record) {
        return;
    }
    ++resend.next;
    // The report goes back on the number it first took; the numbers before it that carried no report are gap-filled.
    const std::optional<int32_t> seq_num = layer->next_resend_number(wanted.outbound);
    if (seq_num.has_value() && send_copy_again(session, *layer, record, *seq_num)) {
        ++resend.sent_again;
    }
    if (resend.next >= resend.reports.size()) {
        // Gap-fills whatever follows the last report, sends what was held during the resend, and calls end_resend.
        layer->finish_resend(resend.sent_again);
    }
}

void DropCopyThread::start_resend(Session& session, FixSessionLayer& layer) {
    Resend resend;
    for (int32_t outbound = layer.resend_position(); outbound <= layer.resend_end(); ++outbound) {
        const int64_t record = session.numbers.record_of_outbound(outbound);
        if (record > 0) {
            resend.reports.push_back(Resend::Report{outbound, record});
        }
    }
    PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info,
               "DropCopyThread: drop copy session {} asked for {} to {}: {} report(s) to send again, the rest gap-filled", session.config.comp_id,
               layer.resend_position(), layer.resend_end(), resend.reports.size());
    if (resend.reports.empty()) {
        // Nothing to read: the whole range is gap-filled.
        layer.finish_resend(0);
        return;
    }
    const int64_t first_record = resend.reports.front().record;
    session.resend = std::move(resend);
    // No new number is used while the resend is answered.
    pause_feed(session.live);
    start_feed(session, FeedKind::Resend, first_record - 1);
}
void DropCopyThread::end_resend(Session& session) {
    PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info, "DropCopyThread: drop copy session {} resend sent ({} report(s) sent again)",
               session.config.comp_id, session.resend.has_value() ? session.resend->sent_again : 0);
    session.resend.reset();
    // Closed by the caller once the page that finished the resend has been handled.
    if (session.resend_feed.channel != nullptr) {
        session.resend_feed.close_after_page = true;
    }
    if (!session.live.paused_for_client) {
        resume_feed(session.live);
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

// --- the end of the trading day -------------------------------------------------------------------------------------

bool DropCopyThread::is_technical_events_connection(const pubsub_itc_fw::ConnectionID& id) const {
    return std::find(technical_events_connections_.begin(), technical_events_connections_.end(), id) != technical_events_connections_.end();
}

void DropCopyThread::on_technical_events_message(const pubsub_itc_fw::EventMessage& message) {
    std::vector<uint8_t>& arena_buffer = decode_arena_buffer();
    pubsub_itc_fw::BumpAllocator arena(arena_buffer.data(), arena_buffer.capacity());
    if (message.pdu_id() == pubsub_itc_fw::TopicSubscribeAck::message_pdu_id) {
        pubsub_itc_fw::TopicSubscribeAckView view{};
        size_t consumed = 0;
        size_t arena_needed = 0;
        if (pubsub_itc_fw::decode(view, message.payload(), static_cast<size_t>(message.payload_size()), consumed, arena, arena_needed)) {
            technical_events_.on_subscribe_ack_from(message.connection_id(), view);
            PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info, "DropCopyThread: subscribed to the technical_events topic on '{}', which leads",
                       message.connection_id().service_name());
        }
    } else if (message.pdu_id() == pubsub_itc_fw::TopicPage::message_pdu_id) {
        technical_events_.on_page_from(message.connection_id(), message.payload(), static_cast<size_t>(message.payload_size()), arena);
    }
}

void DropCopyThread::on_technical_event(const pubsub_itc_fw::TopicRecordView& record) {
    if (end_of_day_seen_ ||
        !pubsub_itc_fw::TechnicalEventsSubscription::is_end_of_day_end(record.pdu_id, record.payload.data, record.payload.size, config_.trading_day)) {
        return;
    }
    end_of_day_seen_ = true;
    pubsub_itc_fw::TechnicalEventsSubscription::record_the_end(config_.last_state_file, config_.trading_day);
    // Each client is told why its connection is about to end. The connections close when the service stops, once the
    // Logouts are written.
    const std::string text = fmt::format("The trading day {} has ended", config_.trading_day);
    int32_t clients_logged_out = 0;
    for (auto& [connection_id, client] : clients_) {
        if (client.layer != nullptr && client.layer->is_open()) {
            client.layer->end(text, "the end of the trading day");
            ++clients_logged_out;
        }
    }
    PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info,
               "DropCopyThread: the end-of-day end of trading day {} at seq={} arrived on the technical_events topic -- {} client(s) sent Logout (35=5) "
               "saying the trading day has ended; stopping for the end of day",
               config_.trading_day, record.seq_no, clients_logged_out);
    stop_for_end_of_day(fmt::format("the end-of-day end of trading day {} at seq={}, from the technical_events topic", config_.trading_day, record.seq_no));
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
    const fix_common::ScramClientProof derived = fix_common::compute_scram_client_proof(client->layer->comp_id(), client->password, client->client_nonce,
                                                                                        server_nonce, salt.data(), salt.size(), iterations);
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
    const auto outcome = static_cast<int32_t>(view.outcome);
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
    // Heartbeats, test requests and the logon timeout are the session layer's; what is left is the wait for the
    // authentication service.
    const auto now = Clock::now();
    for (auto& entry : clients_) {
        Client& client = entry.second;
        if (!client.closing && client.authenticating && now - client.authentication_started > config_.scram_auth_timeout) {
            refuse_logon(client, "Authentication service timeout", "the authentication service did not answer in time");
        }
    }
}

void DropCopyThread::SessionLayerLinks::send_bytes(FixSessionLayer& session, std::string_view wire) {
    owner_.send_wire(session.connection_id(), wire);
}

void DropCopyThread::SessionLayerLinks::close_connection(FixSessionLayer& session, const std::string& reason) {
    const pubsub_itc_fw::ConnectionID id = session.connection_id();
    Client* client = owner_.find_client(id);
    if (client != nullptr) {
        client->closing = true;
    }
    // At once, not when the connection is reported lost: a session whose client is going sends nothing more, and its
    // subscription must not move past records that were never sent.
    Session* attached = owner_.session_on(id);
    if (attached != nullptr) {
        owner_.detach_session(*attached, reason);
    }
    owner_.disconnect(id, reason);
}

pubsub_itc_fw::DeadlineID DropCopyThread::SessionLayerLinks::add_session_deadline(fix_session::FixSessionLayer& session, std::chrono::milliseconds delay) {
    return owner_.session_deadlines_.add(delay, session.connection_id().get_value());
}

void DropCopyThread::SessionLayerLinks::remove_session_deadline(pubsub_itc_fw::DeadlineID deadline) {
    owner_.session_deadlines_.remove(deadline);
}

int64_t DropCopyThread::SessionLayerLinks::wall_clock_now_ns() {
    return owner_.config_.wall_clock->now_ns();
}

bool DropCopyThread::SessionLayerLinks::note_outbound_used(FixSessionLayer& session, int32_t seq_num, int64_t record) {
    // A Logout refusing a Logon belongs to no session's numbering, so nothing is written for it.
    Session* attached = owner_.session_on(session.connection_id());
    if (attached == nullptr) {
        return true;
    }
    if (seq_num != attached->numbers.next_outbound()) {
        PUBSUB_LOG(owner_.get_logger(), pubsub_itc_fw::FwLogLevel::Error,
                   "DropCopyThread: drop copy session {} is sending on {}, and its file of numbers says {} is next -- written as the file says",
                   attached->config.comp_id, seq_num, attached->numbers.next_outbound());
    }
    // Written before the message is sent, so that the file never says less than the client has been sent.
    if (!attached->numbers.note_sent(record)) {
        owner_.stop_for_a_file_that_cannot_be_written(*attached);
        return false;
    }
    return true;
}

bool DropCopyThread::SessionLayerLinks::note_expected_inbound(FixSessionLayer& session, int32_t expected) {
    Session* attached = owner_.session_on(session.connection_id());
    if (attached == nullptr) {
        return true;
    }
    if (!attached->numbers.note_expected_inbound(expected)) {
        owner_.stop_for_a_file_that_cannot_be_written(*attached);
        return false;
    }
    return true;
}

bool DropCopyThread::SessionLayerLinks::can_send_again(FixSessionLayer& session, int32_t seq_num) {
    const Session* attached = owner_.session_on(session.connection_id());
    return attached != nullptr && attached->numbers.record_of_outbound(seq_num) > 0;
}

void DropCopyThread::SessionLayerLinks::fetch_for_resend(FixSessionLayer& session, int32_t /*begin_seq_no*/, int32_t /*end_seq_no*/) {
    // The range to send again is the session layer's, already fitted to what has been sent.
    Session* attached = owner_.session_on(session.connection_id());
    if (attached != nullptr) {
        owner_.start_resend(*attached, session);
    }
}

void DropCopyThread::SessionLayerLinks::on_session_open(FixSessionLayer& session) {
    Session* attached = owner_.session_on(session.connection_id());
    if (attached == nullptr) {
        return;
    }
    PUBSUB_LOG(owner_.get_logger(), pubsub_itc_fw::FwLogLevel::Info,
               "DropCopyThread: drop copy session {} logged on, on connection {} -- sending the reports after topic record {}, from outbound number {}",
               attached->config.comp_id, session.connection_id().get_value(), attached->numbers.position(), attached->numbers.next_outbound());
    owner_.start_feed(*attached, FeedKind::Live, attached->numbers.position());
}

void DropCopyThread::SessionLayerLinks::on_resend_ended(FixSessionLayer& session, const fix_session::ResendSummary& /*summary*/) {
    Session* attached = owner_.session_on(session.connection_id());
    if (attached != nullptr) {
        owner_.end_resend(*attached);
    }
}

void DropCopyThread::SessionLayerLinks::on_inbound_gap_changed(FixSessionLayer& /*session*/) {}

void DropCopyThread::SessionLayerLinks::on_gap_fill_sent(FixSessionLayer& /*session*/) {}

void DropCopyThread::stop_for_a_file_that_cannot_be_written(const Session& session) {
    PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Critical,
               "DropCopyThread: the file of numbers of drop copy session {}, {}, cannot be written -- the service stops, because it can no longer say "
               "which number each message took",
               session.config.comp_id, session.numbers.path());
    shutdown("the file of numbers of a drop copy session cannot be written");
}

} // namespaces

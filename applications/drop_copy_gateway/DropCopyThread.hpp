#pragma once

// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <pubsub_itc_fw/ApplicationThread.hpp>
#include <pubsub_itc_fw/ConnectionID.hpp>
#include <pubsub_itc_fw/DeadlineID.hpp>
#include <pubsub_itc_fw/DeadlineTable.hpp>
#include <pubsub_itc_fw/EventMessage.hpp>
#include <pubsub_itc_fw/GaugeHandle.hpp>
#include <pubsub_itc_fw/QuillLogger.hpp>
#include <pubsub_itc_fw/Reactor.hpp>
#include <pubsub_itc_fw/TimerID.hpp>
#include <pubsub_itc_fw/TopicSubscriberChannel.hpp>

#include <topics.hpp>

// The application's copy of the messages, after topics.hpp, as in the other programs that read both.
#include <authentication.hpp>
#include <fix_orders.hpp>

#include <FixErEncoder.hpp>
#include <FixMessage.hpp>
#include <FixParser.hpp>
#include <FixSerialiser.hpp>
#include <FixSessionLayer.hpp>
#include <InboundByteCursor.hpp>
#include <ResendSummary.hpp>
#include <SessionLayerOwnerInterface.hpp>
#include <SessionLayerSettings.hpp>

#include "AuthenticationServiceLink.hpp"
#include "DropCopyConfiguration.hpp"
#include "DropCopyScope.hpp"
#include "FallingBehind.hpp"
#include "ReportsPublishedBeforeLogon.hpp"
#include "SessionNumbers.hpp"

namespace drop_copy_gateway {

/**
 * @brief The drop copy service's one thread: it accepts the drop copy clients' FIX sessions, authenticates them, and
 *        sends each a copy of the execution reports of the comp ids in its scope, read from the matching engine
 *        publishers' execution_reports topic (docs/venue/drop_copy.md).
 *
 * **Each session reads the topic for itself.** While its client is logged on, a session has its own subscription to
 * the topic, on a connection of its own to each publisher of the pair, starting after the last record it has looked at.
 * The publisher that leads sends pages; the other answers TopicNotLeader and waits, as for any subscriber. After the
 * thread has sent the client the reports of a page, it stops reading that subscription's connections until the client's
 * connection can take more, so a session never has more than about a page waiting in this process, and a client that
 * reads slowly slows only its own subscription. The publisher keeps a slow subscriber's place as a position in its WAL,
 * not as messages in memory. While the client is not logged on, the session has no subscription: it is sent what it
 * missed when it logs on again.
 *
 * Each session's connections to the publishers are made to services of their own, named for the session, because the
 * reactor keeps one connection, and connects it again after a loss, for each service name. The process registers them
 * all at startup (publisher_service_name()).
 *
 * Each subscription is a pubsub_itc_fw::TopicSubscriberChannel that this thread drives itself. The thread does not
 * derive from pubsub_itc_fw::TopicSubscriberThread, because that class holds one subscription for the whole thread, at
 * one position fixed when the thread is made, and here each session needs its own, starting at its own position and
 * started and stopped as its client logs on and off (docs/pubsub/pubsub.md, "Subscribing at several positions in one
 * thread").
 *
 * **The FIX session layer** -- the logon, the checks of each number the client sends, the answers to its heartbeats,
 * test requests, logouts and resend requests, and the numbering of what is sent -- is the class the FIX gateway uses
 * too, fix_session::FixSessionLayer, one for each client connection (docs/fix/session_layer.md). The thread answers
 * the class's questions through SessionLayerLinks.
 *
 * **A resend request is answered from a second subscription**, from the first record wanted, which is closed when the
 * range has been sent. Each report is sent again on the outbound number it first took, marked PossDupFlag (43) = Y, and
 * the session layer covers every number in the range that carried no report with a gap fill. While a resend is
 * answered, the session's other subscription is not read and the session layer holds every other message, so that no
 * new number is used before the resend is done.
 *
 * **What the session's numbers are** is kept in its file of numbers (SessionNumbers), written before each message is
 * sent.
 */
class DropCopyThread : public pubsub_itc_fw::ApplicationThread, public pubsub_itc_fw::TopicSubscriberChannelHost {
  public:
    /// A session's two subscriptions: the ordinary one, and the one opened to answer a resend request.
    enum class FeedKind : uint8_t { Live, Resend };
    /// The publisher of the pair a connection goes to.
    enum class Publisher : uint8_t { Primary, Secondary };

    /// The service a session's subscription of @p kind connects to @p publisher on.
    [[nodiscard]] static std::string publisher_service_name(FeedKind kind, size_t session_index, Publisher publisher) {
        return std::string(kind == FeedKind::Live ? "drop_copy_live_" : "drop_copy_resend_") + std::to_string(session_index) +
               (publisher == Publisher::Secondary ? "_secondary" : "_primary");
    }
    static constexpr const char* authentication_service_primary = "authentication_service_primary";
    static constexpr const char* authentication_service_secondary = "authentication_service_secondary";

    /**
     * @param[in] numbers One file of numbers for each session, in the order the configuration lists the sessions, each
     *                    already opened.
     */
    DropCopyThread(ConstructorToken token, pubsub_itc_fw::QuillLogger& logger, pubsub_itc_fw::Reactor& reactor, const DropCopyConfiguration& config,
                   DropCopyScope scope, std::vector<SessionNumbers> numbers);

    void topic_send_subscribe_request(pubsub_itc_fw::ConnectionID connection_id, const pubsub_itc_fw::TopicSubscribeRequest& request) override;
    void topic_send_ack(pubsub_itc_fw::ConnectionID connection_id, const pubsub_itc_fw::TopicAck& ack) override;

  protected:
    void on_app_ready_event() override;
    void on_connection_established(pubsub_itc_fw::ConnectionID id) override;
    void on_connection_lost(const pubsub_itc_fw::ConnectionID& id, const std::string& reason) override;
    void on_connection_writable(pubsub_itc_fw::ConnectionID id) override;
    void on_raw_socket_message(const pubsub_itc_fw::EventMessage& message) override;
    void on_framework_pdu_message(const pubsub_itc_fw::EventMessage& message) override;
    void on_timer_event(pubsub_itc_fw::TimerID id) override;
    void on_itc_message(const pubsub_itc_fw::EventMessage& message) override;

  private:
    using Clock = std::chrono::steady_clock;

    // One subscription of a session to the topic: a connection to each publisher, and the channel that reads it.
    struct Feed {
        // The connections open to the publishers, at most one to each.
        std::vector<pubsub_itc_fw::ConnectionID> connections;
        std::unique_ptr<pubsub_itc_fw::TopicSubscriberChannel> channel;
        // Whether reading is paused until the client's connection can take more.
        bool paused_for_client{false};
        // Set when a resend is finished by a record of a page: the subscription is closed once the page has been
        // handled, because the channel that is handling it cannot be destroyed from inside it.
        bool close_after_page{false};
    };

    // A resend being answered: the reports among the outbound numbers asked for, each with its record.
    struct Resend {
        struct Report {
            int32_t outbound{0};
            int64_t record{0};
        };
        std::vector<Report> reports;
        // The next report to send again.
        size_t next{0};
        // How many reports have been sent again.
        int64_t sent_again{0};
    };

    // A client connection, from when it connects until it goes.
    struct Client {
        pubsub_itc_fw::ConnectionID connection_id;
        std::unique_ptr<fix_session::FixParser> parser;
        fix_session::InboundByteCursor cursor;
        bool preamble_verified{false};
        // The connection's FIX session layer, from its first bytes.
        std::unique_ptr<fix_session::FixSessionLayer> layer;
        // The configured session the Logon named, once it has been found.
        std::optional<size_t> session_index;
        std::string password;
        // The authentication exchange.
        bool authenticating{false};
        Clock::time_point authentication_started;
        std::vector<uint8_t> client_nonce;
        std::vector<uint8_t> expected_server_signature;
        // Set once the connection is being closed, so that nothing more is read from it.
        bool closing{false};
    };

    // A configured drop copy session.
    struct Session {
        DropCopySessionConfiguration config;
        size_t index{0};
        SessionNumbers numbers;
        // The client logged on for this session, if one is.
        std::optional<pubsub_itc_fw::ConnectionID> client;
        Feed live;
        Feed resend_feed;
        std::optional<Resend> resend;
        // How many messages have been sent to the client since the service started, to tell whether a page sent any.
        int64_t messages_sent{0};
        // How far behind the publisher the session is, and whether it has been reported over the limit.
        FallingBehind falling_behind{0};
        // The same figure, offered to Prometheus.
        pubsub_itc_fw::GaugeHandle records_behind_gauge;
        // Which copies sent since the client logged on may have been sent already, by the other instance, and so are
        // marked PossResend.
        ReportsPublishedBeforeLogon published_before_logon;
    };

    // --- clients and sessions ------------------------------------------------------------------------------------

    Client* find_client(const pubsub_itc_fw::ConnectionID& id);
    Session* session_of_client(const Client& client);
    // The session whose client is logged on, or logging on, on connection @p id, if any.
    Session* session_on(const pubsub_itc_fw::ConnectionID& id);
    void on_client_message(const pubsub_itc_fw::ConnectionID& id, const fix_session::ParsedFixMessage& message);
    void handle_logon(Client& client, const fix_session::ParsedFixMessage& message);
    void complete_logon(Client& client, Session& session);
    // A message other than a session-level one: a drop copy session only receives, so it is refused.
    void refuse_application_message(Client& client, const fix_session::ParsedFixMessage& message);
    void refuse_logon(Client& client, const std::string& text, const std::string& reason);
    // The session no longer has a client: its subscriptions are closed and its resend, if any, abandoned.
    void detach_session(Session& session, const std::string& reason);
    void disconnect(const pubsub_itc_fw::ConnectionID& id, const std::string& reason);
    void on_client_lost(const pubsub_itc_fw::ConnectionID& id, const std::string& reason);

    // --- sending to a client -------------------------------------------------------------------------------------

    // The session layer of the client logged on for @p session, if one is.
    fix_session::FixSessionLayer* layer_of(const Session& session);
    // Whether a copy is sent for the first time; for the first time by this instance, of a report published before the
    // client logged on, which the other instance may have sent, and so marked PossResend = Y; or sent again in answer to a
    // resend request, and so marked PossDupFlag = Y.
    enum class CopyKind : uint8_t { New, PossiblySentBefore, SentAgain };
    // Sends a copy of the report in @p record on the session's next number, as @p kind says, which is New or
    // PossiblySentBefore.
    bool send_copy(Session& session, fix_session::FixSessionLayer& layer, const pubsub_itc_fw::TopicRecordView& record, CopyKind kind);
    // Sends a copy of the report in @p record again, on @p seq_num, marked PossDupFlag = Y.
    bool send_copy_again(Session& session, fix_session::FixSessionLayer& layer, const pubsub_itc_fw::TopicRecordView& record, int32_t seq_num);
    // The copy of the report in @p record, encoded on @p seq_num; empty if it is not one that can be copied.
    std::string_view encode_copy(const Session& session, const pubsub_itc_fw::TopicRecordView& record, int32_t seq_num, CopyKind kind);
    // Writes one whole FIX message to a client's connection.
    void send_wire(const pubsub_itc_fw::ConnectionID& id, std::string_view wire);

    // --- the topic -----------------------------------------------------------------------------------------------

    void start_feed(Session& session, FeedKind kind, int64_t after_record);
    void stop_feed(Feed& feed);
    void pause_feed(Feed& feed);
    void resume_feed(Feed& feed);
    void on_live_record(size_t session_index, const pubsub_itc_fw::TopicRecordView& record);
    // After a page of the session's ordinary subscription: how far behind the publisher the session is, reported when
    // it goes over the limit and when it comes back.
    void note_how_far_behind(Session& session);
    void on_resend_record(size_t session_index, const pubsub_itc_fw::TopicRecordView& record);
    // The session layer has asked for the reports to send again: opens the subscription that reads them.
    void start_resend(Session& session, fix_session::FixSessionLayer& layer);
    // The session layer has finished the resend: closes its subscription and reads the ordinary one again.
    void end_resend(Session& session);
    // The session and feed a publisher connection belongs to, if any.
    bool find_feed(const pubsub_itc_fw::ConnectionID& id, Session*& session, Feed*& feed);
    bool feed_service(std::string_view service_name, Session*& session, Feed*& feed);

    // --- the end of the trading day ------------------------------------------------------------------------------

    // Whether @p id is one of the connections to the publishers' technical_events listeners.
    [[nodiscard]] bool is_technical_events_connection(const pubsub_itc_fw::ConnectionID& id) const;
    // A message on one of those connections.
    void on_technical_events_message(const pubsub_itc_fw::EventMessage& message);
    // A record of the technical_events topic: on the end-of-day end of this service's trading day, every client is logged
    // out and the service stops for the end of day (docs/venue/start_and_end_of_day.md, section 4.4).
    void on_technical_event(const pubsub_itc_fw::TopicRecordView& record);

    // --- authentication ------------------------------------------------------------------------------------------

    pubsub_itc_fw::ConnectionID authentication_connection() const;
    void handle_authentication_challenge(const pubsub_itc_fw::EventMessage& message);
    void handle_authentication_result(const pubsub_itc_fw::EventMessage& message);
    void send_authentication_heartbeat(const pubsub_itc_fw::ConnectionID& connection_id);
    void on_authentication_heartbeat_timer();

    // --- timers --------------------------------------------------------------------------------------------------

    void on_session_timer();

    // The file of numbers could not be written: the session can no longer keep its numbering, so the service stops.
    void stop_for_a_file_that_cannot_be_written(const Session& session);

    // What the shared FIX session layer asks of the drop copy service: sending, closing, timers, the file of numbers,
    // and the reports for a resend (docs/fix/session_layer.md).
    class SessionLayerLinks : public fix_session::SessionLayerOwnerInterface {
      public:
        explicit SessionLayerLinks(DropCopyThread& owner) : owner_(owner) {}
        void send_bytes(fix_session::FixSessionLayer& session, std::string_view wire) override;
        void close_connection(fix_session::FixSessionLayer& session, const std::string& reason) override;
        [[nodiscard]] pubsub_itc_fw::DeadlineID add_session_deadline(fix_session::FixSessionLayer& session, std::chrono::milliseconds delay) override;
        void remove_session_deadline(pubsub_itc_fw::DeadlineID deadline) override;
        [[nodiscard]] int64_t wall_clock_now_ns() override;
        [[nodiscard]] bool note_outbound_used(fix_session::FixSessionLayer& session, int32_t seq_num, int64_t record) override;
        [[nodiscard]] bool note_expected_inbound(fix_session::FixSessionLayer& session, int32_t expected) override;
        [[nodiscard]] bool can_send_again(fix_session::FixSessionLayer& session, int32_t seq_num) override;
        void fetch_for_resend(fix_session::FixSessionLayer& session, int32_t begin_seq_no, int32_t end_seq_no) override;
        void on_session_open(fix_session::FixSessionLayer& session) override;
        void on_resend_ended(fix_session::FixSessionLayer& session, const fix_session::ResendSummary& summary) override;
        void on_inbound_gap_changed(fix_session::FixSessionLayer& session) override;
        void on_gap_fill_sent(fix_session::FixSessionLayer& session) override;

      private:
        DropCopyThread& owner_;
    };

    const DropCopyConfiguration& config_;
    DropCopyScope scope_;
    fix_session::FixSerialiser serialiser_;
    fix_session::SessionLayerSettings session_layer_settings_;
    // The most deadlines one client's session layer waits for at once: its logon, resend request and liveness deadlines.
    static constexpr size_t most_deadlines_of_one_session = 3;
    // The deadlines of the clients' session layers, each keyed by its client's connection id. Clients come and go during
    // the day, so they cannot have timers of their own (docs/framework/timers_created_once.md, "Timers that belong to sessions"). Room for the
    // configured sessions' deadlines is allocated here; beyond that the table grows, logging at Warning.
    pubsub_itc_fw::DeadlineTable session_deadlines_{get_logger(), "DropCopyThread sessions",
                                                    std::max<size_t>(config_.sessions.size(), 1) * most_deadlines_of_one_session};
    // Declared before the clients, whose session layers refer to it.
    SessionLayerLinks session_layer_links_{*this};
    std::vector<Session> sessions_;
    std::map<pubsub_itc_fw::ConnectionID, Client> clients_;
    fix_common::AuthenticationServiceLink authentication_primary_;
    fix_common::AuthenticationServiceLink authentication_secondary_;
    int64_t authentication_heartbeats_sent_{0};
    pubsub_itc_fw::TimerID session_timer_id_;
    pubsub_itc_fw::TimerID authentication_heartbeat_timer_id_;
    // Reused for encoding each copy; grown when a report does not fit.
    std::vector<char> report_buffer_;
    // Scratch space for decoding the report in a record.
    std::vector<uint8_t> report_arena_;
    // The subscription to the technical_events topic, and its connections, one to each publisher that is run.
    pubsub_itc_fw::TopicSubscriberChannel technical_events_;
    std::vector<pubsub_itc_fw::ConnectionID> technical_events_connections_;
    bool end_of_day_seen_{false};
    // How many subscriptions have been made, so that each is named differently to the publisher.
    int64_t subscriptions_made_{0};
    // Records on the topic that carry no comp id, and so belong to no firm and are copied to no session.
    int64_t records_with_no_comp_id_{0};
};

} // namespaces

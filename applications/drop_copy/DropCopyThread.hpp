#pragma once

// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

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
#include <InboundByteCursor.hpp>

#include "AuthenticationServiceLink.hpp"
#include "DropCopyConfiguration.hpp"
#include "DropCopyScope.hpp"
#include "FallingBehind.hpp"
#include "SessionNumbers.hpp"

namespace drop_copy {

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
 * **A resend request is answered from a second subscription**, from the first record wanted, which is closed when the
 * range has been sent. Each report is sent again on the outbound number it first took, marked PossDupFlag (43) = Y, and
 * every number in the range that carried no report is covered by a gap fill. While a resend is answered, the session's
 * other subscription is not read and no heartbeat is sent, so that no new number is used before the resend is done.
 *
 * **What the session's numbers are** is kept in its file of numbers (SessionNumbers), written before each message is
 * sent.
 */
class DropCopyThread : public pubsub_itc_fw::ApplicationThread, public pubsub_itc_fw::TopicSubscriberChannelHost {
  public:
    /// A session's two subscriptions: the ordinary one, and the one opened to answer a resend request.
    enum class FeedKind { Live, Resend };
    /// The publisher of the pair a connection goes to.
    enum class Publisher { Primary, Secondary };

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

    // A resend being answered: the outbound numbers asked for, and the reports among them, each with its record.
    struct Resend {
        struct Report {
            int32_t outbound{0};
            int64_t record{0};
        };
        int32_t begin{0};
        int32_t end{0};
        std::vector<Report> reports;
        // The next report to send again.
        size_t next{0};
    };

    // A client connection, from when it connects until it logs on or goes.
    struct Client {
        pubsub_itc_fw::ConnectionID connection_id;
        std::unique_ptr<fix_session::FixParser> parser;
        fix_session::InboundByteCursor cursor;
        bool preamble_verified{false};
        Clock::time_point connected_at;
        // Set from the Logon.
        bool logon_received{false};
        std::string comp_id;
        std::optional<size_t> session_index;
        std::string password;
        int logon_seq_num{0};
        bool logon_poss_dup{false};
        bool reset_requested{false};
        int heartbeat_interval_seconds{30};
        // The authentication exchange.
        bool authenticating{false};
        Clock::time_point authentication_started;
        std::vector<uint8_t> client_nonce;
        std::vector<uint8_t> expected_server_signature;
        // Set once the Logon has been answered.
        bool logged_on{false};
        bool closing{false};
    };

    // A configured drop copy session.
    struct Session {
        DropCopySessionConfiguration config;
        size_t index{0};
        SessionNumbers numbers;
        // The client logged on for this session, if one is.
        std::optional<pubsub_itc_fw::ConnectionID> client;
        int heartbeat_interval_seconds{30};
        Clock::time_point last_sent;
        Clock::time_point last_received;
        bool test_request_outstanding{false};
        Clock::time_point test_request_sent;
        // A gap in the client's own numbering that a ResendRequest has been sent for.
        bool inbound_gap_requested{false};
        // A TestRequest that arrived during a resend, answered when the resend is done.
        std::optional<std::string> deferred_test_request_id;
        Feed live;
        Feed resend_feed;
        std::optional<Resend> resend;
        // How many messages have been sent to the client since the service started, to tell whether a page sent any.
        int64_t messages_sent{0};
        // How far behind the publisher the session is, and whether it has been reported over the limit.
        FallingBehind falling_behind{0};
        // The same figure, offered to Prometheus.
        pubsub_itc_fw::GaugeHandle records_behind_gauge;
    };

    // --- clients and sessions ------------------------------------------------------------------------------------

    Client* find_client(const pubsub_itc_fw::ConnectionID& id);
    Session* session_of_client(const Client& client);
    void on_client_message(const pubsub_itc_fw::ConnectionID& id, const fix_session::ParsedFixMessage& message);
    void handle_logon(Client& client, const fix_session::ParsedFixMessage& message);
    void complete_logon(Client& client, Session& session);
    void handle_session_message(Session& session, Client& client, const fix_session::ParsedFixMessage& message);
    void handle_resend_request(Session& session, const fix_session::ParsedFixMessage& message);
    void end_session(Session& session, const std::string& reason);
    void refuse_logon(Client& client, const std::string& text, const std::string& reason);
    void disconnect(const pubsub_itc_fw::ConnectionID& id, const std::string& reason);
    void on_client_lost(const pubsub_itc_fw::ConnectionID& id, const std::string& reason);

    // --- sending to a client -------------------------------------------------------------------------------------

    // Sends a session message on the session's next outbound number, written down first.
    bool send_session_message(Session& session, const fix_session::FixMessage& message);
    // Sends a session message on the number given, for a resend; nothing is written down.
    void send_session_message_on(Session& session, const fix_session::FixMessage& message, int32_t seq_num);
    // Sends a message to a client that is not yet logged on, numbered 1, as a refusal of its logon.
    void send_to_client_unnumbered(Client& client, const fix_session::FixMessage& message);
    // Sends a copy of the report in @p record; on @p resend_seq_num when answering a resend, otherwise on the next number.
    bool send_copy(Session& session, const pubsub_itc_fw::TopicRecordView& record, std::optional<int32_t> resend_seq_num);
    void send_gap_fill(Session& session, int32_t from, int32_t new_seq_no);
    void send_raw_to(Session& session, std::string_view wire);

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
    void finish_resend(Session& session);
    // The session and feed a publisher connection belongs to, if any.
    bool find_feed(const pubsub_itc_fw::ConnectionID& id, Session*& session, Feed*& feed);
    bool feed_service(std::string_view service_name, Session*& session, Feed*& feed);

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

    const DropCopyConfiguration& config_;
    DropCopyScope scope_;
    fix_session::FixSerialiser serialiser_;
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
    // How many subscriptions have been made, so that each is named differently to the publisher.
    int64_t subscriptions_made_{0};
    // Records on the topic that carry no comp id, and so belong to no firm and are copied to no session.
    int64_t records_with_no_comp_id_{0};
};

} // namespaces

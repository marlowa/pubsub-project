#pragma once

// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <chrono>
#include <cstdint> // IWYU pragma: keep
#include <deque>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include <pubsub_itc_fw/ApplicationThread.hpp>
#include <pubsub_itc_fw/ConnectionID.hpp>
#include <pubsub_itc_fw/DeadlineID.hpp>
#include <pubsub_itc_fw/DeadlineTable.hpp>
#include <pubsub_itc_fw/EventMessage.hpp>
#include <pubsub_itc_fw/FwLogLevel.hpp>
#include <pubsub_itc_fw/HistogramHandle.hpp>
#include <pubsub_itc_fw/LastStateFile.hpp>
#include <pubsub_itc_fw/LastStateRecorder.hpp>
#include <pubsub_itc_fw/LoggingMacros.hpp>
#include <pubsub_itc_fw/QuillLogger.hpp>
#include <pubsub_itc_fw/Reactor.hpp>
#include <pubsub_itc_fw/TestEventChannel.hpp>
#include <pubsub_itc_fw/TimerID.hpp>
#include <pubsub_itc_fw/UnansweredCommands.hpp>
#ifdef PUBSUB_ITC_FW_THREAD_CHECKS
#include <pubsub_itc_fw/ThreadConfinementCheck.hpp>
#endif

// authentication.hpp must be included before the others because only it defines BytesView
// inside the PUBSUB_ITC_FW_APP_DSL_SHARED_HELPERS guard block.
#include <authentication.hpp>

#include <binary_session.hpp>
#include <fix_orders.hpp>
#include <venue_messages.hpp>

#include <scram_crypto/ScramCrypto.hpp> // IWYU pragma: keep

#include "AuthenticationServiceLink.hpp"
#include "BinaryCommandChecks.hpp"
#include "BinaryOrderGatewayConfiguration.hpp"
#include "BinaryRejections.hpp"
#include "BinarySession.hpp"
#include "GatewayIds.hpp"
#include "GatewayProgressMetrics.hpp"
#include "GatewayRefusal.hpp"
#include "RefusedCommand.hpp"
#include "ReportsNotYetTaken.hpp"
#include "RequestRefusal.hpp"
#include "SentAgainEnvelope.hpp"
#include "ThrottleRefusalMetrics.hpp"
#include "ThrottledCommand.hpp"
#include "TradingSession.hpp"

namespace binary_order_gateway {

/**
 * @brief Application thread for the binary gateway.
 *
 * Does the same job as FixOrderGatewayThread without the translation. Its clients send
 * the very NewOrderSingle the pipeline carries, so an inbound order is wrapped in a
 * WalRecord envelope and forwarded as it arrived, and an inbound ExecutionReport is
 * relayed to the client without ever being decoded. There is no parser, no
 * serialiser and no dictionary here, because there is nothing to convert.
 *
 * Three kinds of connection arrive on this thread and are told apart by the service
 * name the reactor gives them:
 *
 *   - client connections, inbound on the client listener port;
 *   - the sequencer's ER connection, inbound on the ER listener port;
 *   - the gateway's own outbound connections to the sequencers.
 */
class BinaryOrderGatewayThread : public pubsub_itc_fw::ApplicationThread {
  public:
    BinaryOrderGatewayThread(pubsub_itc_fw::ApplicationThread::ConstructorToken token, pubsub_itc_fw::QuillLogger& logger, pubsub_itc_fw::Reactor& reactor,
                             const BinaryOrderGatewayConfiguration& config);

  protected:
    void on_app_ready_event() override;
    void on_connection_established(pubsub_itc_fw::ConnectionID id) override;
    void on_connection_lost(const pubsub_itc_fw::ConnectionID& id, const std::string& reason) override;
    void on_framework_pdu_message(const pubsub_itc_fw::EventMessage& message) override;
    void on_timer_event(pubsub_itc_fw::TimerID id) override;
    void on_itc_message(const pubsub_itc_fw::EventMessage& message) override;

  private:
    void handle_logon(BinarySession& session, const pubsub_itc_fw::EventMessage& message);
    /// Checks a decoded Logon and, if it passes, starts authenticating the session. The view's text points into the
    /// message's buffer, which the caller releases only after this returns.
    void act_on_logon(BinarySession& session, const pubsub_itc_fw_app::LogonView& view);
    /// The members whose logon is being authenticated or has been accepted, which count against members_most_connected.
    [[nodiscard]] size_t members_admitted() const;

    /**
     * @brief Starts the SCRAM-SHA-256 exchange for a session that has sent a valid Logon.
     *
     * The same exchange the FIX gateway runs, against the same service: a fresh client
     * nonce goes out with the comp id, and the session waits. The password is not sent --
     * only a proof derived from it, once the challenge comes back.
     */
    /// The connection to send a logon's authentication on: the primary if it is answering, else the secondary if it
    /// is, else none (an invalid id).
    [[nodiscard]] pubsub_itc_fw::ConnectionID authentication_connection_for_logon() const;
    /// Sends heartbeats on the authentication connections, and closes and remakes any that has stopped answering.
    void on_authentication_heartbeat_timer();
    /// Sends the next numbered AuthenticationHeartbeat on @p connection_id.
    void send_authentication_heartbeat(const pubsub_itc_fw::ConnectionID& connection_id);
    /// Something arrived from an authentication service on @p link; says so when the connection has just become usable.
    void note_heard_from_authentication_service(fix_common::AuthenticationServiceLink& link, const char* which);
    void begin_scram_authentication(BinarySession& session);

    void handle_authentication_challenge(const pubsub_itc_fw::EventMessage& message);
    void handle_authentication_result(const pubsub_itc_fw::EventMessage& message);

    /** @brief Refuses a logon, sends the reason, and closes the connection. */
    void refuse_logon(BinarySession& session, pubsub_itc_fw_app::LogonOutcome outcome, std::string_view text);

    /** @brief Returns the session with the given connection id value, or nullptr. */
    BinarySession* find_session_by_conn_id(int32_t connection_id_value);
    void handle_new_order_single(BinarySession& session, const pubsub_itc_fw::EventMessage& message);
    void handle_order_cancel_request(BinarySession& session, const pubsub_itc_fw::EventMessage& message);
    void handle_execution_report(const pubsub_itc_fw::EventMessage& message);

    /**
     * @brief Asks the session's throttle whether a member command of kind @p command may go on.
     *
     * Logs when the session starts being throttled for that kind and when it stops, not each
     * refusal, and counts each refusal in the gateway's metrics.
     *
     * @param[in,out] session The session the command arrived on.
     * @param[in]     command The kind of command.
     * @return True if the command is within the session's limit, or the kind has no limit.
     */
    [[nodiscard]] bool admit_throttled_command(BinarySession& session, fix_common::ThrottledCommand command);

    /**
     * @brief Logs the end of any run of throttle refusals still open when a session ends.
     * @param[in] session The session that is ending.
     */
    void log_throttling_ended_by_disconnection(const BinarySession& session);

    /**
     * @brief Refuses a new order with a rejected ExecutionReport carrying @p reason.
     *
     * @param[in,out] session The session the order arrived on.
     * @param[in]     order   The decoded order.
     * @param[in]     reason  The text to send. Must stay valid for the call.
     */
    void refuse_new_order(BinarySession& session, const pubsub_itc_fw_app::NewOrderSingleView& order, std::string_view reason,
                          pubsub_itc_fw_app::OrdRejReason ord_rej_reason = pubsub_itc_fw_app::OrdRejReason::Other);

    /**
     * @brief Refuses a request to cancel, which has not reached the matching engine, with a RequestRefused message.
     *
     * The reply refuses the request and says nothing of the order it names, since the component holding the order never
     * saw the request (R-0151). A request the matching engine refuses is answered by send_engine_cancel_rejection.
     *
     * @param[in] session The session the request arrived on.
     * @param[in] request The decoded request.
     * @param[in] reason  The kind of refusal, the same number the FIX gateway gives in SessionRejectReason (373).
     * @param[in] text    The reason in words. Must stay valid for the call.
     * @param[in] field   The field at fault, as the binary protocol names it; empty when no one field is at fault.
     */
    void refuse_cancel(const BinarySession& session, const pubsub_itc_fw_app::OrderCancelRequestView& request, fix_common::RefusalReason reason,
                       std::string_view text, std::string_view field = std::string_view());

    /**
     * @brief Decodes a member's command into @p view, growing the decode buffer once if its groups need more room.
     *
     * The views point into the PDU's payload, which must outlive them, and into this thread's
     * command decode buffer.
     *
     * @param[out] view    The decoded command.
     * @param[in]  message The PDU.
     * @return True if the command was decoded. False if it is malformed, or its repeating groups
     *         need more room than max_command_decode_arena_size.
     */
    template <typename ViewType> [[nodiscard]] bool decode_command(ViewType& view, const pubsub_itc_fw::EventMessage& message);

    /**
     * @brief Why a member's command is too large to pass on, or an empty view if it is not.
     *
     * The gateway passes on the member's own bytes, which may hold more than the fields decoded from them, so their size
     * is checked against fix_order_limits::max_order_message_bytes as well as each field against its limit.
     *
     * @param[in] message The PDU.
     * @return The reason, written into command_refusal_text_, or an empty view.
     */
    [[nodiscard]] std::string_view message_too_large(const pubsub_itc_fw::EventMessage& message);

    /**
     * @brief Refuses a command the gateway itself cannot accept now: no sequencer connected, or the
     *        venue not accepting orders.
     * @return The reason, or an empty view if the venue can take the command.
     */
    // Whether a sequencer connection is open, without which nothing is passed on.
    [[nodiscard]] bool sequencer_connected() const;
    // Whether the leading sequencer last said trading is halted (OrderAcceptanceReason RecoveryTooLong or Halted).
    [[nodiscard]] bool venue_halted() const;
    [[nodiscard]] std::string_view venue_refusal(fix_common::ThrottledCommand command) const;

    /// Handles the sequencer's statement of whether the venue is accepting orders.
    void handle_order_acceptance(const pubsub_itc_fw::EventMessage& message);
    // The leading sequencer refused a member's command without writing it into the WAL (CommandRefused): the member
    // is answered with a rejection, and the gateway's copy of the command is marked answered.
    void handle_command_refused(const pubsub_itc_fw::EventMessage& message);

    /**
     * @brief Sends the matching engine's refusal of a cancel to the member as an OrderCancelReject.
     * @param[in] session The session to send it to.
     * @param[in] report  The engine's report, for which fix_common::is_cancel_rejection is true.
     * @param[in] seq_no  The report's sequence number, carried on the reply as on any relayed report.
     * @param[in] possible_repeat Whether the venue marked the report as one the member may have been sent before.
     */
    void send_engine_cancel_rejection(const BinarySession& session, const pubsub_itc_fw_app::ExecutionReportView& report, int64_t seq_no, bool possible_repeat);

    /**
     * @brief Sends the member a report it may have been sent before, inside a PossibleRepeat message, which tells it so.
     * @param[in] session The session to send it to.
     * @param[in] pdu_id  The report's message type.
     * @param[in] seq_no  The report's sequence number.
     * @param[in] report  The encoded report.
     */
    void send_possible_repeat(const BinarySession& session, int16_t pdu_id, int64_t seq_no, const pubsub_itc_fw_app::BytesView& report);

    /** @brief Sends a LogonAck; on anything but Accepted the connection is then closed. */
    void send_logon_ack(const pubsub_itc_fw::ConnectionID& connection_id, pubsub_itc_fw_app::LogonOutcome outcome, std::string_view text);

    /** @brief Returns the session for a client connection, or nullptr if there is none. */
    BinarySession* find_session(const pubsub_itc_fw::ConnectionID& id);

    /** @brief True when another session for @p comp_id is logged on, or is being authenticated. */
    [[nodiscard]] bool comp_id_in_use(std::string_view comp_id) const;

    /**
     * @brief Wraps an encoded order payload in a WalRecord envelope and forwards it.
     *
     * The order payload is forwarded exactly as the client sent it. Nothing here
     * decodes it: the routing metadata the sequencer needs travels on the envelope,
     * and the gateway has no reason to look inside a message it only carries. That
     * also means this gateway does not need rebuilding when an order message gains a
     * field.
     *
     * @param[in] inner_pdu_id The PDU id of the payload being wrapped.
     * @param[in] payload      Encoded order bytes, borrowed for the call.
     * @param[in] size         Length of @p payload in bytes.
     * @param[in] session      The originating client session.
     */
    // @return The refusal the caller must send the member, if the command was not sent: the store of unanswered
    //         commands is full, or a command with the same comp id and ClOrdID is already waiting for its answer.
    // @param[in] orig_cl_ord_id On a cancel, the ClOrdID of the order it cancels; empty for a new order.
    [[nodiscard]] fix_common::GatewayRefusal forward_order_in_envelope(int16_t inner_pdu_id, const uint8_t* payload, size_t size, const BinarySession& session,
                                                                       std::string_view cl_ord_id, std::string_view orig_cl_ord_id = {});

    // Keeps a copy of a command's envelope until it is answered. Returns GatewayRefusal::None when the copy was kept,
    // and when the store is not in use because high availability is off; otherwise why it could not be kept.
    fix_common::GatewayRefusal keep_until_answered(const pubsub_itc_fw_app::WalRecord& envelope, std::string_view comp_id, std::string_view cl_ord_id);
    // A connection to a sequencer has written everything waiting on it: the next batch of commands being sent again
    // goes (pubsub_itc_fw::UnansweredCommands).
    void on_connection_writable(pubsub_itc_fw::ConnectionID id) override;
    // Asks the leading sequencer for the reports the member is behind by: at a logon, every one after the last it was
    // delivered; later, every one after the last this gateway passed on.
    void ask_for_reports(BinarySession& session);
    // Asks again for every member that has not caught up: a new sequencer leads, or a connection to one was made again.
    void ask_again_for_members_behind();
    void handle_member_reports_start(const pubsub_itc_fw::EventMessage& message);
    void handle_member_reports_complete(const pubsub_itc_fw::EventMessage& message);
    // A member that is behind has had a command answered, though the report of it has yet to reach the member.
    void handle_command_answered(const pubsub_itc_fw::EventMessage& message);
    // The most reports that may wait for one member's connection.
    [[nodiscard]] fix_common::ReportsNotYetTaken::Limits reports_waiting_limits() const;
    // Counts a report of @p size bytes sent to the member, which has fallen behind if too many are waiting for its connection.
    void count_report_sent(BinarySession& session, size_t size);
    // The member is sent nothing more until its connection has taken what is waiting. Then the rest is asked for from the WAL.
    void member_fell_behind(BinarySession& session, int64_t waiting);
    // Asks to be told, by on_connection_writable, when the member's connection has taken everything sent to it.
    void ask_when_all_is_taken(BinarySession& session);
    int64_t next_reports_request_id_{0};
    // The leading sequencer has sent a batch of a member's reports from its WAL: it is told once the member's connection has
    // taken them, and sends the next (docs/availability/pacing_each_members_reports.md, section 4).
    void handle_member_batch_end(const pubsub_itc_fw::EventMessage& message);

    // How the library's store of unanswered commands sends a kept command again: decoded, marked as sent again, and
    // sent on the sequencer connection it names.
    class ResendLinks : public pubsub_itc_fw::UnansweredCommandLinksInterface {
      public:
        explicit ResendLinks(BinaryOrderGatewayThread& owner) : owner_(owner) {}
        void send_again(const pubsub_itc_fw::ConnectionID& connection, const uint8_t* kept, size_t size) override;
        void request_writable_notification(const pubsub_itc_fw::ConnectionID& connection) override;
        void stop_reading_commands() override;
        void read_commands_again() override;

      private:
        BinaryOrderGatewayThread& owner_;
    };
    ResendLinks resend_links_{*this};

    // Whether every member's connection is paused because as many commands are unanswered as the limit allows
    // (docs/availability/a_gateway_limits_its_unanswered_commands.md). A member connection accepted meanwhile is paused
    // too.
    bool members_paused_{false};
    // Whether the members' connections are read.
    enum class MemberReading : uint8_t { stopped, reading };
    // Pauses, or resumes, reading every member's connection, and tells the test.
    void set_member_reading(MemberReading reading);
    // The sequencers, in the order they are named to the store of unanswered commands.
    static constexpr size_t primary_sequencer_destination = 0;
    static constexpr size_t secondary_sequencer_destination = 1;

    // The commands sent to the sequencers and not yet answered, sent again after a change of sequencer leader or when a
    // sequencer connection is established again. Present only with high availability on, because only then is there
    // more than one sequencer.
    std::optional<pubsub_itc_fw::UnansweredCommands> unanswered_commands_;

    // The test events this thread sends, when a test started this gateway (docs/availability/test_events.md).
    class GatewayTestEventLinks : public pubsub_itc_fw::TestEventLinksInterface {
      public:
        explicit GatewayTestEventLinks(BinaryOrderGatewayThread& owner) : owner_(owner) {}
        void send_test_event(const pubsub_itc_fw::ConnectionID& connection, int16_t pdu_id, const uint8_t* bytes, size_t size) override;

      private:
        BinaryOrderGatewayThread& owner_;
    };
    GatewayTestEventLinks test_event_links_{*this};
    std::optional<pubsub_itc_fw::TestEventChannel> test_events_;
    std::vector<uint8_t> unanswered_encode_buffer_;
    // Holds an OrderCancelReject encoded to go inside a PossibleRepeat message.
    std::vector<uint8_t> cancel_rejection_encode_buffer_;
    std::vector<uint8_t> resend_arena_buffer_ = std::vector<uint8_t>(64 * 1024);
    // The highest sequencer leadership epoch an OrderAcceptance has carried; zero before the first.
    int32_t highest_leader_epoch_seen_{0};

    /** @brief Sends an already-encoded envelope PDU to both sequencers when HA is on. */
    void forward_envelope_to_sequencers(const pubsub_itc_fw_app::WalRecord& envelope);

    /**
     * @brief Sends any DSL PDU to the sequencer(s), on the same terms as an order envelope.
     *
     * Separate from forward_envelope_to_sequencers because the session bindings below are
     * not orders and are not wrapped in a WalRecord: they carry no payload to sequence, and
     * nothing about them belongs in the WAL.
     */
    template <typename MessageType> void forward_pdu_to_sequencers(int16_t pdu_id, const MessageType& message) {
        if (sequencer_primary_connection_id_.get_value() != 0) {
            send_pdu(sequencer_primary_connection_id_, pdu_id, 0, message);
        } else {
            PUBSUB_LOG_STR(get_logger(), pubsub_itc_fw::FwLogLevel::Warning,
                           "BinaryOrderGatewayThread: primary sequencer not connected -- PDU not forwarded to primary");
        }
        if (config_.ha_enabled && sequencer_secondary_connection_id_.get_value() != 0) {
            send_pdu(sequencer_secondary_connection_id_, pdu_id, 0, message);
        }
    }

    // Tell the sequencer where this session's execution reports should go, and that they
    // should stop coming here when it ends. The sequencer keys its routing on the session
    // identity and treats this connection as a destination it can replace, which is what
    // lets a member reconnect -- here or at another instance -- and still be sent
    // reports for orders it placed before. See docs/availability/gateway_ha.md.
    void announce_session_bound(const BinarySession& session);
    void announce_session_unbound(const BinarySession& session);

    // Announce, down a sequencer link that has just come up, every session logged on here, as still
    // connected (SessionBound.still_connected). The sequencer keeps where each session is connected
    // only in memory, so one that has restarted knows of none, and drops every report for a session
    // it does not know of. Sent down the one link named only. See docs/bug_list.md, BUG-0182.
    void announce_sessions_on_new_link(const pubsub_itc_fw::ConnectionID& sequencer_connection_id);
    // Announces the sessions down a sequencer link that has just come up: now, or, when a test asks for a delay
    // ([test_events] delay_session_announcements_ms), when @p delay_timer_id fires.
    void announce_sessions_when_due(const pubsub_itc_fw::ConnectionID& sequencer_connection_id, pubsub_itc_fw::TimerID delay_timer_id);
    // The timers for announcements a test asked to be delayed, one for each sequencer link.
    pubsub_itc_fw::TimerID announce_to_primary_timer_id_{};
    pubsub_itc_fw::TimerID announce_to_secondary_timer_id_{};

    /**
     * @brief A session's connection has gone: what the venue will do with the member's orders is said at Info.
     *
     * The gateway cancels nothing itself: the leading sequencer carries out the member's cancel-on-disconnect instruction
     * where the orders are, which it can do after this gateway has restarted or died too
     * (docs/availability/cancel_on_disconnect_where_the_orders_are.md). The session is kept in grace_sessions_ for its
     * grace period, so that the gateway can say whether the member came back in time, and stop keeping the session's
     * unanswered commands once it has not.
     *
     * @param[in,out] session The disconnecting session.
     */
    void note_session_ended(BinarySession& session);

    /**
     * @brief Logs a running total of accounted-for execution reports.
     *
     * The `GW-PROGRESS` line tells a person reading the Quill log how far a run has got: how many
     * orders arrived, how many were answered, and how many await an answer. Programs do not read
     * it. The same totals are published as counters (fix_common::GatewayProgressMetrics), which
     * perf_run.py and callgrind_run.py read to decide when a run has finished.
     *
     * The per-order GW-NOS-RECV and GW-ER-SENT lines this replaced are at Debug because at
     * 200,000 orders they cost around a third of the gateway's CPU in Quill alone -- more than
     * the entire FIX parse -- which made any gateway-to-gateway comparison measure logging
     * rather than protocol. Both gateways emit this same marker at the same cadence for that
     * reason; keep them symmetrical.
     */
    void report_order_progress();

    const BinaryOrderGatewayConfiguration& config_;

    // Client sessions keyed by connection id value. A connection is entered here when
    // it is accepted, before Logon, so that an order arriving too early can be refused
    // against a known session rather than an absent one.
    std::unordered_map<int32_t, BinarySession> sessions_;
#ifdef PUBSUB_ITC_FW_THREAD_CHECKS
    // Sessions are added and removed by this thread alone (principle F1). Checked where they are.
    pubsub_itc_fw::ThreadConfinementCheck sessions_owner_{"BinaryOrderGatewayThread sessions"};
#endif

    // The connections to the two authentication service instances, and whether each is answering. The secondary is
    // connected only with ha_enabled. See docs/venue/authentication_service.md, "Keeping the connection open".
    fix_common::AuthenticationServiceLink auth_service_primary_{config_.authentication_heartbeat_interval};
    fix_common::AuthenticationServiceLink auth_service_secondary_{config_.authentication_heartbeat_interval};
    pubsub_itc_fw::TimerID authentication_heartbeat_timer_id_{};
    // How many AuthenticationHeartbeats this gateway has sent; the number of the last one.
    int64_t authentication_heartbeats_sent_{0};
    pubsub_itc_fw::ConnectionID sequencer_primary_connection_id_{};
    pubsub_itc_fw::ConnectionID sequencer_secondary_connection_id_{};

    // Service name the reactor gives connections accepted on the client listener, and
    // on the ER listener. Built once at construction; compared per connection.
    const std::string client_inbound_service_;
    const std::string execution_report_inbound_service_;

    // Reusable buffer for encoding the WalRecord envelope. Grown to the largest order
    // seen (measure then fit) and reused, so no per-order allocation after warmup and
    // no fixed cap that could silently drop a large order.
    std::vector<uint8_t> envelope_encode_buffer_;

    // A session whose connection has gone, whose member asked for its orders to be cancelled, while its grace period runs.
    struct DeadSession {
        std::string comp_id;
        // When the grace period runs out.
        std::chrono::steady_clock::time_point cancel_due{};
    };

    // Sessions whose connection dropped and whose grace period has not yet expired. Same
    // contract as the FIX order gateway's: an entry leaves either because its deadline
    // passed, when the session's unanswered commands are no longer kept, or because the
    // same comp id logged on again in time. Ordered by deadline, earliest first; each member may have its
    // own grace period, so an entry is inserted in its place rather than appended.
    std::deque<DeadSession> grace_sessions_;

    pubsub_itc_fw::TimerID grace_timer_id_{};

    // The deadline of each session waiting for the authentication service, keyed by its session's connection id.
    // Sessions come and go during the day, so they cannot have timers of their own
    // (docs/framework/timers_created_once.md, "Timers that belong to sessions"). Room for one deadline for each of most_connected members is
    // allocated here; beyond that the table grows, logging at Warning.
    pubsub_itc_fw::DeadlineTable session_deadlines_{get_logger(), "BinaryOrderGatewayThread sessions", config_.members_most_connected};

    // Handles a session deadline that has passed: a logon the authentication service did not answer in time.
    void on_session_deadline(pubsub_itc_fw::DeadlineID deadline, int64_t connection);

    // Once a second for each logged-on member: sends it a Heartbeat if it has been sent nothing for its heartbeat interval, and ends its
    // session if nothing has arrived from it for more than twice that (MemberLiveness).
    void check_member_is_there(BinarySession& session);

    void expire_grace_sessions();
    void arm_grace_timer();
    // Discards any grace-period entry belonging to this comp id, and returns whether there was one.
    bool reclaim_grace_session(std::string_view comp_id);

    // When the current client PDU was taken off the connection, in wall-clock nanoseconds.
    // Stamped on the order forwarded out of it and returned on the acknowledging ER, where
    // it becomes the start of the round-trip measurement. Zero until the first client PDU,
    // which nothing can precede.
    int64_t current_pdu_ingress_ns_{0};

    // Nanoseconds from taking an order off the client connection to starting to send its
    // ExecutionReport. The same metric name and bucket bounds the FIX gateway registers,
    // told apart by the component label -- see applications/fix_common/GatewayMetrics.hpp.
    // Unbound, and therefore a no-op, when no bounds are configured.
    pubsub_itc_fw::HistogramHandle order_round_trip_histogram_;
    pubsub_itc_fw::HistogramHandle order_ingress_to_forward_histogram_;

    // How much of the round trip had gone by the time the report reached this thread. Its
    // difference from order_round_trip_nanoseconds is what encoding and sending the report
    // costs, which is the half of the protocol comparison that was never measured. Placed
    // identically to the FIX gateway's. See OrderPathMetrics.hpp.
    pubsub_itc_fw::HistogramHandle execution_report_in_elapsed_histogram_;

    /// How many member commands of each kind the sessions' throttles have refused.
    fix_common::ThrottleRefusalMetrics throttle_refusal_metrics_;

    // The running totals below, and the sessions, published as counters for programs to read.
    fix_common::GatewayProgressMetrics progress_metrics_;

    // Running totals behind the GW-PROGRESS line, matching the FIX order gateway's so the two
    // gateways log the same amount and a perf comparison is not measuring logging.
    int64_t orders_received_{0};
    int64_t execution_reports_sent_{0};
    int64_t execution_reports_dropped_{0};

    // Whether the venue can process what it is given, as the leading sequencer last said
    // (OrderAcceptance). True until told otherwise, as in the FIX gateway; the sequencer says so
    // as soon as this gateway connects, so a gateway started during an outage learns of it at once.
    bool venue_accepting_orders_{true};
    // Why the venue is not accepting, as the leading sequencer last said, which decides what a member is told.
    pubsub_itc_fw_app::OrderAcceptanceReason venue_refusal_reason_{pubsub_itc_fw_app::OrderAcceptanceReason::Accepting};
    // Commands refused because the venue was not accepting orders, reported on GW-PROGRESS.
    int64_t orders_refused_{0};
    int64_t cancels_refused_{0};

    // What the venue is doing -- the trading day, the phase, and whether trading is halted -- as the leading sequencer last
    // said in OrderAcceptance; none until it has said (docs/venue/trading_day_plan.md, section 4). The FIX gateway holds
    // the same, and both refuse and report by the same functions (fix_common/TradingSession.hpp).
    std::optional<fix_common::TradingSessionState> trading_session_;
    // Why the phase refuses every member's order and cancel; none when it allows them, or before the sequencer has said.
    [[nodiscard]] std::optional<pubsub_itc_fw_app::CommandRefusedReason> refusal_by_phase() const;
    // Notes what the venue is doing, from OrderAcceptance; on a change, sends every logged-on member a TradingSessionStatus.
    void note_trading_session(const fix_common::TradingSessionState& told);
    // Records a new phase in the last-state file, and on the end-of-day end logs every member out, saying the trading
    // day has ended, and stops this gateway for the end of day (docs/venue/start_and_end_of_day.md, section 4.4, decision
    // 13).
    void note_phase_for_the_end_of_day(const fix_common::TradingSessionState& told);
    // Writes the last-state file on a thread of its own, whose Linux name this is; a name can hold at most 15 characters.
    static constexpr const char* last_state_thread_name = "binaryLastState";
    pubsub_itc_fw::LastStateRecorder<pubsub_itc_fw_app::TradingPhase> last_state_{
        get_logger(), pubsub_itc_fw::LastStateFile(config_.last_state_file, config_.trading_day), last_state_thread_name};
    std::optional<pubsub_itc_fw_app::TradingPhase> last_phase_recorded_;
    // Sends the member on @p connection_id a TradingSessionStatus: unsolicited when @p request_id is empty, otherwise in answer
    // to the TradingSessionStatusRequest that carried it.
    void send_trading_session_status(const pubsub_itc_fw::ConnectionID& connection_id, std::string_view request_id);
    // A member asks what the venue is doing: answered at once from what the gateway holds.
    void handle_trading_session_status_request(BinarySession& session, const pubsub_itc_fw::EventMessage& message);

    // Where a member's command is decoded to be checked: the views of its repeating groups live
    // here. Starts small and grows when an order with large groups needs more, up to
    // max_command_decode_arena_size, as the FIX gateway's group arena does.
    static constexpr size_t initial_command_decode_arena_size = 4096;
    static constexpr size_t max_command_decode_arena_size = 1U << 20;
    std::vector<uint8_t> command_decode_arena_;

    // Where the reason for refusing a command is written, so a refusal does not allocate.
    char command_refusal_text_[command_refusal_text_capacity]{};
};

} // namespaces

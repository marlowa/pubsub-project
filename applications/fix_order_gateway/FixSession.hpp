#pragma once

// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <algorithm>
#include <cstdint> // IWYU pragma: keep
#include <cstring>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <tsl/robin_map.h>

#include <pubsub_itc_fw/ConnectionID.hpp>
#include <pubsub_itc_fw/DeadlineID.hpp>
#include <pubsub_itc_fw/QuillLogger.hpp>

#include "FixOrderLimits.hpp"
#include "MemberReportSource.hpp"
#include "ReportSeries.hpp"
#include "ReportsNotYetTaken.hpp"
#include "SeqNumRanges.hpp"
#include "SessionThrottles.hpp"
#include <FixParser.hpp>
#include <FixSerialiser.hpp>
#include <FixSessionLayer.hpp>
#include <SessionLayerOwnerInterface.hpp>
#include <SessionLayerSettings.hpp>

#include <venue_messages.hpp>

namespace fix_order_gateway {

using fix_session::FixParser;

/**
 * @brief Holds the state for a single active FIX 5.0SP2 / FIXT 1.1 session.
 *
 * One FixSession is created per accepted inbound connection and destroyed
 * when the connection is lost. It owns the FixParser for that connection's
 * TCP stream -- parsers are stateful (they accumulate bytes between recv()
 * calls) so each connection must have its own independent instance.
 *
 * The session layer -- the logon, the sequence numbers in both directions, heartbeats, test
 * requests, logout and resends -- is the shared fix_session::FixSessionLayer held in `layer`.
 * What is here besides is what only an order entry gateway keeps: authentication, the binding
 * to the sequencer, the record of which numbers held a report, the resend's request to the
 * sequencer, cancel-on-disconnect and throttles. See docs/fix/session_layer.md.
 *
 * Sequence numbers do not start again at 1 on each new connection. The venue remembers where
 * a session's numbering had reached and hands it back when a gateway binds the session, so
 * a reconnect continues the member's numbering rather than restarting it -- including a
 * reconnect to a different gateway instance, which is the case it exists for. A member that
 * wants to start again says so with ResetSeqNumFlag=Y on its Logon, and that is honoured.
 *
 * What is deliberately NOT held here is a store of the messages sent. Recovering them is the
 * sequencer's job, from its WAL, because the reports may have been sent by a different
 * instance of this gateway entirely. See docs/availability/gateway_ha.md.
 */
struct FixSession {
    /**
     * @brief Constructs a FixSession for the given connection.
     *
     * @param[in] id            The ConnectionID assigned by the reactor.
     * @param[in] logger        Logger instance. Must outlive this object.
     * @param[in] on_message    Called by the parser for each valid FIX message.
     * @param[in] on_reject     Called for a well-framed message that fails validation.
     * @param[in] layer_owner   What the session layer asks of the gateway. Must outlive this object.
     * @param[in] serialiser    Writes the session layer's messages. Must outlive this object.
     * @param[in] layer_settings The session layer's settings.
     */
    FixSession(pubsub_itc_fw::ConnectionID id, pubsub_itc_fw::QuillLogger& logger, FixParser::MessageCallback on_message, FixParser::RejectCallback on_reject,
               fix_session::SessionLayerOwnerInterface& layer_owner, const fix_session::FixSerialiser& serialiser,
               const fix_session::SessionLayerSettings& layer_settings)
        : connection_id(id), parser(logger, std::move(on_message), std::move(on_reject)), layer(id, layer_owner, serialiser, logger, layer_settings) {}

    // Not copyable -- FixParser holds a std::function (non-copyable).
    FixSession(const FixSession&) = delete;
    FixSession& operator=(const FixSession&) = delete;

    // Move-constructible for unordered_map insertion. Not move-assignable: FixParser holds a reference to its logger.
    FixSession(FixSession&&) = default;
    FixSession& operator=(FixSession&&) = delete;

    // Identity

    pubsub_itc_fw::ConnectionID connection_id;

    // Parser -- one per connection.
    //
    // The parser itself is stateless (no internal accumulation buffer).
    // Partial-message bytes are preserved in the connection's MirroredBuffer by
    // committing only fully consumed bytes after each call to feed(). A separate
    // parser per connection is still required because each connection has its own
    // MirroredBuffer and its own in-flight partial message state.

    FixParser parser;

    /// The session layer of this connection: the logon, both directions' numbering, and resends.
    fix_session::FixSessionLayer layer;

    // Session state

    /**
     * @brief True once the inbound byte stream has been verified to start
     *        with the expected FIX preamble (8=FIXT.1.1<SOH>).
     *
     * Checked in on_raw_socket_message() before bytes are fed to the parser.
     * A connection whose first bytes do not match the preamble is disconnected
     * immediately without any FIX-level response.
     */
    bool preamble_verified{false};

    /**
     * @brief This comp id's cancel-on-disconnect settings, from AuthenticationResult.
     *
     * Empty means the member has no stored preference and the gateway's own
     * [cancel_on_disconnect] configuration applies. That is not the same as false or zero:
     * an operator who raises the venue-wide window must not have to revisit every member,
     * so silence stays distinguishable from a deliberate value the whole way from the
     * database column to this struct.
     */
    std::optional<bool> cancel_on_disconnect_enabled;
    std::optional<int32_t> cancel_on_disconnect_grace_period_seconds;

    /**
     * @brief This session's limits on new orders, amends and cancels per second.
     *
     * Created from the comp id's limits on AuthenticationResult when the logon is granted, and
     * fixed for as long as the session is open. Until then it has no limits, which does not
     * matter because no order is accepted before the logon. See docs/venue/gateway_throttles.md.
     */
    fix_common::SessionThrottles throttles;

    /**
     * @brief True while a SCRAM-SHA-256 authentication exchange is in progress
     *        for this session. The FIX session is not established until the
     *        exchange completes with Granted and the ServerSignature is verified.
     */
    bool auth_pending{false};

    /** @brief Client nonce generated by the gateway for this session's SCRAM exchange. */
    std::vector<uint8_t> scram_client_nonce;

    /** @brief Expected ServerSignature computed locally; verified against the AuthenticationResult. */
    std::vector<uint8_t> scram_expected_server_signature;

    /**
     * @brief Password extracted from tag 554 of the inbound Logon message.
     *
     * Held only for the duration of the SCRAM exchange: zeroed and cleared as
     * soon as the AuthenticationProof has been sent.  Never logged.
     */
    std::string client_password;

    /**
     * @brief True between binding the session and hearing where its numbering stands.
     *
     * The Logon reply is a numbered message, so it cannot be sent until the venue has said
     * what number it should carry. Between those two points the session is authenticated but
     * not yet established, and nothing may be sent to the member.
     */
    bool awaiting_sequence_state{false};
    // The deadline for hearing where the session's numbering stands, in the gateway's table of session deadlines.
    pubsub_itc_fw::DeadlineID sequence_state_deadline{};
    /// Whether the sequencer reported the session's numbering before it was opened, for the test event that says so.
    bool numbering_confirmed_by_sequencer{false};

    /**
     * @brief The gateway's side of a resend in progress for this session, if any.
     *
     * A member that has missed reports asks for them with a ResendRequest, and the session layer
     * asks the gateway for them. They come back from the sequencer asynchronously -- they are in
     * its WAL, not in this process, because a gateway holds no store of what it has sent and the
     * gateway that sent them may not even be this one.
     *
     * Live reports arriving mid-resend must not be interleaved with the replayed ones: the
     * member is being handed a numbered sequence, and a live report slotted into the middle
     * of it would take a sequence number the resend still needs. So they are held in
     * deferred_execution_reports until the replay ends, then delivered in order behind it.
     * The window is short -- one round trip to the sequencer -- but it is not zero.
     */
    int64_t replay_request_id{0};
    /// The sequencer connection whose answer the resend is taking, set by the first record or
    /// completion for the current request that is not a decline. Records and completions for the
    /// same request on any other connection are ignored, so two answers can never be mixed on the
    /// member's numbers (BUG-0148). Not valid until an answer has begun.
    pubsub_itc_fw::ConnectionID replay_answer_from{};
    /// A resend asks the sequencer for the reports of one series at a time (fix_common::SeqNumRange). This is the number the next
    /// report of the answer goes on, or, between two requests, the first number still to be asked for.
    int32_t replay_next_seq_num{0};
    /// The last number asked for in the current request.
    int32_t replay_request_to_seq_num{0};
    /// How many reports this resend has sent the member again, over all its requests.
    int32_t replay_reports_placed{0};

    /// Whether the member's reports are live or come from the leading sequencer's WAL, and which connection's are passed on.
    fix_common::MemberReportSource report_source;

    /// How many reports the member's connection may not have taken yet.
    fix_common::ReportsNotYetTaken reports_not_yet_taken;

    /// The batches of reports the leading sequencer has sent for this member from its WAL (MemberBatchEnd) that it has yet to
    /// be told the member's connection has taken. It is told when everything waiting for the connection has been written.
    std::vector<pubsub_itc_fw_app::MemberBatchTaken> batches_to_confirm;

    /**
     * @brief Which of this session's outbound numbers held an execution report.
     *
     * A resend places the reports from the sequencer's WAL back on the numbers they were first
     * sent on, and the WAL holds reports and nothing else. Every other message the member was sent -- a Logon,
     * a heartbeat, a reject, a report this gateway synthesised for an order the sequencer never
     * saw -- took a number in that range and cannot be produced again, so those numbers are
     * gap-filled instead. This says which they are; a number not covered here is gap-filled,
     * and it makes no difference whether that is because nothing replayable was there or
     * because the venue no longer remembers back that far.
     *
     * Seeded from SessionBoundAck rather than accumulated here from scratch, which is the
     * point: a resend is served by whichever instance holds the session now, and after a
     * failover that is not the instance that sent the messages being asked about. The
     * sequencer holds the record across that change, as it holds the session's outbound number.
     *
     * Reported onward on SessionSequenceUpdate and SessionUnbound, from
     * report_seq_nums_shipped_to, so an update carries what has happened since the last one
     * rather than the session's whole history.
     *
     * See docs/availability/resend_provenance.md, and BUG-0051 for what refilling every number
     * with a report instead does to a member.
     */
    std::vector<fix_common::SeqNumRange> report_seq_nums;
    /// Whether each report sent is the member's next one in the WAL after the last, which is recorded with its number.
    fix_common::ReportSeries report_series;
    fix_common::SeriesStep report_series_step{fix_common::SeriesStep::Starts};
    /// Highest number already reported to the sequencer; where the next update starts.
    int report_seq_nums_shipped_to{0};
    /// Whether the sequencer's answer to the resend was cut short at its cap on records, and the last record it sent.
    bool replay_truncated{false};
    int64_t replay_last_seq_no{0};
    /// An ExecutionReport that arrived live while a resend was running, delivered once it ends.
    struct DeferredReport {
        std::vector<uint8_t> payload; ///< The encoded report, or the encoded CommandRefused when is_refusal is true.
        int64_t log_seq_no{0};        ///< Its sequence number in the sequencer's log.
        bool possible_repeat{false};  ///< Written as PossResend.
        /// The sequencer's refusal of one of the member's commands, held as a report is: whatever is sent to the member
        /// during a resend takes a number the resend still needs (docs/bug_list.md, BUG-0290).
        bool is_refusal{false};
        int sequencer_connection{0}; ///< The sequencer connection it arrived on, and the leader's epoch then (fix_common::ReportSeries).
        int32_t leader_epoch{0};
    };
    std::vector<DeferredReport> deferred_execution_reports;
    /// How many of those are execution reports, and their size in bytes, which are limited as what waits for the member's connection is.
    int64_t deferred_reports{0};
    int64_t deferred_report_bytes{0};
    /// Discards the execution reports held during a resend, which are in the WAL, and keeps the refusals, which are not.
    void discard_deferred_reports() {
        deferred_execution_reports.erase(
            std::remove_if(deferred_execution_reports.begin(), deferred_execution_reports.end(), [](const DeferredReport& held) { return !held.is_refusal; }),
            deferred_execution_reports.end());
        deferred_reports = 0;
        deferred_report_bytes = 0;
    }

    /**
     * @brief The sequencer log sequence number of the last execution report delivered to this
     * member. Reported to the sequencers when the session unbinds and in each sequence update, so
     * that the reports produced after it, while the member is away, are delivered when it binds again
     * (R-0005, docs/bug_list.md BUG-0088).
     */
    int64_t last_report_delivered{0};

    /**
     * @brief Counter for generating unique OrderID values for this session.
     */
    int order_id_counter{1};

    /**
     * @brief Counter for generating unique ExecID values for this session.
     */
    int exec_id_counter{1};

    // Raw-bytes commit bookkeeping
    //
    // Each on_raw_socket_message event carries:
    //   - payload() and payload_size() -- the bytes currently visible in
    //     the MirroredBuffer, starting at the tail_position recorded at
    //     enqueue time. payload_size() is CUMULATIVE: if the reactor reads
    //     more data before a previous commit_raw_bytes has been processed,
    //     the next event reports a larger size that INCLUDES the bytes
    //     already handed to the application.
    //   - tail_position() -- the MirroredBuffer tail at enqueue time.
    //
    // The receiver must consume and commit only the bytes that have not yet
    // been seen. A naive "compare tail_position to last_seen_tail" approach
    // is NOT sufficient, because the tail can advance partially (one of our
    // earlier commits has landed but the next one hasn't) while we have
    // already fed bytes past the new tail to the parser.
    //
    // The correct invariant is in absolute byte-stream offsets:
    //
    //   absolute_head_seen_      = max(event_tail_position + event_payload_size)
    //                              across all events seen
    //   absolute_bytes_committed_ = sum of all bytes asked to commit
    //
    // On each event:
    //   1. Update absolute_head_seen_ from the event.
    //   2. The bytes to consume = absolute_head_seen_ - absolute_bytes_committed_.
    //   3. They live at offset (absolute_bytes_committed_ - event_tail_position)
    //      within the visible window starting at message.payload().
    //   4. Feed those bytes to the parser and commit them. Update
    //      absolute_bytes_committed_.
    //
    // For the bursts this gateway sees (a single member's client, at most about 64 KB of
    // unacknowledged FIX text), these counters do not overflow and the
    // MirroredBuffer never wraps in the absolute byte-offset sense, so this
    // simple linear math works. If wrap-around becomes possible in future,
    // the trackers need a modulo-aware comparison.
    int64_t absolute_head_seen_{0};
    int64_t absolute_bytes_committed_{0};

    // The deadline that bounds the wait for the authentication service, in the gateway's table of session deadlines
    // (default-constructed while nothing is waited for).
    pubsub_itc_fw::DeadlineID scram_auth_deadline{};
};

} // namespaces

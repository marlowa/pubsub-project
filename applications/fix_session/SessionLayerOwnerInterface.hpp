#pragma once

// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <chrono>
#include <cstdint>
#include <string>
#include <string_view>

#include <pubsub_itc_fw/DeadlineID.hpp>

#include <ResendSummary.hpp>

namespace fix_session {

class FixSessionLayer;

/**
 * @brief What a FixSessionLayer asks of the program that owns its connection.
 *
 * The class carries out the FIXT.1.1 session layer, and everything it cannot do without knowing the program is asked
 * for here: sending bytes, closing the connection, timers, keeping the session's numbers, finding the messages to
 * send again, and authenticating a Logon. docs/fix/session_layer.md, section 3, says what each of the two programs
 * that use it does for each.
 *
 * Every function is given the session it is asked about, so that one owner serves all of its sessions.
 */
class SessionLayerOwnerInterface {
  public:
    virtual ~SessionLayerOwnerInterface() = default;

    /// Sends the bytes of one whole FIX message on the session's connection.
    virtual void send_bytes(FixSessionLayer& session, std::string_view wire) = 0;

    /// Closes the session's connection. The program learns that it has gone in the usual way, and destroys the session.
    virtual void close_connection(FixSessionLayer& session, const std::string& reason) = 0;

    /// Adds a deadline of @p session's, @p delay from now. When it passes, the program hands it to the session's
    /// FixSessionLayer::on_deadline. A deadline rather than a timer, because sessions come and go during the day and a
    /// thread creates its timers only while it initialises (pubsub_itc_fw::DeadlineTable).
    [[nodiscard]] virtual pubsub_itc_fw::DeadlineID add_session_deadline(FixSessionLayer& session, std::chrono::milliseconds delay) = 0;

    /// Removes a deadline added by add_session_deadline. One that has passed or been removed, or a default-constructed
    /// id, is ignored.
    virtual void remove_session_deadline(pubsub_itc_fw::DeadlineID deadline) = 0;

    /// The time by the wall clock, in nanoseconds since the epoch.
    [[nodiscard]] virtual int64_t wall_clock_now_ns() = 0;

    /**
     * @brief Notes that @p seq_num has been given to a message about to be sent.
     *
     * @param[in] record The program's own identifier for what the message carried, so that a resend can find it again;
     *                   0 for a message that cannot be sent again, which every message the class writes itself is.
     * @return False if the number could not be kept. The class then sends nothing more on this session.
     */
    [[nodiscard]] virtual bool note_outbound_used(FixSessionLayer& session, int32_t seq_num, int64_t record) = 0;

    /// Notes the number now expected next from the far side. Returns false if it could not be kept, as above.
    [[nodiscard]] virtual bool note_expected_inbound(FixSessionLayer& session, int32_t expected) = 0;

    /// Whether the message that was sent on @p seq_num can be sent again. A number for which it cannot is gap-filled.
    [[nodiscard]] virtual bool can_send_again(FixSessionLayer& session, int32_t seq_num) = 0;

    /**
     * @brief The far side has asked for messages again: find the ones that can be sent again, from the first.
     *
     * The program places each on its number with FixSessionLayer::next_resend_number and send_resent, and calls
     * FixSessionLayer::finish_resend when there are no more. It may do so later, when they arrive from elsewhere.
     *
     * @param[in] begin_seq_no The first number asked for.
     * @param[in] end_seq_no   The EndSeqNo the far side sent, 0 meaning everything from begin_seq_no on. The range
     *                         actually sent again is FixSessionLayer::resend_begin() to resend_end().
     */
    virtual void fetch_for_resend(FixSessionLayer& session, int32_t begin_seq_no, int32_t end_seq_no) = 0;

    /// The session is open: its Logon reply has been sent, and the program may send it application messages.
    virtual void on_session_open(FixSessionLayer& session) = 0;

    /// The resend has ended. Messages the program held while it was being answered may be sent now.
    virtual void on_resend_ended(FixSessionLayer& session, const ResendSummary& summary) = 0;

    /// A gap in the far side's numbers has opened or closed on this session.
    virtual void on_inbound_gap_changed(FixSessionLayer& session) = 0;

    /// A SequenceReset with GapFillFlag = Y has been sent on this session in answer to a resend request.
    virtual void on_gap_fill_sent(FixSessionLayer& session) = 0;
};

} // namespaces

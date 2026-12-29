#pragma once

// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include "FixMessage.hpp"
#include "FixSerialiser.hpp"
#include "SessionLayerOwnerInterface.hpp"
#include "SessionLayerSettings.hpp"

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <fix_codec/FixReject.hpp>
#include <pubsub_itc_fw/ConnectionID.hpp>
#include <pubsub_itc_fw/DeadlineID.hpp>
#include <pubsub_itc_fw/QuillLogger.hpp>

namespace fix_session {

/**
 * @brief The FIXT.1.1 session layer of one connection: the logon, the checks of each inbound sequence number, the
 *        answers to heartbeats, test requests, logouts and resend requests, and the numbering of what is sent.
 *
 * One exists for each connection from its first bytes. The program reads the bytes and runs the parser, and hands
 * each message to on_message, or to on_rejected_message if the parser refused it. What the class cannot do itself it
 * asks of its SessionLayerOwnerInterface. docs/fix/session_layer.md describes the division of work.
 */
class FixSessionLayer {
  public:
    /// What the program is to do with a message after the class has looked at it.
    enum class Disposition : uint8_t {
        Handled,       ///< The session layer has dealt with it, or discarded it. Nothing for the program to do.
        LogonReceived, ///< A Logon: the program authenticates it, then calls open or refuse_logon.
        ForProgram,    ///< An application message, in sequence: the program acts on it.
    };

    /**
     * @brief Creates the session layer of a new connection, and starts its logon timeout.
     *
     * @param[in] connection_id The connection.
     * @param[in] owner         The program. Must outlive this object.
     * @param[in] serialiser    Writes the messages the class sends. Must outlive this object.
     * @param[in] logger        Must outlive this object.
     * @param[in] settings      The settings the program uses for every session.
     */
    ~FixSessionLayer() = default;

    FixSessionLayer(pubsub_itc_fw::ConnectionID connection_id, SessionLayerOwnerInterface& owner, const FixSerialiser& serialiser,
                    pubsub_itc_fw::QuillLogger& logger, const SessionLayerSettings& settings);

    FixSessionLayer(const FixSessionLayer&) = delete;
    FixSessionLayer& operator=(const FixSessionLayer&) = delete;
    // Move-constructible, so that a program can keep its sessions in a map by value. Not move-assignable: it holds
    // references.
    FixSessionLayer(FixSessionLayer&&) = default;
    FixSessionLayer& operator=(FixSessionLayer&&) = delete;

    /**
     * @brief Places a message the parser accepted, and acts on it if it is a session-level message.
     *
     * @param[in] message The message. Its fields are not kept beyond this call.
     * @return What the program is to do with it.
     */
    [[nodiscard]] Disposition on_message(const ParsedFixMessage& message);

    /**
     * @brief Places a message the parser refused, and answers it with a session-level Reject (MsgType 3) if the
     *        session is open, or ends the connection if it is not.
     */
    void on_rejected_message(const ParsedFixMessage& message, const fix_codec::FixReject& reject);

    /**
     * @brief Opens a session whose Logon the program has accepted, with the numbering the program has found for it.
     *
     * Judges the Logon's own MsgSeqNum against @p expected_inbound first: a number below it, not marked PossDupFlag,
     * ends the session instead. Otherwise sends the Logon reply, tells the program the session is open, and, if the
     * Logon's number was above the one expected, asks for the messages missing.
     *
     * @param[in] next_outbound    The number the next message sent is to carry.
     * @param[in] expected_inbound The number expected next from the far side, not counting the Logon.
     */
    void open(int32_t next_outbound, int32_t expected_inbound);

    /// Refuses a Logon: sends a Logout carrying @p text and closes the connection, logging @p reason.
    void refuse_logon(const std::string& text, const std::string& reason);

    /// Ends the session: sends a Logout carrying @p text at once, even during a resend, and closes the connection.
    void end(const std::string& text, const std::string& reason);

    /**
     * @brief Numbers and sends a message the program has built, or holds it until a resend ends.
     *
     * @return False if nothing more can be sent on this session.
     */
    bool send(const FixMessage& message);

    /**
     * @brief Sends a message the program has encoded itself, on the number next_outbound() gave.
     *
     * Not to be called while a resend is being answered: the program holds its own messages until it ends.
     *
     * @param[in] wire   The encoded message, carrying next_outbound() as its MsgSeqNum.
     * @param[in] record The program's identifier for what it carried, given to note_outbound_used; 0 for none.
     * @return False if the number could not be kept, and the message was not sent.
     */
    bool send_encoded(std::string_view wire, int64_t record);

    /**
     * @brief The number on which the program is to place the next message it sends again, gap-filling the numbers
     *        before it that cannot be sent again.
     *
     * @param[in] at The number the message was sent on, when the program knows it. Without it, the next number from
     *               where the resend has reached that SessionLayerOwnerInterface::can_send_again accepts.
     * @return The number to encode the message with, and give to send_resent; nothing if the message falls outside
     *         what is being sent again, in which case it is not sent.
     */
    [[nodiscard]] std::optional<int32_t> next_resend_number(std::optional<int32_t> at = std::nullopt);

    /// Sends a message the program has encoded on the number next_resend_number gave.
    void send_resent(std::string_view wire);

    /// Ends the resend: gap-fills what is left of the range, then sends what was held while it was answered.
    void finish_resend(int64_t messages_sent_again);

    /// Handles a deadline of this session's that has passed. Returns false if the deadline is not one the session is
    /// waiting for.
    bool on_deadline(pubsub_itc_fw::DeadlineID deadline);

    /// Removes the deadlines the session is waiting for, for a connection that has gone.
    void remove_deadlines();

    /// For a program that stops reading from the far side for a while: called before on_deadline while it does, so that the
    /// far side's silence, which then says nothing about it, is not held against it.
    void do_not_count_silence() {
        seconds_since_received_ = 0;
        test_request_outstanding_ = false;
    }

    [[nodiscard]] const pubsub_itc_fw::ConnectionID& connection_id() const {
        return connection_id_;
    }
    /// The SenderCompID of the far side's Logon; empty until a Logon has arrived.
    [[nodiscard]] const std::string& comp_id() const {
        return comp_id_;
    }
    /// True from the Logon reply until the session ends.
    [[nodiscard]] bool is_open() const {
        return state_ == State::Open;
    }
    /// True once a Logon has been received and before the session has been opened or refused.
    [[nodiscard]] bool logon_pending() const {
        return state_ == State::LogonReceived;
    }
    /// True if the session was open when the far side sent a Logout.
    [[nodiscard]] bool ended_by_logout() const {
        return ended_by_logout_;
    }
    /// The HeartBtInt of the far side's Logon: the seconds after which each side sends a Heartbeat if it has sent nothing
    /// else. Zero turns heartbeats and test requests off.
    [[nodiscard]] int heartbeat_interval_seconds() const {
        return heartbeat_interval_seconds_;
    }
    /// Whether the Logon carried ResetSeqNumFlag = Y.
    [[nodiscard]] bool reset_requested() const {
        return reset_requested_;
    }
    /// The number the next new message sent will carry. During a resend, the number after the range being resent.
    [[nodiscard]] int32_t next_outbound() const {
        return next_outbound_;
    }
    /// The number expected next from the far side.
    [[nodiscard]] int32_t expected_inbound() const {
        return expected_inbound_;
    }
    /// True while the far side has skipped numbers and has not yet sent them.
    [[nodiscard]] bool inbound_gap_open() const {
        return inbound_gap_open_;
    }
    /// When the open gap began, by the wall clock in nanoseconds since the epoch; meaningful only while one is open.
    [[nodiscard]] int64_t inbound_gap_opened_at_ns() const {
        return inbound_gap_opened_at_ns_;
    }
    /// True while a resend request from the far side is being answered.
    [[nodiscard]] bool resending() const {
        return resending_;
    }
    /// The number the resend has reached: the next one to be sent again or gap-filled.
    [[nodiscard]] int32_t resend_position() const {
        return resend_position_;
    }
    /// The last number being sent again.
    [[nodiscard]] int32_t resend_end() const {
        return resend_end_;
    }
    /// Whether a message placed on @p seq_num is one the far side has had before, and so carries PossDupFlag = Y.
    [[nodiscard]] bool sent_before(int32_t seq_num) const {
        return seq_num < next_outbound_;
    }

  private:
    enum class State : uint8_t {
        AwaitingLogon, ///< Connected; no Logon yet.
        LogonReceived, ///< The program is authenticating the Logon.
        Open,          ///< The Logon reply has been sent.
        Closed,        ///< Ended, refused, or unable to keep its numbers; nothing more is done.
    };
    enum class LogonSequence : uint8_t { Proceed, ProceedThenAskForGap, EndSession };
    /// What kind of inbound message is being placed, which decides what is done with it when a gap is open.
    enum class InboundKind : uint8_t {
        SessionLevel, ///< Heartbeat, TestRequest, ResendRequest or SequenceReset: acted on even during a gap.
        Application,  ///< Anything else the parser accepted: waits while a gap is open.
        Rejected,     ///< A message the parser refused: answered with a Reject once placed.
    };

    // Places an inbound message against the number expected. Returns whether it may be acted on.
    bool place_inbound(const ParsedFixMessage& message, InboundKind kind);
    void on_logon(const ParsedFixMessage& message);
    void on_resend_request(const ParsedFixMessage& message);
    void reset_inbound_sequence(const ParsedFixMessage& message);
    // Moves the number expected to the message's NewSeqNo, or answers with a Reject one that would move it back.
    void advance_expected_inbound(const ParsedFixMessage& message, std::string_view what);
    bool set_expected_inbound(int32_t expected);
    void close_gap_if_passed(std::string_view how);
    void request_missing_messages(int32_t revealed_by_seq_num);
    void send_resend_request();
    void retry_or_abandon_resend_request();
    void end_on_sequence_error(int32_t received_seq_num);
    LogonSequence judge_logon_sequence();
    void send_reject(const ParsedFixMessage& message, const fix_codec::FixReject& reject);
    void send_gap_fill(int32_t new_seq_no);
    // Numbers and sends at once, even during a resend.
    bool send_now(const FixMessage& message);
    // Hands bytes to the program to send, and notes that something has been sent.
    void write(std::string_view wire);
    // Notes that something has been received from the far side.
    void note_received();
    // Once a second while the session is open: a Heartbeat after an interval with nothing sent, a TestRequest after an
    // interval and a fifth with nothing received, and the end of the session if the TestRequest is not answered.
    void on_liveness_tick();
    void close(const std::string& reason);

    pubsub_itc_fw::ConnectionID connection_id_;
    SessionLayerOwnerInterface& owner_;
    const FixSerialiser& serialiser_;
    pubsub_itc_fw::QuillLogger& logger_;
    SessionLayerSettings settings_;

    State state_{State::AwaitingLogon};
    std::string comp_id_;
    int heartbeat_interval_seconds_{30};
    int32_t logon_seq_num_{0};
    bool logon_poss_dup_{false};
    bool reset_requested_{false};
    bool ended_by_logout_{false};
    pubsub_itc_fw::DeadlineID logon_deadline_{};

    int32_t next_outbound_{1};
    int32_t expected_inbound_{1};

    // A gap in what the far side sent. It stays open until the number expected has passed the number that revealed it,
    // not merely until one message arrives in sequence: the first message of the far side's resend is in sequence, and
    // closing on it would ask a second time for a gap the far side is still filling.
    bool inbound_gap_open_{false};
    int64_t inbound_gap_opened_at_ns_{0};
    int32_t inbound_gap_through_{0};
    int resend_requests_sent_{0};
    pubsub_itc_fw::DeadlineID resend_request_deadline_{};
    // Whether the far side is still there, counted in whole seconds by a deadline that passes once a second.
    pubsub_itc_fw::DeadlineID liveness_deadline_{};
    int seconds_since_sent_{0};
    int seconds_since_received_{0};
    bool test_request_outstanding_{false};
    int seconds_since_test_request_{0};

    // A resend request from the far side being answered: the numbers from resend_position_ to resend_end_ are being
    // sent again or gap-filled, and every new message waits in held_ until they have been.
    bool resending_{false};
    int32_t resend_begin_{0};
    int32_t resend_position_{0};
    int32_t resend_end_{0};
    std::vector<FixMessage> held_;
};

} // namespaces

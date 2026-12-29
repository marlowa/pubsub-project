// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include "FixSessionLayer.hpp"
#include "FixMessage.hpp"
#include "FixSerialiser.hpp"
#include "InboundSequence.hpp"
#include "ResendSummary.hpp"
#include "SessionLayerOwnerInterface.hpp"
#include "SessionLayerSettings.hpp"

#include <algorithm>
#include <array>
#include <charconv>
#include <chrono>
#include <cstdint>
#include <optional>
#include <string_view>
#include <system_error>
#include <vector>

#include <fmt/format.h>

#include <fix_codec/FixReject.hpp>
#include <fix_codec/fix_dictionary.hpp>

#include <ConnectionInactivityLimit.hpp>

#include <pubsub_itc_fw/ConnectionID.hpp>
#include <pubsub_itc_fw/FwLogLevel.hpp>
#include <pubsub_itc_fw/LoggingMacros.hpp>
#include <pubsub_itc_fw/QuillLogger.hpp>

namespace fix_session {

namespace {

// How often an open session counts the seconds since it last sent and last received anything.
constexpr std::chrono::milliseconds liveness_tick{1000};

bool is_yes(std::string_view flag) {
    return flag == "Y" || flag == "y";
}

// Reads @p field as a number, leaving @p number as it was if the field is empty or not a number.
void read_number(std::string_view field, int& number) {
    if (!field.empty()) {
        std::from_chars(field.data(), field.data() + field.size(), number);
    }
}

// Reads @p field into @p number if all of it is a number greater than zero. @return Whether it was.
bool is_whole_number_above_zero(std::string_view field, int& number) {
    int read = 0;
    const auto [stopped_at, error] = std::from_chars(field.data(), field.data() + field.size(), read);
    if (error != std::errc{} || stopped_at != field.data() + field.size() || read <= 0) {
        return false;
    }
    number = read;
    return true;
}

} // namespaces

FixSessionLayer::FixSessionLayer(pubsub_itc_fw::ConnectionID connection_id, SessionLayerOwnerInterface& owner, const FixSerialiser& serialiser,
                                 pubsub_itc_fw::QuillLogger& logger, const SessionLayerSettings& settings)
    : connection_id_(connection_id), owner_(owner), serialiser_(serialiser), logger_(logger), settings_(settings) {
    logon_deadline_ = owner_.add_session_deadline(*this, std::chrono::duration_cast<std::chrono::milliseconds>(settings_.logon_timeout));
}

FixSessionLayer::Disposition FixSessionLayer::on_message(const ParsedFixMessage& message) {
    if (state_ == State::Closed) {
        return Disposition::Handled;
    }
    note_received();
    const std::string_view type = message.msg_type();

    // A SequenceReset that is not a gap fill resets the far side's numbering. FIXT.1.1 says its own MsgSeqNum is
    // ignored and NewSeqNo is expected next, so it is not placed like other messages.
    if (type == MsgType::SequenceReset && state_ == State::Open && !is_gap_fill(message)) {
        reset_inbound_sequence(message);
        return Disposition::Handled;
    }

    // Every message after the Logon is placed before anything else is done with it, so that nothing reaches a handler
    // without its place in the far side's stream being decided first. The Logon is judged later, in open, because when
    // it arrives the number to expect is not yet known.
    //
    // The session-level messages are acted on even while a gap is open. The gap is held open so that a cancel cannot
    // overtake the order it cancels; none of these is an order or a cancel, and holding them back breaks the recovery
    // the gap is waiting for. Held back, a far side recovering a gap sees silence, sends a TestRequest, gets no answer
    // and ends the session. And its own ResendRequest is numbered above what is expected, by definition during a gap,
    // so discarding it would leave each side waiting for the other. Logout is not among them: it ends a session, so a
    // badly numbered one is questioned like any other message.
    const bool session_level = type == MsgType::Heartbeat || type == MsgType::TestRequest || type == MsgType::ResendRequest || type == MsgType::SequenceReset;
    const InboundKind kind = session_level ? InboundKind::SessionLevel : InboundKind::Application;
    if (type != MsgType::Logon && state_ == State::Open && !place_inbound(message, kind)) {
        return Disposition::Handled;
    }

    if (type == MsgType::Logon) {
        if (state_ != State::AwaitingLogon) {
            PUBSUB_LOG(logger_, pubsub_itc_fw::FwLogLevel::Info, "{}: connection {} comp_id='{}' sent a second Logon -- ignored", settings_.log_name,
                       connection_id_.get_value(), comp_id_);
            return Disposition::Handled;
        }
        on_logon(message);
        return state_ == State::LogonReceived ? Disposition::LogonReceived : Disposition::Handled;
    }
    if (state_ != State::Open) {
        PUBSUB_LOG(logger_, pubsub_itc_fw::FwLogLevel::Info, "{}: connection {} ({}) MsgType='{}' before Logon -- disconnecting", settings_.log_name,
                   connection_id_.get_value(), connection_id_.service_name(), type);
        close("first message was not Logon");
        return Disposition::Handled;
    }
    if (type == MsgType::Heartbeat) {
        // Not answered: a Heartbeat answers a TestRequest, or says the far side is there, and needs no reply. Receiving
        // it is enough, and has been noted. Each side sends its own when it has sent nothing for the interval.
        PUBSUB_LOG(logger_, pubsub_itc_fw::FwLogLevel::Debug, "{}: connection {} Heartbeat", settings_.log_name, connection_id_.get_value());
        return Disposition::Handled;
    }
    if (type == MsgType::TestRequest) {
        PUBSUB_LOG(logger_, pubsub_itc_fw::FwLogLevel::Info, "{}: connection {} TestRequest", settings_.log_name, connection_id_.get_value());
        FixMessage reply;
        reply.set(Tag::MsgType, MsgType::Heartbeat);
        reply.set(Tag::TestReqID, message.get(Tag::TestReqID));
        send(reply);
        return Disposition::Handled;
    }
    if (type == MsgType::Logout) {
        PUBSUB_LOG(logger_, pubsub_itc_fw::FwLogLevel::Info, "{}: connection {} Logout: {}", settings_.log_name, connection_id_.get_value(),
                   message.get(Tag::Text));
        FixMessage reply;
        reply.set(Tag::MsgType, MsgType::Logout);
        send_now(reply);
        // The far side has said what it wants. The FIX gateway reads this to cancel the member's orders at once rather
        // than waiting out a reconnection it is not going to make.
        ended_by_logout_ = true;
        close("client sent Logout");
        return Disposition::Handled;
    }
    if (type == MsgType::ResendRequest) {
        on_resend_request(message);
        return Disposition::Handled;
    }
    if (type == MsgType::SequenceReset) {
        // A gap fill, already acted on where its number was placed: it changes nothing but the numbering.
        return Disposition::Handled;
    }
    return Disposition::ForProgram;
}

void FixSessionLayer::on_rejected_message(const ParsedFixMessage& message, const fix_codec::FixReject& reject) {
    if (state_ == State::Closed) {
        return;
    }
    note_received();
    // Placed here too, and first. A rejected message has still used its number, so a count that skipped this path
    // would sit below where the far side is and see gaps that are not there.
    if (state_ == State::Open && message.msg_type() != MsgType::Logon && !place_inbound(message, InboundKind::Rejected)) {
        return;
    }
    if (message.msg_type() == MsgType::Logon || state_ != State::Open) {
        std::array<char, 128> text{};
        PUBSUB_LOG(logger_, pubsub_itc_fw::FwLogLevel::Info,
                   "{}: connection {} MsgType='{}' failed FIX validation ({}) before session established -- disconnecting", settings_.log_name,
                   connection_id_.get_value(), message.msg_type(), reject.describe(text.data(), text.size()));
        close("message failed FIX validation");
        return;
    }
    send_reject(message, reject);
}

bool FixSessionLayer::place_inbound(const ParsedFixMessage& message, InboundKind kind) {
    switch (classify_inbound_sequence(expected_inbound_, message)) {
        case InboundSequence::InSequence:
            if (!set_expected_inbound(expected_inbound_ + 1)) {
                return false;
            }
            if (kind == InboundKind::SessionLevel && message.msg_type() == MsgType::SequenceReset) {
                // A gap fill, numbered where the run it fills begins. The numbers from its own up to NewSeqNo carried
                // nothing to act on, so the next message expected is NewSeqNo.
                advance_expected_inbound(message, "gap fill");
            }
            close_gap_if_passed("caught up to");
            return true; // a rejected message goes on to be answered with a Reject: it used its number
        case InboundSequence::Gap:
            request_missing_messages(inbound_seq_num_of(message));
            // A message that failed the checks is not answered with a Reject now. It comes again in the far side's
            // resend and is answered then, rather than in the same breath as asking for it to be sent again.
            return kind == InboundKind::SessionLevel;
        case InboundSequence::Duplicate:
            PUBSUB_LOG(logger_, pubsub_itc_fw::FwLogLevel::Debug,
                       "{}: connection {} discarding MsgType='{}' MsgSeqNum={} marked PossDupFlag -- already processed", settings_.log_name,
                       connection_id_.get_value(), message.msg_type(), inbound_seq_num_of(message));
            return false;
        case InboundSequence::TooLow:
            end_on_sequence_error(inbound_seq_num_of(message));
            return false;
        case InboundSequence::Unnumbered:
            // MsgSeqNum is a required header field, so only a message that failed the checks can arrive without one.
            // It is answered with a Reject, and the number expected does not move: it used some number, and which one
            // cannot be known. The next message reveals a gap and the resend repairs it.
            return kind == InboundKind::Rejected;
    }
    return false;
}

void FixSessionLayer::on_logon(const ParsedFixMessage& message) {
    owner_.remove_session_deadline(logon_deadline_);
    logon_deadline_ = pubsub_itc_fw::DeadlineID{};
    state_ = State::LogonReceived;
    comp_id_ = std::string(message.get(Tag::SenderCompID));
    // Kept, not judged: the number to expect is not known until the program has found the session's numbering, so
    // the Logon's own number is judged in open. See docs/fix/inbound_sequence_checking.md.
    logon_seq_num_ = inbound_seq_num_of(message);
    logon_poss_dup_ = is_yes(message.get(Tag::PossDupFlag));
    reset_requested_ = is_yes(message.get(Tag::ResetSeqNumFlag));
    const std::string_view heartbeat_interval = message.get(Tag::HeartBtInt);
    heartbeat_interval_seconds_ = 30;
    if (!heartbeat_interval.empty() && (!is_whole_number_above_zero(heartbeat_interval, heartbeat_interval_seconds_) ||
                                        heartbeat_interval_seconds_ >= fix_common::connection_inactivity_limit.count())) {
        // With no interval there would be no Heartbeats and no TestRequests, and nothing would show either side that the other's machine or
        // network had been lost. With an interval as long as the inactivity limit, the connection of a quiet member that is well would be closed.
        end(fmt::format("HeartBtInt must be a whole number of seconds, at least 1 and less than {}", fix_common::connection_inactivity_limit.count()),
            fmt::format("its Logon carried HeartBtInt '{}'", heartbeat_interval));
        return;
    }
    if (reset_requested_) {
        PUBSUB_LOG(logger_, pubsub_itc_fw::FwLogLevel::Info, "{}: connection {} Logon requests ResetSeqNumFlag=Y -- starting this session's numbering at 1",
                   settings_.log_name, connection_id_.get_value());
    }
}

void FixSessionLayer::reset_inbound_sequence(const ParsedFixMessage& message) {
    advance_expected_inbound(message, "SequenceReset");
    close_gap_if_passed("closed by a SequenceReset; the next MsgSeqNum expected is");
}

void FixSessionLayer::advance_expected_inbound(const ParsedFixMessage& message, std::string_view what) {
    const int32_t new_seq_no = new_seq_no_of(message);
    if (new_seq_no > expected_inbound_) {
        PUBSUB_LOG(logger_, pubsub_itc_fw::FwLogLevel::Info,
                   "{}: connection {} comp_id='{}' {} -- the next MsgSeqNum expected from the member moves from {} to {}", settings_.log_name,
                   connection_id_.get_value(), comp_id_, what, expected_inbound_, new_seq_no);
        static_cast<void>(set_expected_inbound(new_seq_no));
        return;
    }
    if (new_seq_no < expected_inbound_) {
        // The far side's numbering never goes back. FIXT.1.1 answers such a request with a session-level Reject, so that the far side knows it
        // was refused, and goes on with the numbers it had.
        PUBSUB_LOG(logger_, pubsub_itc_fw::FwLogLevel::Info,
                   "{}: connection {} comp_id='{}' {} asked for NewSeqNo={}, below the {} expected -- refused, since a member's numbering never goes back",
                   settings_.log_name, connection_id_.get_value(), comp_id_, what, new_seq_no, expected_inbound_);
        send_reject(message,
                    fix_codec::FixReject{fix_codec::RejectReason::ValueIsIncorrect, Tag::NewSeqNo, MsgType::SequenceReset, message.get(Tag::NewSeqNo)});
    }
}

bool FixSessionLayer::set_expected_inbound(int32_t expected) {
    expected_inbound_ = expected;
    if (!owner_.note_expected_inbound(*this, expected)) {
        state_ = State::Closed;
        return false;
    }
    return true;
}

void FixSessionLayer::close_gap_if_passed(std::string_view how) {
    if (!inbound_gap_open_ || expected_inbound_ <= inbound_gap_through_) {
        return;
    }
    inbound_gap_open_ = false;
    owner_.remove_session_deadline(resend_request_deadline_);
    resend_request_deadline_ = pubsub_itc_fw::DeadlineID{};
    owner_.on_inbound_gap_changed(*this);
    PUBSUB_LOG(logger_, pubsub_itc_fw::FwLogLevel::Info, "{}: connection {} comp_id='{}' the gap is closed -- {} MsgSeqNum={}", settings_.log_name,
               connection_id_.get_value(), comp_id_, how, std::max(inbound_gap_through_, expected_inbound_ - 1));
}

void FixSessionLayer::request_missing_messages(int32_t revealed_by_seq_num) {
    // Once for each gap, not once for each message. The far side's later messages go on arriving until it acts on the
    // request, and each looks like the same gap.
    if (inbound_gap_open_) {
        inbound_gap_through_ = std::max(inbound_gap_through_, revealed_by_seq_num);
        return;
    }
    inbound_gap_open_ = true;
    inbound_gap_opened_at_ns_ = owner_.wall_clock_now_ns();
    inbound_gap_through_ = revealed_by_seq_num;
    resend_requests_sent_ = 0;
    owner_.on_inbound_gap_changed(*this);

    PUBSUB_LOG(logger_, pubsub_itc_fw::FwLogLevel::Info,
               "{}: connection {} comp_id='{}' expected MsgSeqNum={} from the member and received {} -- messages are missing, asking for everything from {} "
               "on. No further orders from this member are processed until it answers",
               settings_.log_name, connection_id_.get_value(), comp_id_, expected_inbound_, revealed_by_seq_num, expected_inbound_);
    send_resend_request();
}

void FixSessionLayer::send_resend_request() {
    // EndSeqNo=0: everything from here on. The message that revealed the gap was discarded rather than held, so it
    // has to come again, and it will, in order behind what came before it.
    FixMessage request;
    request.set(Tag::MsgType, MsgType::ResendRequest);
    request.set(Tag::BeginSeqNo, expected_inbound_);
    request.set(Tag::EndSeqNo, 0);
    if (!send(request)) {
        return;
    }
    ++resend_requests_sent_;
    // Started every time, so that an unanswered request is bounded rather than waited on for ever.
    owner_.remove_session_deadline(resend_request_deadline_);
    resend_request_deadline_ =
        owner_.add_session_deadline(*this, std::chrono::duration_cast<std::chrono::milliseconds>(settings_.resend_request_retry_interval));
}

void FixSessionLayer::retry_or_abandon_resend_request() {
    if (!inbound_gap_open_ || state_ != State::Open) {
        return; // answered while the deadline was waited for
    }
    if (resend_requests_sent_ >= settings_.resend_requests_most) {
        PUBSUB_LOG(logger_, pubsub_itc_fw::FwLogLevel::Info,
                   "{}: connection {} comp_id='{}' asked {} times for everything from MsgSeqNum={} and was not answered in {}s -- ending the session. The "
                   "member reconnects against the numbering the venue still holds, so this is recoverable",
                   settings_.log_name, connection_id_.get_value(), comp_id_, resend_requests_sent_, expected_inbound_,
                   settings_.resend_request_retry_interval.count() * settings_.resend_requests_most);
        end(fmt::format("ResendRequest from {} unanswered after {} attempts", expected_inbound_, resend_requests_sent_), "ResendRequest unanswered");
        return;
    }
    PUBSUB_LOG(logger_, pubsub_itc_fw::FwLogLevel::Info,
               "{}: connection {} comp_id='{}' still waiting for MsgSeqNum={} after {}s -- asking again (attempt {} of {})", settings_.log_name,
               connection_id_.get_value(), comp_id_, expected_inbound_, settings_.resend_request_retry_interval.count(), resend_requests_sent_ + 1,
               settings_.resend_requests_most);
    send_resend_request();
}

void FixSessionLayer::end_on_sequence_error(int32_t received_seq_num) {
    // FIXT.1.1 treats a number below the one expected, not marked as a possible duplicate, as a serious error: the far
    // side has gone backwards and its state cannot be trusted. Ending the session is recoverable, because the venue
    // keeps the session's numbering and the far side resynchronises from it when it logs on again.
    PUBSUB_LOG(logger_, pubsub_itc_fw::FwLogLevel::Info,
               "{}: connection {} comp_id='{}' received MsgSeqNum={} when expecting {}, with no PossDupFlag -- the member's numbering has gone backwards, "
               "ending the session",
               settings_.log_name, connection_id_.get_value(), comp_id_, received_seq_num, expected_inbound_);
    end(fmt::format("MsgSeqNum too low, expecting {} but received {}", expected_inbound_, received_seq_num),
        "inbound MsgSeqNum below expected without PossDupFlag");
}

void FixSessionLayer::open(int32_t next_outbound, int32_t expected_inbound) {
    if (state_ != State::LogonReceived) {
        return;
    }
    next_outbound_ = next_outbound;
    expected_inbound_ = expected_inbound;

    // The order is the specification's. A Logon numbered above what is expected is not grounds for refusing it: the
    // logon completes, the reply goes out, and only then is the gap asked about, because a far side that has lost
    // messages is the one that needs the session to recover them.
    const LogonSequence outcome = judge_logon_sequence();
    if (outcome == LogonSequence::EndSession) {
        end_on_sequence_error(logon_seq_num_);
        return;
    }
    if (outcome == LogonSequence::Proceed && logon_seq_num_ == expected_inbound_ && !set_expected_inbound(logon_seq_num_ + 1)) {
        return;
    }

    // Sent now that the numbering is settled, so that this message and every one after it belong to the same series.
    FixMessage reply;
    reply.set(Tag::MsgType, MsgType::Logon);
    reply.set(Tag::EncryptMethod, 0);
    reply.set(Tag::HeartBtInt, heartbeat_interval_seconds_);
    if (reset_requested_) {
        // FIXT.1.1: the reply to a Logon that asks for a reset confirms it by carrying the flag too.
        reply.set(Tag::ResetSeqNumFlag, std::string("Y"));
    }
    reply.set(Tag::DefaultApplVerID, std::string("9"));
    if (!send_now(reply)) {
        return;
    }
    state_ = State::Open;
    seconds_since_sent_ = 0;
    seconds_since_received_ = 0;
    test_request_outstanding_ = false;
    liveness_deadline_ = owner_.add_session_deadline(*this, liveness_tick);
    owner_.on_session_open(*this);

    if (outcome == LogonSequence::ProceedThenAskForGap && state_ == State::Open) {
        request_missing_messages(logon_seq_num_);
    }
}

FixSessionLayer::LogonSequence FixSessionLayer::judge_logon_sequence() {
    if (logon_seq_num_ == 0) {
        // A Logon with no readable number fails the parser's checks, so this is defensive: there is nothing to place
        // it by, and so nothing to conclude.
        return LogonSequence::Proceed;
    }
    if (logon_seq_num_ == expected_inbound_) {
        return LogonSequence::Proceed;
    }
    if (logon_seq_num_ > expected_inbound_) {
        PUBSUB_LOG(logger_, pubsub_itc_fw::FwLogLevel::Info,
                   "{}: connection {} comp_id='{}' Logon carried MsgSeqNum={} when {} was expected -- completing the logon first, then asking for what is "
                   "missing",
                   settings_.log_name, connection_id_.get_value(), comp_id_, logon_seq_num_, expected_inbound_);
        return LogonSequence::ProceedThenAskForGap;
    }
    if (logon_poss_dup_) {
        return LogonSequence::Proceed; // a Logon sent again; it has been had already
    }
    return LogonSequence::EndSession;
}

void FixSessionLayer::refuse_logon(const std::string& text, const std::string& reason) {
    end(text, reason);
}

void FixSessionLayer::end(const std::string& text, const std::string& reason) {
    if (state_ == State::Closed) {
        return;
    }
    FixMessage logout;
    logout.set(Tag::MsgType, MsgType::Logout);
    logout.set(Tag::Text, text);
    send_now(logout);
    close(reason);
}

void FixSessionLayer::close(const std::string& reason) {
    state_ = State::Closed;
    owner_.close_connection(*this, reason);
}

bool FixSessionLayer::send(const FixMessage& message) {
    if (state_ == State::Closed) {
        return false;
    }
    if (resending_) {
        // Every number up to the end of the range belongs to the resend, so nothing new may take one until it ends.
        held_.push_back(message);
        return true;
    }
    return send_now(message);
}

bool FixSessionLayer::send_now(const FixMessage& message) {
    if (state_ == State::Closed) {
        return false;
    }
    const int32_t seq_num = next_outbound_;
    if (!owner_.note_outbound_used(*this, seq_num, 0)) {
        state_ = State::Closed;
        return false;
    }
    ++next_outbound_;
    write(serialiser_.serialise(message, seq_num, comp_id_));
    return true;
}

bool FixSessionLayer::send_encoded(std::string_view wire, int64_t record) {
    if (state_ == State::Closed) {
        return false;
    }
    if (!owner_.note_outbound_used(*this, next_outbound_, record)) {
        state_ = State::Closed;
        return false;
    }
    ++next_outbound_;
    write(wire);
    return true;
}

void FixSessionLayer::send_reject(const ParsedFixMessage& message, const fix_codec::FixReject& reject) {
    std::array<char, 128> text{};
    const std::string_view description = reject.describe(text.data(), text.size());
    FixMessage response;
    response.set(Tag::MsgType, MsgType::Reject);
    response.set(Tag::RefSeqNum, message.get(Tag::MsgSeqNum).empty() ? std::string_view("0") : message.get(Tag::MsgSeqNum));
    response.set(Tag::RefTagID, reject.ref_tag);
    response.set(Tag::RefMsgType, reject.ref_msg_type);
    response.set(Tag::SessionRejectReason, static_cast<int>(reject.reason));
    response.set(Tag::Text, description);
    PUBSUB_LOG(logger_, pubsub_itc_fw::FwLogLevel::Info, "{}: connection {} Reject (35=3): {}", settings_.log_name, connection_id_.get_value(), description);
    send(response);
}

void FixSessionLayer::on_resend_request(const ParsedFixMessage& message) {
    int begin = 1;
    read_number(message.get(Tag::BeginSeqNo), begin);
    // EndSeqNo 0, or none, means everything from BeginSeqNo on, which is what a FIX engine sends after a disconnection.
    // A bounded range is honoured: without the bound a request for fifty messages would become a resend of everything.
    int end = 0;
    read_number(message.get(Tag::EndSeqNo), end);

    // A resend already being answered is not started again. A far side still short of messages when it ends asks
    // again, and starting again would send a second time numbers the first is still sending.
    if (resending_) {
        PUBSUB_LOG(logger_, pubsub_itc_fw::FwLogLevel::Info,
                   "{}: connection {} ResendRequest BeginSeqNo={} while a resend is already running -- ignoring the duplicate request", settings_.log_name,
                   connection_id_.get_value(), begin);
        return;
    }
    const int32_t last_sent = next_outbound_ - 1;
    const int32_t first = std::max(begin, 1);
    // The last number sent again: EndSeqNo when it falls inside what has been sent, otherwise the last sent. What lies
    // above a bound the far side named is not sent again and needs no gap fill, because the numbering does not go back.
    const int32_t last = (end > 0 && end < last_sent) ? end : last_sent;
    if (first > last) {
        PUBSUB_LOG(logger_, pubsub_itc_fw::FwLogLevel::Info,
                   "{}: connection {} comp_id='{}' ResendRequest BeginSeqNo={} EndSeqNo={}, and the last number sent is {} -- nothing to send again",
                   settings_.log_name, connection_id_.get_value(), comp_id_, begin, end, last_sent);
        return;
    }
    resending_ = true;
    resend_begin_ = first;
    resend_position_ = first;
    resend_end_ = last;
    owner_.fetch_for_resend(*this, begin, end);
}

std::optional<int32_t> FixSessionLayer::next_resend_number(std::optional<int32_t> at) {
    if (!resending_ || state_ == State::Closed) {
        return std::nullopt;
    }
    int32_t target = resend_position_;
    if (at.has_value()) {
        if (*at < resend_position_ || *at > resend_end_) {
            return std::nullopt;
        }
        target = *at;
    } else {
        // The run of numbers that cannot be sent again, taken whole so that a quiet spell of several heartbeats costs
        // the far side one gap fill rather than one each.
        while (target <= resend_end_ && !owner_.can_send_again(*this, target)) {
            ++target;
        }
    }
    if (target > resend_position_) {
        const int32_t gap_from = resend_position_;
        send_gap_fill(target);
        PUBSUB_LOG(logger_, pubsub_itc_fw::FwLogLevel::Info,
                   "{}: connection {} resend gap-filled {}..{} -- those numbers held something that is not sent again", settings_.log_name,
                   connection_id_.get_value(), gap_from, target - 1);
    }
    if (target > resend_end_) {
        return std::nullopt;
    }
    return target;
}

void FixSessionLayer::send_resent(std::string_view wire) {
    if (!resending_ || state_ == State::Closed) {
        return;
    }
    write(wire);
    ++resend_position_;
}

void FixSessionLayer::send_gap_fill(int32_t new_seq_no) {
    FixMessage gap_fill;
    gap_fill.set(Tag::MsgType, MsgType::SequenceReset);
    gap_fill.set(Tag::GapFillFlag, std::string("Y"));
    gap_fill.set(Tag::NewSeqNo, new_seq_no);
    write(serialiser_.serialise(gap_fill, resend_position_, comp_id_));
    owner_.on_gap_fill_sent(*this);
    resend_position_ = new_seq_no;
}

void FixSessionLayer::finish_resend(int64_t messages_sent_again) {
    if (!resending_) {
        return;
    }
    ResendSummary summary;
    summary.messages_sent_again = messages_sent_again;
    // Whatever is left between where the resend reached and the next new number held nothing that is sent again, or
    // lies above a bound the far side named. Either way the far side is brought to the next new number with one gap fill.
    if (resend_position_ < next_outbound_ && state_ != State::Closed) {
        summary.gap_filled_from = resend_position_;
        summary.gap_filled_to = next_outbound_;
        send_gap_fill(next_outbound_);
    }
    resending_ = false;
    std::vector<FixMessage> held;
    held.swap(held_);
    for (const FixMessage& message : held) {
        if (!send_now(message)) {
            break;
        }
    }
    if (state_ != State::Closed) {
        owner_.on_resend_ended(*this, summary);
    }
}

void FixSessionLayer::remove_deadlines() {
    owner_.remove_session_deadline(logon_deadline_);
    owner_.remove_session_deadline(resend_request_deadline_);
    owner_.remove_session_deadline(liveness_deadline_);
    logon_deadline_ = pubsub_itc_fw::DeadlineID{};
    resend_request_deadline_ = pubsub_itc_fw::DeadlineID{};
    liveness_deadline_ = pubsub_itc_fw::DeadlineID{};
}

void FixSessionLayer::write(std::string_view wire) {
    seconds_since_sent_ = 0;
    owner_.send_bytes(*this, wire);
}

void FixSessionLayer::note_received() {
    seconds_since_received_ = 0;
    // Anything at all answers a TestRequest: it shows the far side is there.
    test_request_outstanding_ = false;
}

void FixSessionLayer::on_liveness_tick() {
    liveness_deadline_ = pubsub_itc_fw::DeadlineID{};
    if (state_ != State::Open) {
        return;
    }
    ++seconds_since_sent_;
    ++seconds_since_received_;
    if (test_request_outstanding_) {
        ++seconds_since_test_request_;
    }
    // Nothing new is sent while a resend is answered, because every number up to the end of its range belongs to it.
    // The far side is busy reading the resend, so its silence meanwhile is not held against it.
    if (!resending_) {
        const int interval = heartbeat_interval_seconds_;
        if (test_request_outstanding_ && seconds_since_test_request_ >= interval) {
            PUBSUB_LOG(logger_, pubsub_itc_fw::FwLogLevel::Info,
                       "{}: connection {} comp_id='{}' sent nothing for {}s, and did not answer a TestRequest within {}s -- ending the session",
                       settings_.log_name, connection_id_.get_value(), comp_id_, seconds_since_received_, interval);
            end("No answer to a TestRequest", "TestRequest unanswered");
            return;
        }
        // FIXT.1.1 suggests "some reasonable transmission time" beyond the interval before asking; a fifth of it here.
        if (!test_request_outstanding_ && seconds_since_received_ >= interval + interval / 5) {
            FixMessage test_request;
            test_request.set(Tag::MsgType, MsgType::TestRequest);
            test_request.set(Tag::TestReqID, fmt::format("TEST-{}", next_outbound_));
            PUBSUB_LOG(logger_, pubsub_itc_fw::FwLogLevel::Info, "{}: connection {} comp_id='{}' sent nothing for {}s -- sending a TestRequest",
                       settings_.log_name, connection_id_.get_value(), comp_id_, seconds_since_received_);
            if (!send_now(test_request)) {
                return;
            }
            test_request_outstanding_ = true;
            seconds_since_test_request_ = 0;
        }
        if (seconds_since_sent_ >= interval) {
            FixMessage heartbeat;
            heartbeat.set(Tag::MsgType, MsgType::Heartbeat);
            if (!send_now(heartbeat)) {
                return;
            }
        }
    }
    if (state_ == State::Open) {
        liveness_deadline_ = owner_.add_session_deadline(*this, liveness_tick);
    }
}

bool FixSessionLayer::on_deadline(pubsub_itc_fw::DeadlineID deadline) {
    if (logon_deadline_.is_valid() && deadline == logon_deadline_) {
        logon_deadline_ = pubsub_itc_fw::DeadlineID{};
        if (state_ == State::AwaitingLogon) {
            PUBSUB_LOG(logger_, pubsub_itc_fw::FwLogLevel::Info, "{}: connection {} logon timeout -- disconnecting", settings_.log_name,
                       connection_id_.get_value());
            close("logon timeout");
        }
        return true;
    }
    if (liveness_deadline_.is_valid() && deadline == liveness_deadline_) {
        on_liveness_tick();
        return true;
    }
    if (resend_request_deadline_.is_valid() && deadline == resend_request_deadline_) {
        resend_request_deadline_ = pubsub_itc_fw::DeadlineID{};
        retry_or_abandon_resend_request();
        return true;
    }
    return false;
}

} // namespaces

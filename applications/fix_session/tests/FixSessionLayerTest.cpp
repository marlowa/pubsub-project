// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <FixSessionLayer.hpp>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <gtest/gtest.h>

#include <ResendSummary.hpp>
#include <SessionLayerOwnerInterface.hpp>
#include <SessionLayerSettings.hpp>
#include <fix_codec/FixReject.hpp>
#include <fix_codec/fix_dictionary.hpp>
#include <pubsub_itc_fw/DeadlineID.hpp>
#include <pubsub_itc_fw/WallClock.hpp>
#include <pubsub_itc_fw/tests_common/LoggerWithSink.hpp>

#include <FixMessage.hpp>
#include <FixSerialiser.hpp>

namespace fix_session {

namespace {

// One message the session layer sent, as the far side would read it.
struct SentMessage {
    std::string wire;

    // The value of @p tag, or an empty string if the message does not carry it.
    [[nodiscard]] std::string field(int tag) const {
        const std::string key = "\x01" + std::to_string(tag) + "=";
        const size_t start = wire.find(key);
        if (start == std::string::npos) {
            return {};
        }
        const size_t value_start = start + key.size();
        return wire.substr(value_start, wire.find('\x01', value_start) - value_start);
    }
    [[nodiscard]] std::string type() const {
        return field(Tag::MsgType);
    }
    [[nodiscard]] int seq_num() const {
        return std::stoi(field(Tag::MsgSeqNum));
    }
};

// Stands in for the program: records what the class asks of it, and answers as a test sets it to.
class RecordingOwner : public SessionLayerOwnerInterface {
  public:
    void send_bytes(FixSessionLayer& /*session*/, std::string_view wire) override {
        sent.push_back(SentMessage{std::string(wire)});
    }
    void close_connection(FixSessionLayer& /*session*/, const std::string& reason) override {
        closed_because = reason;
    }
    pubsub_itc_fw::DeadlineID add_session_deadline(FixSessionLayer& /*session*/, std::chrono::milliseconds delay) override {
        const pubsub_itc_fw::DeadlineID deadline{++deadlines_added};
        waiting_deadlines.insert(deadline.get_value());
        last_deadline = deadline;
        last_delay = delay;
        return deadline;
    }
    void remove_session_deadline(pubsub_itc_fw::DeadlineID deadline) override {
        waiting_deadlines.erase(deadline.get_value());
    }
    int64_t wall_clock_now_ns() override {
        return 1000;
    }
    bool note_outbound_used(FixSessionLayer& /*session*/, int32_t seq_num, int64_t record) override {
        noted_outbound.emplace_back(seq_num, record);
        return numbers_can_be_kept;
    }
    bool note_expected_inbound(FixSessionLayer& /*session*/, int32_t expected) override {
        noted_expected_inbound = expected;
        return numbers_can_be_kept;
    }
    bool can_send_again(FixSessionLayer& /*session*/, int32_t seq_num) override {
        return sent_again.count(seq_num) != 0;
    }
    void fetch_for_resend(FixSessionLayer& /*session*/, int32_t begin_seq_no, int32_t end_seq_no) override {
        fetched = std::make_pair(begin_seq_no, end_seq_no);
    }
    void on_session_open(FixSessionLayer& /*session*/) override {
        ++sessions_opened;
    }
    void on_resend_ended(FixSessionLayer& /*session*/, const ResendSummary& summary) override {
        resend_ended = summary;
    }
    void on_inbound_gap_changed(FixSessionLayer& session) override {
        gap_changes.push_back(session.inbound_gap_open());
    }
    void on_gap_fill_sent(FixSessionLayer& /*session*/) override {
        ++gap_fills;
    }

    std::vector<SentMessage> sent;
    std::optional<std::string> closed_because;
    int64_t deadlines_added{0};
    std::set<int64_t> waiting_deadlines;
    pubsub_itc_fw::DeadlineID last_deadline{};
    std::chrono::milliseconds last_delay{0};
    std::vector<std::pair<int32_t, int64_t>> noted_outbound;
    int32_t noted_expected_inbound{0};
    bool numbers_can_be_kept{true};
    std::set<int32_t> sent_again;
    std::optional<std::pair<int32_t, int32_t>> fetched;
    int sessions_opened{0};
    std::optional<ResendSummary> resend_ended;
    std::vector<bool> gap_changes;
    int gap_fills{0};
};

class FixSessionLayerTest : public ::testing::Test {
  protected:
    FixSessionLayerTest() : serialiser_("VENUE", "MEMBER", wall_clock_), session_(connection_, owner_, serialiser_, logger_.logger, settings()) {}

    static SessionLayerSettings settings() {
        SessionLayerSettings layer_settings;
        layer_settings.log_name = "FixSessionLayerTest";
        layer_settings.logon_timeout = std::chrono::seconds{10};
        layer_settings.resend_request_retry_interval = std::chrono::seconds{5};
        layer_settings.resend_requests_most = 3;
        return layer_settings;
    }

    // A message from the far side. The fields' values must outlive the call, as string literals do.
    FixSessionLayer::Disposition receive(std::string_view type, std::string_view seq_num, const std::vector<std::pair<int, std::string_view>>& fields = {}) {
        ParsedFixMessage message;
        message.set(Tag::MsgType, type);
        if (!seq_num.empty()) {
            message.set(Tag::MsgSeqNum, seq_num);
        }
        for (const auto& [tag, value] : fields) {
            message.set(tag, value);
        }
        return session_.on_message(message);
    }

    // Logs the far side on at MsgSeqNum 1 and opens the session with both directions starting at 1.
    void log_on() {
        ASSERT_EQ(receive(MsgType::Logon, "1", {{Tag::SenderCompID, "MEMBER"}, {Tag::HeartBtInt, "30"}}), FixSessionLayer::Disposition::LogonReceived);
        session_.open(1, 1);
        ASSERT_TRUE(session_.is_open());
        owner_.sent.clear();
    }

    // Passes the session's one-second deadline @p seconds times, stopping early if the session ends. The session adds
    // the next each time, so the one to pass next is always the last added.
    void let_seconds_pass(int seconds) {
        for (int second = 0; second < seconds && session_.is_open(); ++second) {
            ASSERT_TRUE(session_.on_deadline(owner_.last_deadline));
        }
    }

    pubsub_itc_fw::tests_common::LoggerWithSink logger_;
    pubsub_itc_fw::SystemWallClock wall_clock_;
    FixSerialiser serialiser_;
    RecordingOwner owner_;
    pubsub_itc_fw::ConnectionID connection_{7};
    FixSessionLayer session_;
};

} // namespaces

// A connection that sends no Logon within the logon timeout is closed.
TEST_F(FixSessionLayerTest, ANewConnectionThatSendsNoLogonIsClosedWhenTheTimeoutFires) {
    EXPECT_EQ(owner_.last_delay, std::chrono::milliseconds{10'000});
    EXPECT_TRUE(session_.on_deadline(owner_.last_deadline));
    EXPECT_EQ(owner_.closed_because, "logon timeout");
    EXPECT_FALSE(session_.on_deadline(pubsub_itc_fw::DeadlineID{999}));
}

// A first message that is not a Logon closes the connection.
TEST_F(FixSessionLayerTest, AFirstMessageThatIsNotALogonClosesTheConnection) {
    EXPECT_EQ(receive(MsgType::Heartbeat, "1"), FixSessionLayer::Disposition::Handled);
    EXPECT_EQ(owner_.closed_because, "first message was not Logon");
    EXPECT_TRUE(owner_.sent.empty());
}

// A Logon is handed to the program, and once it opens the session the reply goes out on the first number, and the
// Logon's own number has been counted.
TEST_F(FixSessionLayerTest, ALogonOpensTheSessionWithAReplyOnTheFirstNumber) {
    EXPECT_EQ(receive(MsgType::Logon, "1", {{Tag::SenderCompID, "MEMBER"}, {Tag::HeartBtInt, "45"}}), FixSessionLayer::Disposition::LogonReceived);
    EXPECT_TRUE(session_.logon_pending());
    EXPECT_EQ(session_.comp_id(), "MEMBER");
    EXPECT_EQ(session_.heartbeat_interval_seconds(), 45);
    EXPECT_TRUE(owner_.waiting_deadlines.empty()) << "the logon deadline is removed by the Logon";

    session_.open(1, 1);
    EXPECT_TRUE(session_.is_open());
    EXPECT_EQ(owner_.sessions_opened, 1);
    ASSERT_EQ(owner_.sent.size(), 1U);
    EXPECT_EQ(owner_.sent[0].type(), "A");
    EXPECT_EQ(owner_.sent[0].seq_num(), 1);
    EXPECT_EQ(owner_.sent[0].field(Tag::HeartBtInt), "45");
    EXPECT_EQ(owner_.sent[0].field(Tag::ResetSeqNumFlag), "");
    EXPECT_EQ(session_.expected_inbound(), 2);
    EXPECT_EQ(owner_.noted_expected_inbound, 2);
    EXPECT_EQ(session_.next_outbound(), 2);
}

// The reply to a Logon that asks for both directions to start again at 1 confirms it (BUG-0319).
TEST_F(FixSessionLayerTest, TheReplyToALogonAskingForAResetConfirmsIt) {
    static_cast<void>(receive(MsgType::Logon, "1", {{Tag::SenderCompID, "MEMBER"}, {Tag::ResetSeqNumFlag, "Y"}}));
    EXPECT_TRUE(session_.reset_requested());
    session_.open(1, 1);
    ASSERT_EQ(owner_.sent.size(), 1U);
    EXPECT_EQ(owner_.sent[0].field(Tag::ResetSeqNumFlag), "Y");
}

// The session continues the numbering the program found for it.
TEST_F(FixSessionLayerTest, TheSessionContinuesTheNumberingTheProgramGives) {
    static_cast<void>(receive(MsgType::Logon, "40", {{Tag::SenderCompID, "MEMBER"}}));
    session_.open(100, 40);
    ASSERT_EQ(owner_.sent.size(), 1U);
    EXPECT_EQ(owner_.sent[0].seq_num(), 100);
    EXPECT_EQ(session_.expected_inbound(), 41);
}

// A Logon numbered below the number expected, and not a possible duplicate, ends the session with a Logout.
TEST_F(FixSessionLayerTest, ALogonNumberedTooLowEndsTheSession) {
    static_cast<void>(receive(MsgType::Logon, "3", {{Tag::SenderCompID, "MEMBER"}}));
    session_.open(1, 10);
    EXPECT_FALSE(session_.is_open());
    EXPECT_EQ(owner_.sessions_opened, 0);
    ASSERT_EQ(owner_.sent.size(), 1U);
    EXPECT_EQ(owner_.sent[0].type(), "5");
    EXPECT_EQ(owner_.sent[0].field(Tag::Text), "MsgSeqNum too low, expecting 10 but received 3");
    EXPECT_TRUE(owner_.closed_because.has_value());
}

// A Logon numbered below the number expected and marked PossDupFlag is a Logon sent again, and is accepted.
TEST_F(FixSessionLayerTest, ALogonSentAgainIsAccepted) {
    static_cast<void>(receive(MsgType::Logon, "3", {{Tag::SenderCompID, "MEMBER"}, {Tag::PossDupFlag, "Y"}}));
    session_.open(1, 10);
    EXPECT_TRUE(session_.is_open());
    EXPECT_EQ(session_.expected_inbound(), 10);
}

// A Logon numbered above the number expected opens the session, and then the missing messages are asked for.
TEST_F(FixSessionLayerTest, ALogonNumberedTooHighOpensTheSessionThenAsksForTheGap) {
    static_cast<void>(receive(MsgType::Logon, "8", {{Tag::SenderCompID, "MEMBER"}}));
    session_.open(1, 5);
    EXPECT_TRUE(session_.is_open());
    ASSERT_EQ(owner_.sent.size(), 2U);
    EXPECT_EQ(owner_.sent[0].type(), "A");
    EXPECT_EQ(owner_.sent[1].type(), "2");
    EXPECT_EQ(owner_.sent[1].field(Tag::BeginSeqNo), "5");
    EXPECT_EQ(owner_.sent[1].field(Tag::EndSeqNo), "0");
    EXPECT_TRUE(session_.inbound_gap_open());
}

// A refused Logon is answered with a Logout carrying the program's text, and the connection is closed.
TEST_F(FixSessionLayerTest, ARefusedLogonIsAnsweredWithALogout) {
    static_cast<void>(receive(MsgType::Logon, "1", {{Tag::SenderCompID, "MEMBER"}}));
    session_.refuse_logon("Authentication service unavailable", "no authentication service");
    ASSERT_EQ(owner_.sent.size(), 1U);
    EXPECT_EQ(owner_.sent[0].type(), "5");
    EXPECT_EQ(owner_.sent[0].field(Tag::Text), "Authentication service unavailable");
    EXPECT_EQ(owner_.closed_because, "no authentication service");
    session_.open(1, 1);
    EXPECT_FALSE(session_.is_open()) << "a refused session cannot be opened afterwards";
}

// A TestRequest is answered with a Heartbeat carrying its TestReqID, and an application message in sequence is the
// program's.
TEST_F(FixSessionLayerTest, ATestRequestIsAnsweredAndAnApplicationMessageIsHandedOn) {
    log_on();
    EXPECT_EQ(receive(MsgType::TestRequest, "2", {{Tag::TestReqID, "PING-1"}}), FixSessionLayer::Disposition::Handled);
    ASSERT_EQ(owner_.sent.size(), 1U);
    EXPECT_EQ(owner_.sent[0].type(), "0");
    EXPECT_EQ(owner_.sent[0].field(Tag::TestReqID), "PING-1");
    EXPECT_EQ(receive(MsgType::NewOrderSingle, "3"), FixSessionLayer::Disposition::ForProgram);
    EXPECT_EQ(session_.expected_inbound(), 4);
}

// A message numbered above the one expected asks for the gap once, and application messages wait until it is filled;
// the gap closes only once the highest number that arrived inside it has been passed.
TEST_F(FixSessionLayerTest, AGapIsAskedForOnceAndClosesWhenTheNumberThatRevealedItIsPassed) {
    log_on();
    EXPECT_EQ(receive(MsgType::NewOrderSingle, "5"), FixSessionLayer::Disposition::Handled);
    // The deadline added when the ResendRequest was sent, to send it again if it is not answered.
    const int64_t retry_deadline = owner_.last_deadline.get_value();
    EXPECT_EQ(owner_.last_delay, std::chrono::milliseconds{5000});
    EXPECT_EQ(receive(MsgType::NewOrderSingle, "6"), FixSessionLayer::Disposition::Handled);
    ASSERT_EQ(owner_.sent.size(), 1U) << "one ResendRequest for the gap, not one for each message";
    EXPECT_EQ(owner_.sent[0].type(), "2");
    EXPECT_EQ(owner_.sent[0].field(Tag::BeginSeqNo), "2");
    EXPECT_EQ(owner_.gap_changes, std::vector<bool>{true});

    // A session-level message is acted on during the gap.
    EXPECT_EQ(receive(MsgType::TestRequest, "7", {{Tag::TestReqID, "X"}}), FixSessionLayer::Disposition::Handled);
    EXPECT_EQ(owner_.sent.size(), 2U);

    // The far side sends 2 to 7 again. The TestRequest numbered 7 also arrived inside the gap, so the gap closes only
    // once 7 has been passed.
    for (const std::string_view seq_num : {"2", "3", "4", "5", "6"}) {
        EXPECT_EQ(receive(MsgType::NewOrderSingle, seq_num, {{Tag::PossDupFlag, "Y"}}), FixSessionLayer::Disposition::ForProgram);
        EXPECT_TRUE(session_.inbound_gap_open());
    }
    EXPECT_EQ(receive(MsgType::TestRequest, "7", {{Tag::PossDupFlag, "Y"}, {Tag::TestReqID, "X"}}), FixSessionLayer::Disposition::Handled);
    EXPECT_FALSE(session_.inbound_gap_open());
    EXPECT_EQ(owner_.gap_changes, (std::vector<bool>{true, false}));
    EXPECT_EQ(owner_.waiting_deadlines.count(retry_deadline), 0U) << "the retry deadline is removed when the gap closes";
}

// An unanswered ResendRequest is sent again at its deadline, and the session ends after the last attempt.
TEST_F(FixSessionLayerTest, AnUnansweredResendRequestIsSentAgainThenTheSessionEnds) {
    log_on();
    static_cast<void>(receive(MsgType::NewOrderSingle, "5"));
    EXPECT_EQ(owner_.last_delay, std::chrono::milliseconds{5000});
    EXPECT_TRUE(session_.on_deadline(owner_.last_deadline));
    EXPECT_TRUE(session_.on_deadline(owner_.last_deadline));
    ASSERT_EQ(owner_.sent.size(), 3U);
    for (const SentMessage& message : owner_.sent) {
        EXPECT_EQ(message.type(), "2");
    }
    EXPECT_TRUE(session_.on_deadline(owner_.last_deadline));
    ASSERT_EQ(owner_.sent.size(), 4U);
    EXPECT_EQ(owner_.sent[3].type(), "5");
    EXPECT_EQ(owner_.closed_because, "ResendRequest unanswered");
}

// A message numbered below the one expected, not marked, ends the session; one marked PossDupFlag is discarded.
TEST_F(FixSessionLayerTest, ANumberTooLowEndsTheSessionUnlessItIsAPossibleDuplicate) {
    log_on();
    EXPECT_EQ(receive(MsgType::NewOrderSingle, "1", {{Tag::PossDupFlag, "Y"}}), FixSessionLayer::Disposition::Handled);
    EXPECT_TRUE(owner_.sent.empty());
    EXPECT_EQ(receive(MsgType::NewOrderSingle, "1"), FixSessionLayer::Disposition::Handled);
    ASSERT_EQ(owner_.sent.size(), 1U);
    EXPECT_EQ(owner_.sent[0].type(), "5");
    EXPECT_FALSE(session_.is_open());
}

// A SequenceReset that is not a gap fill sets the number expected next, whatever its own number.
TEST_F(FixSessionLayerTest, ASequenceResetSetsTheNumberExpected) {
    log_on();
    EXPECT_EQ(receive(MsgType::SequenceReset, "99", {{Tag::NewSeqNo, "20"}}), FixSessionLayer::Disposition::Handled);
    EXPECT_EQ(session_.expected_inbound(), 20);
    EXPECT_EQ(receive(MsgType::SequenceReset, "20", {{Tag::GapFillFlag, "Y"}, {Tag::NewSeqNo, "25"}}), FixSessionLayer::Disposition::Handled);
    EXPECT_EQ(session_.expected_inbound(), 25);
}

// Neither kind of SequenceReset can move the numbering back. The Reject says which message and which value were refused, and the session goes on
// with the numbers it had.
TEST_F(FixSessionLayerTest, ASequenceResetThatWouldMoveTheNumberingBackIsAnsweredWithAReject) {
    log_on();
    EXPECT_EQ(receive(MsgType::SequenceReset, "2", {{Tag::GapFillFlag, "Y"}, {Tag::NewSeqNo, "20"}}), FixSessionLayer::Disposition::Handled);
    EXPECT_TRUE(owner_.sent.empty());

    EXPECT_EQ(receive(MsgType::SequenceReset, "7", {{Tag::NewSeqNo, "5"}}), FixSessionLayer::Disposition::Handled);
    ASSERT_EQ(owner_.sent.size(), 1U);
    EXPECT_EQ(owner_.sent[0].type(), "3");
    EXPECT_EQ(owner_.sent[0].field(Tag::RefSeqNum), "7");
    EXPECT_EQ(owner_.sent[0].field(Tag::RefTagID), std::to_string(Tag::NewSeqNo));
    EXPECT_EQ(owner_.sent[0].field(Tag::RefMsgType), "4");
    EXPECT_EQ(owner_.sent[0].field(Tag::SessionRejectReason), "5");
    EXPECT_EQ(session_.expected_inbound(), 20);

    // A gap fill in sequence uses its own number, and then asks for one below it.
    EXPECT_EQ(receive(MsgType::SequenceReset, "20", {{Tag::GapFillFlag, "Y"}, {Tag::NewSeqNo, "3"}}), FixSessionLayer::Disposition::Handled);
    ASSERT_EQ(owner_.sent.size(), 2U);
    EXPECT_EQ(owner_.sent[1].type(), "3");
    EXPECT_EQ(owner_.sent[1].field(Tag::RefSeqNum), "20");
    EXPECT_EQ(session_.expected_inbound(), 21);
    EXPECT_TRUE(session_.is_open());
}

// A Logout is answered with a Logout, and the session is recorded as ended by it.
TEST_F(FixSessionLayerTest, ALogoutIsAnsweredAndRecorded) {
    log_on();
    EXPECT_EQ(receive(MsgType::Logout, "2"), FixSessionLayer::Disposition::Handled);
    ASSERT_EQ(owner_.sent.size(), 1U);
    EXPECT_EQ(owner_.sent[0].type(), "5");
    EXPECT_TRUE(session_.ended_by_logout());
    EXPECT_FALSE(session_.is_open());
    EXPECT_EQ(owner_.closed_because, "client sent Logout");
}

// A message that fails the checks on an open session is answered with a session-level Reject, and uses its number.
TEST_F(FixSessionLayerTest, AMessageThatFailsTheChecksIsAnsweredWithAReject) {
    log_on();
    ParsedFixMessage message;
    message.set(Tag::MsgType, MsgType::NewOrderSingle);
    message.set(Tag::MsgSeqNum, "2");
    fix_codec::FixReject reject;
    reject.reason = fix_codec::RejectReason::RequiredTagMissing;
    reject.ref_tag = Tag::Symbol;
    reject.ref_msg_type = MsgType::NewOrderSingle;
    session_.on_rejected_message(message, reject);
    ASSERT_EQ(owner_.sent.size(), 1U);
    EXPECT_EQ(owner_.sent[0].type(), "3");
    EXPECT_EQ(owner_.sent[0].field(Tag::RefSeqNum), "2");
    EXPECT_EQ(owner_.sent[0].field(Tag::RefTagID), std::to_string(Tag::Symbol));
    EXPECT_EQ(owner_.sent[0].field(Tag::SessionRejectReason), "1");
    EXPECT_EQ(session_.expected_inbound(), 3);
}

// A resend places the messages that can be sent again on their own numbers, gap-fills the rest, and holds every new
// message until it ends (BUG-0317).
TEST_F(FixSessionLayerTest, AResendGapFillsWhatCannotBeSentAgainAndHoldsNewMessages) {
    log_on(); // the Logon reply was 1
    for (int index = 0; index < 5; ++index) {
        FixMessage message;
        message.set(Tag::MsgType, MsgType::Heartbeat);
        ASSERT_TRUE(session_.send(message)); // 2 to 6
    }
    owner_.sent.clear();
    owner_.sent_again = {3, 5};

    EXPECT_EQ(receive(MsgType::ResendRequest, "2", {{Tag::BeginSeqNo, "2"}, {Tag::EndSeqNo, "0"}}), FixSessionLayer::Disposition::Handled);
    if (!owner_.fetched.has_value()) {
        FAIL() << "owner_.fetched has no value";
    }
    EXPECT_EQ(owner_.fetched->first, 2);
    EXPECT_EQ(owner_.fetched->second, 0);
    EXPECT_TRUE(session_.resending());
    EXPECT_EQ(session_.resend_end(), 6);

    // A TestRequest during the resend is answered after it.
    static_cast<void>(receive(MsgType::TestRequest, "3", {{Tag::TestReqID, "DURING"}}));
    EXPECT_TRUE(owner_.sent.empty());

    EXPECT_EQ(session_.next_resend_number(), std::optional<int32_t>{3});
    EXPECT_TRUE(session_.sent_before(3));
    session_.send_resent("resent-3");
    EXPECT_EQ(session_.next_resend_number(), std::optional<int32_t>{5});
    session_.send_resent("resent-5");
    session_.finish_resend(2);

    ASSERT_EQ(owner_.sent.size(), 6U);
    EXPECT_EQ(owner_.sent[0].type(), "4");
    EXPECT_EQ(owner_.sent[0].seq_num(), 2);
    EXPECT_EQ(owner_.sent[0].field(Tag::NewSeqNo), "3");
    EXPECT_EQ(owner_.sent[1].wire, "resent-3");
    EXPECT_EQ(owner_.sent[2].seq_num(), 4);
    EXPECT_EQ(owner_.sent[2].field(Tag::NewSeqNo), "5");
    EXPECT_EQ(owner_.sent[3].wire, "resent-5");
    EXPECT_EQ(owner_.sent[4].seq_num(), 6);
    EXPECT_EQ(owner_.sent[4].field(Tag::NewSeqNo), "7");
    EXPECT_EQ(owner_.sent[5].type(), "0");
    EXPECT_EQ(owner_.sent[5].seq_num(), 7) << "the held answer takes the first new number";
    EXPECT_EQ(owner_.sent[5].field(Tag::TestReqID), "DURING");
    EXPECT_EQ(owner_.gap_fills, 3);
    if (!owner_.resend_ended.has_value()) {
        FAIL() << "owner_.resend_ended has no value";
    }
    EXPECT_EQ(owner_.resend_ended->messages_sent_again, 2);
    EXPECT_EQ(owner_.resend_ended->gap_filled_from, 6);
    EXPECT_EQ(owner_.resend_ended->gap_filled_to, 7);
    EXPECT_FALSE(session_.resending());
}

// A program that knows the number each message was sent on places it there, and a second request during a resend is
// ignored.
TEST_F(FixSessionLayerTest, AMessageCanBePlacedOnTheNumberItWasSentOn) {
    log_on();
    for (int index = 0; index < 5; ++index) {
        ASSERT_TRUE(session_.send_encoded("x", 0)); // 2 to 6; the test owner records what was sent
    }
    owner_.sent.clear();
    static_cast<void>(receive(MsgType::ResendRequest, "2", {{Tag::BeginSeqNo, "2"}, {Tag::EndSeqNo, "4"}}));
    EXPECT_EQ(session_.resend_end(), 4);
    owner_.fetched.reset();
    static_cast<void>(receive(MsgType::ResendRequest, "3", {{Tag::BeginSeqNo, "2"}, {Tag::EndSeqNo, "0"}}));
    EXPECT_FALSE(owner_.fetched.has_value()) << "a second request while one is answered is ignored";

    EXPECT_EQ(session_.next_resend_number(4), std::optional<int32_t>{4});
    session_.send_resent("resent-4");
    EXPECT_EQ(session_.next_resend_number(6), std::nullopt) << "beyond the end of the range asked for";
    session_.finish_resend(1);
    ASSERT_EQ(owner_.sent.size(), 3U);
    EXPECT_EQ(owner_.sent[0].seq_num(), 2);
    EXPECT_EQ(owner_.sent[0].field(Tag::NewSeqNo), "4");
    EXPECT_EQ(owner_.sent[1].wire, "resent-4");
    EXPECT_EQ(owner_.sent[2].seq_num(), 5);
    EXPECT_EQ(owner_.sent[2].field(Tag::NewSeqNo), "7");
}

// When a number cannot be kept, nothing more is sent on the session.
TEST_F(FixSessionLayerTest, NothingIsSentOnceANumberCannotBeKept) {
    log_on();
    owner_.numbers_can_be_kept = false;
    FixMessage message;
    message.set(Tag::MsgType, MsgType::Heartbeat);
    EXPECT_FALSE(session_.send(message));
    EXPECT_FALSE(session_.send(message));
    EXPECT_TRUE(owner_.sent.empty());
    EXPECT_FALSE(session_.is_open());
}

// A Heartbeat is sent after an interval with nothing else sent, and none is sent in answer to the far side's.
TEST_F(FixSessionLayerTest, AHeartbeatIsSentAfterAnIntervalWithNothingSentAndNotInAnswerToOne) {
    log_on();
    EXPECT_EQ(receive(MsgType::Heartbeat, "2"), FixSessionLayer::Disposition::Handled);
    EXPECT_TRUE(owner_.sent.empty()) << "a Heartbeat needs no reply";
    let_seconds_pass(29);
    EXPECT_TRUE(owner_.sent.empty());
    let_seconds_pass(1);
    ASSERT_EQ(owner_.sent.size(), 1U);
    EXPECT_EQ(owner_.sent[0].type(), "0");
    EXPECT_EQ(owner_.sent[0].field(Tag::TestReqID), "");
    EXPECT_TRUE(session_.is_open());
}

// After an interval and a fifth with nothing received a TestRequest is sent, and if nothing answers it within a further
// interval the session ends with a Logout.
TEST_F(FixSessionLayerTest, ATestRequestIsSentAfterSilenceAndTheSessionEndsIfItIsNotAnswered) {
    log_on();
    let_seconds_pass(36);
    ASSERT_EQ(owner_.sent.size(), 2U);
    EXPECT_EQ(owner_.sent[0].type(), "0");
    EXPECT_EQ(owner_.sent[1].type(), "1");
    EXPECT_FALSE(owner_.sent[1].field(Tag::TestReqID).empty());
    let_seconds_pass(29);
    EXPECT_TRUE(session_.is_open());
    let_seconds_pass(1);
    EXPECT_FALSE(session_.is_open());
    ASSERT_EQ(owner_.sent.size(), 3U);
    EXPECT_EQ(owner_.sent[2].type(), "5");
    EXPECT_EQ(owner_.closed_because, "TestRequest unanswered");
}

// Any message from the far side answers an outstanding TestRequest.
TEST_F(FixSessionLayerTest, AnAnsweredTestRequestKeepsTheSessionOpen) {
    log_on();
    let_seconds_pass(36);
    ASSERT_EQ(owner_.sent.back().type(), "1");
    EXPECT_EQ(receive(MsgType::Heartbeat, "2", {{Tag::TestReqID, "TEST-3"}}), FixSessionLayer::Disposition::Handled);
    let_seconds_pass(35);
    EXPECT_TRUE(session_.is_open());
    EXPECT_FALSE(owner_.closed_because.has_value());
}

// Without an interval nothing would show that the far side had gone, so a Logon that gives none is refused, with the reason.
TEST_F(FixSessionLayerTest, ALogonWithNoUsableHeartbeatIntervalIsRefused) {
    for (const char* interval : {"0", "-1", "ten", "30x", "600", "3600", "99999999999"}) {
        RecordingOwner owner;
        FixSessionLayer session{connection_, owner, serialiser_, logger_.logger, settings()};
        ParsedFixMessage logon;
        logon.set(Tag::MsgType, MsgType::Logon);
        logon.set(Tag::MsgSeqNum, "1");
        logon.set(Tag::SenderCompID, "MEMBER");
        logon.set(Tag::HeartBtInt, interval);
        EXPECT_EQ(session.on_message(logon), FixSessionLayer::Disposition::Handled) << interval;
        ASSERT_EQ(owner.sent.size(), 1U) << interval;
        EXPECT_EQ(owner.sent[0].type(), "5");
        EXPECT_EQ(owner.sent[0].field(Tag::Text), "HeartBtInt must be a whole number of seconds, at least 1 and less than 600");
        EXPECT_TRUE(owner.closed_because.has_value());
    }
}

// The longest interval accepted is one second less than the limit.
TEST_F(FixSessionLayerTest, TheLongestHeartbeatIntervalIsAccepted) {
    EXPECT_EQ(receive(MsgType::Logon, "1", {{Tag::SenderCompID, "MEMBER"}, {Tag::HeartBtInt, "599"}}), FixSessionLayer::Disposition::LogonReceived);
    EXPECT_EQ(session_.heartbeat_interval_seconds(), 599);
}

// While the program is not reading from the far side, its silence is not counted, before a TestRequest or after one.
TEST_F(FixSessionLayerTest, SilenceIsNotCountedWhileTheProgramIsNotReading) {
    log_on();
    let_seconds_pass(36);
    ASSERT_EQ(owner_.sent.back().type(), "1");
    for (int second = 0; second < 200; ++second) {
        session_.do_not_count_silence();
        let_seconds_pass(1);
    }
    EXPECT_TRUE(session_.is_open());
    EXPECT_EQ(owner_.sent.back().type(), "0");
    let_seconds_pass(100);
    EXPECT_FALSE(session_.is_open());
}

} // namespaces

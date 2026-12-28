// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <gtest/gtest.h>

#include <pubsub_itc_fw/FwLogLevel.hpp>
#include <pubsub_itc_fw/QuillLogger.hpp>

#include "GatewayIds.hpp"
#include "MemberSessions.hpp"
#include "SessionIdentity.hpp"

namespace sequencer::tests {

namespace {

// What MemberSessions asks the thread to do.
struct RecordingLinks : public MemberSessionsLinksInterface {
    [[nodiscard]] bool expects_no_session_for(std::string_view comp_id) const override {
        return comp_id == "NOSESSION";
    }
    void reports_dropped_unbound(int64_t total) override {
        gauge = total;
    }
    void report_dropped(const fix_common::SessionIdentity& /*identity*/, int64_t execution_report_seq_no) override {
        dropped_events.push_back(execution_report_seq_no);
    }
    void session_announced_again(const fix_common::SessionIdentity& /*identity*/, const fix_common::SessionDestination& /*destination*/) override {
        ++announced_again;
    }
    void session_unbound(const fix_common::SessionIdentity& /*identity*/, int16_t /*instance*/, int32_t /*connection*/) override {
        ++unbound_events;
    }
    int64_t gauge{0};
    std::vector<int64_t> dropped_events;
    int announced_again{0};
    int unbound_events{0};
};

class MemberSessionsTest : public ::testing::Test {
  protected:
    void SetUp() override {
        sessions_ = std::make_unique<MemberSessions>(links_, logger_);
    }

    static fix_common::SessionDestination at(int16_t instance, int32_t connection) {
        fix_common::SessionDestination destination{};
        destination.instance = instance;
        destination.connection_id = connection;
        return destination;
    }

    static MemberSessions::Reported reported(int32_t outbound, int32_t inbound, int64_t last_delivered = 0) {
        MemberSessions::Reported numbers{};
        numbers.outbound_seq_num = outbound;
        numbers.inbound_seq_num = inbound;
        numbers.has_last_report_delivered = last_delivered != 0;
        numbers.last_report_delivered = last_delivered;
        return numbers;
    }

    // Logs on, as the leader sees it, and returns what is handed back.
    std::optional<MemberSessions::Resume> log_on(const fix_common::SessionDestination& destination, int64_t wal_last = 100, bool reset = false) {
        const MemberSessions::Bound bound = sessions_->bind(member_, destination, false);
        return sessions_->resume(member_, reset, bound.previous_session_died, true, wal_last);
    }

    std::vector<std::string> log_;
    pubsub_itc_fw::QuillLogger logger_{pubsub_itc_fw::FwLogLevel::Info, [this](const std::string& line) { log_.push_back(line); }};
    RecordingLinks links_;
    std::unique_ptr<MemberSessions> sessions_;
    const fix_common::SessionIdentity member_ = fix_common::SessionIdentity::make("MEMBER", gateway_ids::fix_order_gateway);
};

} // namespaces

// ---- The member's instruction for its resting orders when its connection ends ------------------------------------

namespace {
MemberSessions::CancelOnDisconnect stated(std::optional<bool> enabled, std::optional<int32_t> grace) {
    MemberSessions::CancelOnDisconnect instruction{};
    instruction.enabled = enabled;
    instruction.grace_period_seconds = grace;
    return instruction;
}
} // namespaces

// Never stated, both parts are empty: the member has said nothing, which is not the same as saying no.
TEST_F(MemberSessionsTest, AnInstructionNeverStatedIsEmptyNotNo) {
    const MemberSessions::CancelOnDisconnect held = sessions_->instruction(member_);
    EXPECT_FALSE(held.enabled.has_value());
    EXPECT_FALSE(held.grace_period_seconds.has_value());
}

// "No" is kept as no, not as nothing.
TEST_F(MemberSessionsTest, AnInstructionOfNoIsKeptAsNo) {
    sessions_->instruction_stated(member_, stated(false, std::nullopt));
    const MemberSessions::CancelOnDisconnect held = sessions_->instruction(member_);
    if (!held.enabled.has_value()) {
        FAIL() << "held.enabled has no value";
    }
    EXPECT_FALSE(*held.enabled);
    EXPECT_FALSE(held.grace_period_seconds.has_value());
}

// A binding that states nothing, as from a gateway that has just taken the session on and was not told, leaves what an
// earlier binding stated; a part it does state replaces what was held, and the other part is left.
TEST_F(MemberSessionsTest, AnInstructionIsKeptUntilAPartOfItIsStatedAgain) {
    sessions_->instruction_stated(member_, stated(true, 30));
    sessions_->instruction_stated(member_, stated(std::nullopt, std::nullopt));
    EXPECT_EQ(sessions_->instruction(member_).enabled, std::optional<bool>(true));
    EXPECT_EQ(sessions_->instruction(member_).grace_period_seconds, std::optional<int32_t>(30));

    sessions_->instruction_stated(member_, stated(std::nullopt, 5));
    EXPECT_EQ(sessions_->instruction(member_).enabled, std::optional<bool>(true));
    EXPECT_EQ(sessions_->instruction(member_).grace_period_seconds, std::optional<int32_t>(5));

    sessions_->instruction_stated(member_, stated(false, std::nullopt));
    EXPECT_EQ(sessions_->instruction(member_).enabled, std::optional<bool>(false));
    EXPECT_EQ(sessions_->instruction(member_).grace_period_seconds, std::optional<int32_t>(5));
}

// A logon that restarts the session's numbering discards the numbering, not the member's instruction.
TEST_F(MemberSessionsTest, AnInstructionSurvivesALogonThatResetsTheNumbering) {
    sessions_->instruction_stated(member_, stated(true, 30));
    ASSERT_TRUE(log_on(at(1, 7)).has_value());
    sessions_->unbind(member_, 1, 7, reported(40, 30));
    ASSERT_TRUE(log_on(at(1, 8), 100, true).has_value());
    EXPECT_EQ(sessions_->instruction(member_).enabled, std::optional<bool>(true));
    EXPECT_EQ(sessions_->instruction(member_).grace_period_seconds, std::optional<int32_t>(30));
}

// What the instruction comes to: each part the member stated, and otherwise the default of the gateway that last bound
// the session.
TEST_F(MemberSessionsTest, TheAppliedInstructionTakesEachUnstatedPartFromTheGatewaysDefault) {
    sessions_->gateway_default_stated(member_, MemberSessions::CancelOnDisconnectApplied{true, 30});
    EXPECT_TRUE(sessions_->applied_instruction(member_).cancel);
    EXPECT_EQ(sessions_->applied_instruction(member_).grace_period_seconds, 30);

    sessions_->instruction_stated(member_, stated(std::nullopt, 8));
    EXPECT_TRUE(sessions_->applied_instruction(member_).cancel);
    EXPECT_EQ(sessions_->applied_instruction(member_).grace_period_seconds, 8);

    sessions_->instruction_stated(member_, stated(false, std::nullopt));
    EXPECT_FALSE(sessions_->applied_instruction(member_).cancel);
}

// A session whose member has not said, and no gateway's default is known for, is not cancelled.
TEST_F(MemberSessionsTest, NothingKnownMeansNoCancel) {
    EXPECT_FALSE(sessions_->applied_instruction(member_).cancel);
}

// The sessions bound to one gateway instance are those whose protocol and instance match, and no others.
TEST_F(MemberSessionsTest, TheSessionsBoundToAGatewayInstanceAreFound) {
    const fix_common::SessionIdentity on_other_instance = fix_common::SessionIdentity::make("ELSEWHERE", gateway_ids::fix_order_gateway);
    const fix_common::SessionIdentity binary = fix_common::SessionIdentity::make("MEMBER", gateway_ids::binary_order_gateway);
    static_cast<void>(sessions_->bind(member_, at(1, 7), false));
    static_cast<void>(sessions_->bind(on_other_instance, at(2, 7), false));
    static_cast<void>(sessions_->bind(binary, at(1, 7), false));
    std::vector<fix_common::SessionIdentity> found;
    sessions_->for_each_bound_to(gateway_ids::fix_order_gateway, 1, [&found](const fix_common::SessionIdentity& identity) { found.push_back(identity); });
    ASSERT_EQ(found.size(), 1U);
    EXPECT_EQ(found[0], member_);
}

// Each session's instruction is its own: the same comp id over the other protocol is another session.
TEST_F(MemberSessionsTest, AnInstructionBelongsToOneSession) {
    const fix_common::SessionIdentity binary = fix_common::SessionIdentity::make("MEMBER", gateway_ids::binary_order_gateway);
    sessions_->instruction_stated(member_, stated(true, 30));
    EXPECT_FALSE(sessions_->instruction(binary).enabled.has_value());
}

TEST_F(MemberSessionsTest, ANewSessionIsBoundAndStartsItsNumberingAtOne) {
    const auto resumed = log_on(at(1, 11));
    if (!resumed.has_value()) {
        FAIL() << "resumed has no value";
    }
    EXPECT_FALSE(resumed->known);
    EXPECT_EQ(resumed->outbound_seq_num, 1);
    ASSERT_NE(sessions_->destination(member_), nullptr);
    EXPECT_EQ(sessions_->destination(member_)->connection_id, 11);
}

TEST_F(MemberSessionsTest, OnlyTheLeaderResumesASession) {
    const MemberSessions::Bound bound = sessions_->bind(member_, at(1, 11), false);
    EXPECT_FALSE(sessions_->resume(member_, false, bound.previous_session_died, false, 100).has_value());
    EXPECT_NE(sessions_->destination(member_), nullptr) << "a follower keeps the binding too";
}

TEST_F(MemberSessionsTest, AfterACleanUnbindTheReportedNumbersAreHandedBackExactly) {
    static_cast<void>(log_on(at(1, 11)));
    sessions_->report_forwarded(member_);
    sessions_->unbind(member_, 1, 11, reported(40, 25));
    EXPECT_EQ(sessions_->destination(member_), nullptr);
    EXPECT_EQ(links_.unbound_events, 1);
    const auto resumed = log_on(at(2, 22));
    if (!resumed.has_value()) {
        FAIL() << "resumed has no value";
    }
    EXPECT_TRUE(resumed->known);
    EXPECT_EQ(resumed->outbound_seq_num, 40);
    EXPECT_EQ(resumed->inbound_seq_num, 25);
}

TEST_F(MemberSessionsTest, AfterAGatewayDiedTheOutboundNumberIsRaisedAndTheInboundIsNot) {
    static_cast<void>(log_on(at(1, 11)));
    sessions_->sequence_update(member_, reported(40, 25));
    sessions_->report_forwarded(member_);
    sessions_->report_forwarded(member_);
    const auto resumed = log_on(at(2, 22)); // bound still: the first gateway died without unbinding
    if (!resumed.has_value()) {
        FAIL() << "resumed has no value";
    }
    EXPECT_EQ(resumed->outbound_seq_num, 40 + 2 + MemberSessions::unclean_resume_admin_allowance);
    EXPECT_EQ(resumed->inbound_seq_num, 25);
    EXPECT_TRUE(sessions_->sequence_state(member_)->delivered_figure_may_be_behind);
    EXPECT_EQ(sessions_->sequence_state(member_)->execution_reports_since_position_reported, 0) << "spent by the resume";
}

TEST_F(MemberSessionsTest, AStaleUnbindDoesNotUnbindANewerBinding) {
    static_cast<void>(log_on(at(1, 11)));
    static_cast<void>(log_on(at(2, 22)));
    sessions_->unbind(member_, 1, 11, reported(40, 25));
    ASSERT_NE(sessions_->destination(member_), nullptr);
    EXPECT_EQ(sessions_->destination(member_)->connection_id, 22);
    EXPECT_EQ(links_.unbound_events, 0);
}

TEST_F(MemberSessionsTest, SequenceUpdatesNeverLowerTheNumbers) {
    sessions_->sequence_update(member_, reported(40, 25, 500));
    sessions_->sequence_update(member_, reported(30, 20, 400));
    const MemberSessions::SequenceState* state = sessions_->sequence_state(member_);
    ASSERT_NE(state, nullptr);
    EXPECT_EQ(state->outbound_seq_num, 40);
    EXPECT_EQ(state->inbound_seq_num, 25);
    EXPECT_EQ(state->last_report_delivered, 500);
}

TEST_F(MemberSessionsTest, ALogonThatResetsDiscardsWhatIsRemembered) {
    sessions_->sequence_update(member_, reported(40, 25));
    const auto resumed = log_on(at(1, 11), 100, true);
    if (!resumed.has_value()) {
        FAIL() << "resumed has no value";
    }
    EXPECT_FALSE(resumed->known);
    EXPECT_EQ(resumed->outbound_seq_num, 1);
}

TEST_F(MemberSessionsTest, ASessionAnnouncedAgainIsRecordedWithoutBeingResumed) {
    const MemberSessions::Bound bound = sessions_->bind(member_, at(1, 11), true);
    EXPECT_TRUE(bound.still_connected);
    EXPECT_EQ(links_.announced_again, 1);
    EXPECT_NE(sessions_->destination(member_), nullptr);
    const MemberSessions::Bound later = sessions_->bind(member_, at(2, 22), false);
    EXPECT_TRUE(later.previous_session_died) << "a binding was present at the logon";
}

TEST_F(MemberSessionsTest, TheReportsMissedWhileAwayStartAfterTheLastDelivered) {
    static_cast<void>(log_on(at(1, 11)));
    sessions_->unbind(member_, 1, 11, reported(40, 25, 500));
    EXPECT_FALSE(sessions_->undelivered(member_).has_value()) << "connected nowhere";
    static_cast<void>(log_on(at(2, 22), 900));
    const auto undelivered = sessions_->undelivered(member_);
    if (!undelivered.has_value()) {
        FAIL() << "undelivered has no value";
    }
    EXPECT_EQ(undelivered->after, 500);
    EXPECT_FALSE(undelivered->possible_repeat);
    EXPECT_EQ(undelivered->destination.connection_id, 22);
}

// The venue remembers nothing of what it was delivered, so it is sent only what is produced from now on.
TEST_F(MemberSessionsTest, AMemberWhoseNumberingStartsAfreshIsSentNothingFromBeforeItLoggedOn) {
    static_cast<void>(log_on(at(1, 11), 900));
    const auto undelivered = sessions_->undelivered(member_);
    if (!undelivered.has_value()) {
        FAIL() << "undelivered has no value";
    }
    EXPECT_EQ(undelivered->after, 900);
}

TEST_F(MemberSessionsTest, ADroppedReportIsSaidOnceUntilTheSessionIsConnectedAgain) {
    sessions_->report_dropped_unbound(member_, 7);
    sessions_->report_dropped_unbound(member_, 8);
    EXPECT_EQ(links_.dropped_events, (std::vector<int64_t>{7}));
    EXPECT_EQ(links_.gauge, 2);
    static_cast<void>(sessions_->bind(member_, at(1, 11), false));
    sessions_->report_dropped_unbound(member_, 9);
    EXPECT_EQ(links_.dropped_events, (std::vector<int64_t>{7, 9}));
}

TEST_F(MemberSessionsTest, AReportForASessionATestExpectsNotToHaveIsCountedButNotSaid) {
    sessions_->report_dropped_unbound(fix_common::SessionIdentity::make("NOSESSION", gateway_ids::fix_order_gateway), 7);
    EXPECT_EQ(links_.gauge, 1);
    EXPECT_TRUE(links_.dropped_events.empty());
}

} // namespaces

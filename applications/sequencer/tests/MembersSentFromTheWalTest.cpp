// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <cstdint>
#include <limits>

#include <gtest/gtest.h>

#include "MembersSentFromTheWal.hpp"
#include "SessionIdentity.hpp"

namespace sequencer {

namespace {

using Disposition = MembersSentFromTheWal::Disposition;
using Next = MembersSentFromTheWal::Next;

// The follower holds every record.
constexpr int64_t everything = std::numeric_limits<int64_t>::max();

class MembersSentFromTheWalTest : public ::testing::Test {
  protected:
    // Checks that the round under way is followed by one of the records after @p after up to @p through.
    void expect_next_round(int64_t after, int64_t through) {
        const MembersSentFromTheWal::AfterRound sent = members_.round_sent(member_, everything);
        ASSERT_EQ(sent.next, Next::AnotherRound);
        EXPECT_EQ(sent.round.after, after);
        EXPECT_EQ(sent.round.through, through);
    }

    // Produces @p count reports, in the records from @p first, and checks what is done with each.
    void produce(int64_t first, int64_t count, Disposition expected) {
        for (int64_t record = first; record < first + count; ++record) {
            ASSERT_EQ(members_.report_produced(member_, record), expected) << "record " << record;
        }
    }

    const fix_common::SessionIdentity member_ = fix_common::SessionIdentity::make("MEMBER", 1);
    const fix_common::SessionIdentity other_ = fix_common::SessionIdentity::make("OTHER", 1);
    MembersSentFromTheWal members_;
};

} // un-named namespace

TEST_F(MembersSentFromTheWalTest, AMemberThatIsNotBehindIsSentItsReportsLive) {
    members_.start(other_);
    EXPECT_FALSE(members_.contains(member_));
    EXPECT_EQ(members_.report_produced(member_, 10), Disposition::SendLive);
}

// Before its gateway has asked for its reports, a member that has logged on is sent nothing live.
TEST_F(MembersSentFromTheWalTest, AMemberIsSentNothingLiveFromTheMomentItIsBehind) {
    members_.start(member_);
    EXPECT_EQ(members_.report_produced(member_, 10), Disposition::PassOver);
}

TEST_F(MembersSentFromTheWalTest, AMemberWithNothingNewSinceItsRoundHasCaughtUp) {
    members_.first_round(member_, 100, 0);
    EXPECT_EQ(members_.round_sent(member_, everything).next, Next::CaughtUp);
    EXPECT_FALSE(members_.contains(member_));
    EXPECT_EQ(members_.report_produced(member_, 101), Disposition::SendLive);
}

// A report in the round's range whose turn to be sent live comes only now, its record having just been confirmed, is not
// sent a second time.
TEST_F(MembersSentFromTheWalTest, AReportTheRoundSendsIsNotSentAgain) {
    members_.first_round(member_, 100, 0);
    EXPECT_EQ(members_.report_produced(member_, 100), Disposition::PassOver);
    EXPECT_EQ(members_.round_sent(member_, everything).next, Next::CaughtUp) << "nothing remains to be sent";
}

TEST_F(MembersSentFromTheWalTest, AFewReportsPassedOverAreSentInALastRoundAndLaterOnesHeld) {
    members_.first_round(member_, 100, 0);
    produce(101, 3, Disposition::PassOver);
    expect_next_round(100, 103);
    produce(104, MembersSentFromTheWal::few_enough_to_hold, Disposition::Hold);
    EXPECT_EQ(members_.round_sent(member_, everything).next, Next::CaughtUp) << "live from now on, the held ones first";
}

TEST_F(MembersSentFromTheWalTest, ManyReportsPassedOverAreSentInARoundThatIsNotTheLast) {
    members_.first_round(member_, 100, 0);
    produce(101, MembersSentFromTheWal::few_enough_to_hold + 1, Disposition::PassOver);
    expect_next_round(100, 101 + MembersSentFromTheWal::few_enough_to_hold);
    EXPECT_EQ(members_.report_produced(member_, 5000), Disposition::PassOver);
    expect_next_round(101 + MembersSentFromTheWal::few_enough_to_hold, 5000);
    EXPECT_EQ(members_.report_produced(member_, 5001), Disposition::Hold);
}

// Nothing is lost when too many are held: the next round starts where the last ended, before the first report held.
TEST_F(MembersSentFromTheWalTest, TooManyHeldAreGivenUpAndSentInAnotherRound) {
    members_.first_round(member_, 100, 0);
    produce(101, 1, Disposition::PassOver);
    expect_next_round(100, 101);
    produce(102, MembersSentFromTheWal::few_enough_to_hold, Disposition::Hold);
    const int64_t one_too_many = 102 + MembersSentFromTheWal::few_enough_to_hold;
    EXPECT_EQ(members_.report_produced(member_, one_too_many), Disposition::GiveUpHeldAndPass);
    EXPECT_EQ(members_.report_produced(member_, one_too_many + 1), Disposition::PassOver);
    expect_next_round(101, one_too_many + 1);
}

TEST_F(MembersSentFromTheWalTest, WhenTheRoomIsFullOnlyMembersInTheirLastRoundGiveUp) {
    members_.first_round(member_, 100, 0);
    members_.first_round(other_, 100, 0);
    produce(101, 1, Disposition::PassOver);
    expect_next_round(100, 101);
    produce(102, 5, Disposition::Hold);
    const auto given_up = members_.give_up_every_last_round();
    ASSERT_EQ(given_up.size(), 1U);
    EXPECT_TRUE(given_up.front() == member_);
    expect_next_round(101, 106);
}

// The follower confirms record 103 while the member has been passed over up to 105: the round stops at 103, and the next waits.
TEST_F(MembersSentFromTheWalTest, NoRoundGoesPastWhatTheFollowerHolds) {
    members_.first_round(member_, 100, 0);
    produce(101, 5, Disposition::PassOver);
    EXPECT_EQ(members_.round_sent(member_, 100).next, Next::WaitForTheFollower);
    EXPECT_TRUE(members_.any_waiting());
    EXPECT_EQ(members_.take_waiting().size(), 1U);
    EXPECT_FALSE(members_.any_waiting());
    const MembersSentFromTheWal::AfterRound part = members_.round_sent(member_, 103);
    ASSERT_EQ(part.next, Next::AnotherRound);
    EXPECT_EQ(part.round.through, 103);
    EXPECT_EQ(members_.report_produced(member_, 106), Disposition::PassOver) << "it is not the last round";
    expect_next_round(103, 106);
    EXPECT_EQ(members_.report_produced(member_, 107), Disposition::Hold);
}

// A report produced between the member being connected and its gateway asking is newer than the first round.
TEST_F(MembersSentFromTheWalTest, AReportProducedBeforeTheFirstRoundAndBeyondItIsSentInTheNext) {
    members_.first_round(member_, 100, 104);
    expect_next_round(100, 104);
}

// A member whose first round starts again is not also woken by a confirmation.
TEST_F(MembersSentFromTheWalTest, AFirstRoundEndsTheWaitForTheFollower) {
    members_.first_round(member_, 100, 104);
    EXPECT_EQ(members_.round_sent(member_, 100).next, Next::WaitForTheFollower);
    members_.first_round(member_, 100, 104);
    EXPECT_TRUE(members_.take_waiting().empty());
}

TEST_F(MembersSentFromTheWalTest, AMemberThatHasGoneIsForgotten) {
    members_.first_round(member_, 100, 0);
    EXPECT_TRUE(members_.stop(member_));
    EXPECT_FALSE(members_.stop(member_));
    EXPECT_EQ(members_.round_sent(member_, everything).next, Next::NotBehind);
}

} // namespaces

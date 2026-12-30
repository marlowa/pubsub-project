// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

/**
 * @file SessionCancelsPendingTest.cpp
 * @brief Unit tests for sequencer::SessionCancelsPending: the cancels on disconnect the venue is waiting to carry out.
 */

#include <cstdint>
#include <vector>

#include <gtest/gtest.h>

#include "GatewayIds.hpp"
#include "SessionCancelsPending.hpp"
#include "SessionIdentity.hpp"

namespace sequencer::tests {

namespace {

constexpr int64_t second = 1'000'000'000;
constexpr int64_t ended_at = 1000 * second;

const fix_common::SessionIdentity member = fix_common::SessionIdentity::make("MEMBER", gateway_ids::fix_order_gateway);
const fix_common::SessionIdentity other = fix_common::SessionIdentity::make("OTHER", gateway_ids::fix_order_gateway);

std::vector<fix_common::SessionIdentity> due_at(const SessionCancelsPending& pending, int64_t now_ns) {
    std::vector<fix_common::SessionIdentity> due;
    pending.for_each_due(now_ns, [&due](const fix_common::SessionIdentity& identity) { due.push_back(identity); });
    return due;
}

// The first command of a cancel, at @p seq_no, which cancels at most three orders.
SessionCancelsPending::CancelCommand first_command(int64_t seq_no) {
    return SessionCancelsPending::CancelCommand{seq_no, seq_no, 3};
}

// A later command of the cancel whose first is at @p first.
SessionCancelsPending::CancelCommand later_command(int64_t seq_no, int64_t first) {
    return SessionCancelsPending::CancelCommand{seq_no, first, 3};
}

void reports(SessionCancelsPending& pending, int64_t produced_by_seq_no, int how_many) {
    for (int report = 0; report < how_many; ++report) {
        pending.report_written(produced_by_seq_no);
    }
}

} // namespaces

// A wait is due once its grace period has run from the time its end was recorded, and not a moment before.
TEST(SessionCancelsPendingTest, AWaitIsDueWhenItsGracePeriodHasRunAndNotBefore) {
    SessionCancelsPending pending;
    pending.ended(member, 10, ended_at, 8);
    EXPECT_TRUE(pending.pending(member));
    EXPECT_TRUE(due_at(pending, ended_at + 8 * second - 1).empty());
    const auto due = due_at(pending, ended_at + 8 * second);
    ASSERT_EQ(due.size(), 1U);
    EXPECT_EQ(due[0], member);
}

// A grace period of zero, as after a clean Logout, is due at once.
TEST(SessionCancelsPendingTest, AGracePeriodOfZeroIsDueAtOnce) {
    SessionCancelsPending pending;
    pending.ended(member, 10, ended_at, 0);
    EXPECT_EQ(due_at(pending, ended_at).size(), 1U);
}

// A session that binds again in time is no longer waiting, and one whose cancel was written is not either.
TEST(SessionCancelsPendingTest, AWaitEndsWhenWithdrawnOrCarriedOut) {
    SessionCancelsPending pending;
    pending.ended(member, 10, ended_at, 8);
    pending.ended(other, 11, ended_at, 8);
    pending.withdrawn(member);
    pending.cancel_written(other, first_command(12));
    EXPECT_FALSE(pending.pending(member));
    EXPECT_FALSE(pending.pending(other));
    EXPECT_TRUE(due_at(pending, ended_at + 60 * second).empty());
}

// A session whose cancel was written has ended until it binds again; one bound again in its grace period never ended
// (docs/bug_list.md, BUG-0258).
TEST(SessionCancelsPendingTest, ASessionHasEndedFromItsCancelUntilItBindsAgain) {
    SessionCancelsPending pending;
    pending.ended(member, 10, ended_at, 8);
    EXPECT_FALSE(pending.has_ended(member)) << "still in its grace period";
    pending.cancel_written(member, first_command(12));
    EXPECT_TRUE(pending.has_ended(member));
    pending.ended(other, 11, ended_at, 8);
    pending.withdrawn(other);
    EXPECT_FALSE(pending.has_ended(other));
    pending.bound_again(member);
    EXPECT_FALSE(pending.has_ended(member));
}

// A session's end recorded by a cancel later discarded from the WAL is forgotten; one recorded before it is kept.
TEST(SessionCancelsPendingTest, DiscardingTheCancelForgetsTheSessionsEnd) {
    SessionCancelsPending pending;
    pending.cancel_written(member, first_command(12));
    pending.cancel_written(other, first_command(20));
    pending.discard_after(15);
    EXPECT_TRUE(pending.has_ended(member));
    EXPECT_FALSE(pending.has_ended(other));
}

// A second end recorded for a session already waiting does not move its deadline: the member's grace period runs from
// the first.
TEST(SessionCancelsPendingTest, ASecondEndDoesNotMoveTheDeadline) {
    SessionCancelsPending pending;
    pending.ended(member, 10, ended_at, 8);
    pending.ended(member, 12, ended_at + 5 * second, 8);
    EXPECT_EQ(due_at(pending, ended_at + 8 * second).size(), 1U);
}

// Records discarded from the WAL take the waits they started with them, and leave the others.
TEST(SessionCancelsPendingTest, DiscardingRecordsForgetsTheWaitsTheyStarted) {
    SessionCancelsPending pending;
    pending.ended(member, 10, ended_at, 8);
    pending.ended(other, 20, ended_at, 8);
    pending.discard_after(15);
    EXPECT_TRUE(pending.pending(member));
    EXPECT_FALSE(pending.pending(other));
}

// A command that cancelled as many orders as it could is followed by another, and one that cancelled fewer is not.
TEST(SessionCancelsPendingTest, AnotherCommandIsDueOnceTheWalHoldsEveryReportOfAFullOne) {
    SessionCancelsPending pending;
    pending.cancel_written(member, first_command(12));
    reports(pending, 12, 2);
    EXPECT_FALSE(pending.next_command_due()) << "the command may have a report still to come";
    reports(pending, 12, 1);
    ASSERT_TRUE(pending.next_command_due());
    ASSERT_EQ(pending.next_commands().size(), 1U);
    EXPECT_EQ(pending.next_commands()[0].identity, member);
    EXPECT_EQ(pending.next_commands()[0].orders_placed_through, 12);

    pending.cancel_written(member, later_command(20, 12));
    EXPECT_FALSE(pending.next_command_due());
    reports(pending, 20, 3);
    ASSERT_EQ(pending.next_commands().size(), 1U);
    EXPECT_EQ(pending.next_commands()[0].orders_placed_through, 12) << "every command of a cancel stops at the same order";
    pending.cancel_written(member, later_command(30, 12));
    reports(pending, 30, 2);
    pending.report_written(31);
    reports(pending, 30, 1);
    EXPECT_FALSE(pending.next_command_due()) << "a report of a later command said that command 30 had no more reports";
}

// Two sessions' cancels go on side by side, and a report of one command says nothing against another that is full.
TEST(SessionCancelsPendingTest, SeveralSessionsCancelsGoOnSideBySide) {
    SessionCancelsPending pending;
    pending.cancel_written(member, first_command(12));
    pending.cancel_written(other, first_command(13));
    reports(pending, 12, 3);
    reports(pending, 13, 3);
    const auto due = pending.next_commands();
    ASSERT_EQ(due.size(), 2U);
    EXPECT_EQ(due[0].identity, member);
    EXPECT_EQ(due[1].identity, other);
    pending.cancel_written(member, later_command(14, 12));
    ASSERT_EQ(pending.next_commands().size(), 1U);
    EXPECT_EQ(pending.next_commands()[0].identity, other);
}

// The member binds again while its cancel goes on: the cancel is still finished, the session counts as bound, and if its
// connection ends again, a later command of the old cancel does not end the new wait.
TEST(SessionCancelsPendingTest, ALaterCommandLeavesASessionBoundAgainAndItsNewWaitAlone) {
    SessionCancelsPending pending;
    pending.cancel_written(member, first_command(12));
    reports(pending, 12, 3);
    pending.bound_again(member);
    EXPECT_TRUE(pending.next_command_due());
    pending.cancel_written(member, later_command(20, 12));
    EXPECT_FALSE(pending.has_ended(member));
    pending.ended(member, 21, ended_at, 8);
    reports(pending, 20, 3);
    pending.cancel_written(member, later_command(30, 12));
    EXPECT_TRUE(pending.pending(member));

    // The new wait runs out: its cancel takes the place of the old one, whose orders it covers.
    pending.cancel_written(member, first_command(40));
    EXPECT_FALSE(pending.pending(member));
    reports(pending, 30, 3);
    EXPECT_FALSE(pending.next_command_due());
    reports(pending, 40, 3);
    ASSERT_EQ(pending.next_commands().size(), 1U);
    EXPECT_EQ(pending.next_commands()[0].orders_placed_through, 40);
}

// Where the latest command is discarded from the WAL, another is due after the one before it. Where the first is, the
// cancel is forgotten.
TEST(SessionCancelsPendingTest, DiscardingACommandGoesBackToTheOneBeforeIt) {
    SessionCancelsPending pending;
    pending.cancel_written(member, first_command(12));
    reports(pending, 12, 3);
    pending.cancel_written(member, later_command(20, 12));
    reports(pending, 20, 3);
    pending.cancel_written(member, later_command(30, 12));
    pending.cancel_written(other, first_command(31));
    EXPECT_FALSE(pending.next_command_due());
    pending.discard_after(15);
    ASSERT_EQ(pending.next_commands().size(), 1U);
    EXPECT_EQ(pending.next_commands()[0].identity, member);
    EXPECT_EQ(pending.next_commands()[0].orders_placed_through, 12);
    pending.discard_after(11);
    EXPECT_FALSE(pending.next_command_due());
}

} // namespaces

// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <utility>

#include <gtest/gtest.h>

#include <pubsub_itc_fw/InstancesBarredFromLeading.hpp>
#include <pubsub_itc_fw/LeaderStatement.hpp>
#include <pubsub_itc_fw/LeaseHolder.hpp>
#include <pubsub_itc_fw/LeaseParticipant.hpp>
#include <pubsub_itc_fw/LeaseVoter.hpp>
#include <pubsub_itc_fw/PeerStatementsFlag.hpp>
#include <pubsub_itc_fw/PreconditionAssertion.hpp>

namespace {

using Clock = std::chrono::steady_clock;
using std::chrono::milliseconds;

constexpr milliseconds lease_period{3000};
constexpr milliseconds drift_allowance{250};
const Clock::time_point start{};
const pubsub_itc_fw::PeerStatementsFlag no_statements{pubsub_itc_fw::PeerStatementsFlag::PeerAlwaysMayLead};
const pubsub_itc_fw::PeerStatementsFlag statements{pubsub_itc_fw::PeerStatementsFlag::SayWhetherPeerMayLead};
const pubsub_itc_fw::PeerStatementsFlag statements_when_needed{pubsub_itc_fw::PeerStatementsFlag::SayWhenPeerMayNotLead};

// Makes instance 1 the leader at epoch 1 with the arbiter's grant, at start + lease_period.
void make_first_instance_lead(pubsub_itc_fw::LeaseParticipant& participant) {
    const Clock::time_point now = start + lease_period;
    ASSERT_EQ(participant.begin_asking_to_lead(), 1);
    const int64_t request = participant.record_request(3, now);
    ASSERT_EQ(participant.on_grant(3, request, 1, now), pubsub_itc_fw::LeaseHolder::Event::BecameLeader);
}

} // un-named namespace

TEST(LeaseRulesTest, VoterGrantsNothingForOneLeasePeriodAfterStarting) {
    pubsub_itc_fw::LeaseVoter voter(lease_period, start, 0);
    EXPECT_EQ(voter.consider(1, 1, start + milliseconds{2999}).verdict, pubsub_itc_fw::LeaseVoter::Verdict::RefusedWhileRestarting);
    EXPECT_EQ(voter.consider(1, 1, start + lease_period).verdict, pubsub_itc_fw::LeaseVoter::Verdict::Granted);
}

TEST(LeaseRulesTest, VoterGrantsToOneInstanceUntilThePromiseRunsOut) {
    pubsub_itc_fw::LeaseVoter voter(lease_period, start, 0);
    const Clock::time_point granted_at = start + lease_period;
    EXPECT_EQ(voter.consider(1, 1, granted_at).verdict, pubsub_itc_fw::LeaseVoter::Verdict::Granted);
    EXPECT_EQ(voter.consider(2, 2, granted_at + milliseconds{2999}).verdict, pubsub_itc_fw::LeaseVoter::Verdict::RefusedPromisedElsewhere);
    EXPECT_EQ(voter.consider(2, 2, granted_at + lease_period).verdict, pubsub_itc_fw::LeaseVoter::Verdict::Granted);
}

TEST(LeaseRulesTest, VoterRenewsTheInstanceItHasPromisedTo) {
    pubsub_itc_fw::LeaseVoter voter(lease_period, start, 0);
    const Clock::time_point granted_at = start + lease_period;
    EXPECT_EQ(voter.consider(1, 1, granted_at).verdict, pubsub_itc_fw::LeaseVoter::Verdict::Granted);
    EXPECT_EQ(voter.consider(1, 1, granted_at + milliseconds{1000}).verdict, pubsub_itc_fw::LeaseVoter::Verdict::Granted);
    // The renewal moved the promise on, so the other instance is refused past the first expiry.
    EXPECT_EQ(voter.consider(2, 2, granted_at + milliseconds{3500}).verdict, pubsub_itc_fw::LeaseVoter::Verdict::RefusedPromisedElsewhere);
}

TEST(LeaseRulesTest, VoterNeverGrantsAnEpochBelowOneItHasGranted) {
    pubsub_itc_fw::LeaseVoter voter(lease_period, start, 6);
    const pubsub_itc_fw::LeaseVoter::Answer answer = voter.consider(1, 5, start + lease_period);
    EXPECT_EQ(answer.verdict, pubsub_itc_fw::LeaseVoter::Verdict::RefusedEpochBehind);
    EXPECT_EQ(answer.highest_epoch, 6);
}

TEST(LeaseRulesTest, VoterHeldForItsOwnInstanceGrantsNothingElse) {
    pubsub_itc_fw::LeaseVoter voter(lease_period, start, 0);
    voter.hold_for_self();
    EXPECT_EQ(voter.consider(2, 2, start + milliseconds{60'000}).verdict, pubsub_itc_fw::LeaseVoter::Verdict::RefusedPromisedElsewhere);
    voter.release_self();
    EXPECT_EQ(voter.consider(2, 2, start + milliseconds{60'000}).verdict, pubsub_itc_fw::LeaseVoter::Verdict::Granted);
}

TEST(LeaseRulesTest, VoterRejectsANonPositiveLeasePeriod) {
    EXPECT_THROW(pubsub_itc_fw::LeaseVoter(milliseconds{0}, start, 0), pubsub_itc_fw::PreconditionAssertion);
}

TEST(LeaseRulesTest, HolderCountsItsLeaseFromWhenTheRequestWasSent) {
    pubsub_itc_fw::LeaseHolder holder(lease_period, drift_allowance);
    holder.begin_candidacy(1);
    const int64_t request = holder.record_request(3, start);
    // The grant takes two seconds to arrive. The lease still runs from the send, less the drift allowance.
    EXPECT_EQ(holder.on_grant(3, request, 1, start + milliseconds{2000}), pubsub_itc_fw::LeaseHolder::Event::BecameLeader);
    EXPECT_EQ(holder.lease_expires_at(), start + lease_period - drift_allowance);
    EXPECT_TRUE(holder.acting(start + milliseconds{2749}));
    EXPECT_FALSE(holder.acting(start + milliseconds{2750}));
}

TEST(LeaseRulesTest, HolderIgnoresAGrantThatArrivesAfterItsLeaseWouldHaveEnded) {
    pubsub_itc_fw::LeaseHolder holder(lease_period, drift_allowance);
    holder.begin_candidacy(1);
    const int64_t request = holder.record_request(3, start);
    EXPECT_EQ(holder.on_grant(3, request, 1, start + milliseconds{2900}), pubsub_itc_fw::LeaseHolder::Event::Nothing);
    EXPECT_EQ(holder.state(), pubsub_itc_fw::LeaseHolder::State::Candidate);
}

TEST(LeaseRulesTest, HolderIgnoresAGrantForAnotherEpochOrFromTheWrongVoter) {
    pubsub_itc_fw::LeaseHolder holder(lease_period, drift_allowance);
    holder.begin_candidacy(5);
    const int64_t request = holder.record_request(3, start);
    EXPECT_EQ(holder.on_grant(2, request, 5, start), pubsub_itc_fw::LeaseHolder::Event::Nothing);
    const int64_t second = holder.record_request(3, start);
    EXPECT_EQ(holder.on_grant(3, second, 1, start), pubsub_itc_fw::LeaseHolder::Event::Nothing);
    EXPECT_EQ(holder.state(), pubsub_itc_fw::LeaseHolder::State::Candidate);
}

TEST(LeaseRulesTest, HolderLearnsOfANewerEpochFromARefusal) {
    pubsub_itc_fw::LeaseHolder holder(lease_period, drift_allowance);
    holder.begin_candidacy(5);
    const int64_t request = holder.record_request(3, start);
    EXPECT_EQ(holder.on_refusal(request, 6), pubsub_itc_fw::LeaseHolder::Event::NewerEpochKnown);
    const int64_t second = holder.record_request(3, start);
    EXPECT_EQ(holder.on_refusal(second, 5), pubsub_itc_fw::LeaseHolder::Event::Nothing);
}

// Every request that can be waiting for an answer is kept: a grant for the first of as many as there is room for is
// still matched to its request.
TEST(LeaseRulesTest, HolderMatchesAGrantToAnyRequestItHasRoomToKeep) {
    pubsub_itc_fw::LeaseHolder holder(lease_period, drift_allowance);
    holder.begin_candidacy(1);
    const int64_t first = holder.record_request(3, start);
    for (size_t n = 1; n < pubsub_itc_fw::LeaseHolder::max_outstanding_requests; ++n) {
        static_cast<void>(holder.record_request(3, start + milliseconds{static_cast<int64_t>(n)}));
    }
    EXPECT_EQ(holder.on_grant(3, first, 1, start + milliseconds{100}), pubsub_itc_fw::LeaseHolder::Event::BecameLeader);
    EXPECT_EQ(holder.lease_expires_at(), start + lease_period - drift_allowance);
}

// With more requests waiting than there is room for, the oldest gives way: a grant for it changes nothing, which can
// only cost a renewal, and a grant for the newest is matched.
TEST(LeaseRulesTest, HolderWithNoRoomForAnotherRequestForgetsTheOldest) {
    pubsub_itc_fw::LeaseHolder holder(lease_period, drift_allowance);
    holder.begin_candidacy(1);
    const int64_t first = holder.record_request(3, start);
    int64_t newest = first;
    for (size_t n = 1; n <= pubsub_itc_fw::LeaseHolder::max_outstanding_requests; ++n) {
        newest = holder.record_request(3, start + milliseconds{static_cast<int64_t>(n)});
    }
    EXPECT_EQ(holder.on_grant(3, first, 1, start + milliseconds{100}), pubsub_itc_fw::LeaseHolder::Event::Nothing);
    EXPECT_EQ(holder.state(), pubsub_itc_fw::LeaseHolder::State::Candidate);
    EXPECT_EQ(holder.on_grant(3, newest, 1, start + milliseconds{100}), pubsub_itc_fw::LeaseHolder::Event::BecameLeader);
}

// A request answered, by a grant or a refusal, is forgotten, so its room is used again and a second answer to it
// changes nothing.
TEST(LeaseRulesTest, HolderForgetsARequestOnceItIsAnswered) {
    pubsub_itc_fw::LeaseHolder holder(lease_period, drift_allowance);
    holder.begin_candidacy(1);
    const int64_t refused = holder.record_request(3, start);
    EXPECT_EQ(holder.on_refusal(refused, 1), pubsub_itc_fw::LeaseHolder::Event::Nothing);
    EXPECT_EQ(holder.on_grant(3, refused, 1, start), pubsub_itc_fw::LeaseHolder::Event::Nothing) << "a refused request was granted afterwards";
    const int64_t granted = holder.record_request(3, start);
    EXPECT_EQ(holder.on_grant(3, granted, 1, start), pubsub_itc_fw::LeaseHolder::Event::BecameLeader);
    EXPECT_EQ(holder.on_grant(3, granted, 1, start), pubsub_itc_fw::LeaseHolder::Event::Nothing) << "one request was granted twice";
}

// Leases from more voters than there is room for: the lease that runs out first gives way, so the holder never counts
// on a lease later than any it was granted, and acts on the latest.
TEST(LeaseRulesTest, HolderWithNoRoomForAnotherVotersLeaseForgetsTheOneThatRunsOutFirst) {
    pubsub_itc_fw::LeaseHolder holder(lease_period, drift_allowance);
    holder.begin_candidacy(1);
    const int64_t voters = static_cast<int64_t>(pubsub_itc_fw::LeaseHolder::max_voters_holding_leases) + 1;
    for (int64_t voter = 1; voter <= voters; ++voter) {
        const Clock::time_point sent = start + milliseconds{100 * voter};
        const int64_t request = holder.record_request(voter, sent);
        static_cast<void>(holder.on_grant(voter, request, 1, sent));
    }
    EXPECT_EQ(holder.lease_expires_at(), start + milliseconds{100 * voters} + lease_period - drift_allowance);
    EXPECT_TRUE(holder.acting(start + milliseconds{100 * voters} + lease_period - drift_allowance - milliseconds{1}));
    EXPECT_FALSE(holder.acting(start + milliseconds{100 * voters} + lease_period - drift_allowance));
}

TEST(LeaseRulesTest, HolderRejectsADriftAllowanceAsLongAsTheLease) {
    EXPECT_THROW(pubsub_itc_fw::LeaseHolder(lease_period, lease_period), pubsub_itc_fw::PreconditionAssertion);
}

TEST(LeaseRulesTest, ParticipantAsksInTheNextEpochInWhichItLeads) {
    pubsub_itc_fw::LeaseParticipant participant(2, lease_period, drift_allowance, start, 5, no_statements);
    ASSERT_TRUE(participant.may_ask_to_lead(start + lease_period));
    EXPECT_EQ(participant.begin_asking_to_lead(), 6);
}

TEST(LeaseRulesTest, ParticipantDoesNotAskToLeadWhileItsGrantToThePeerIsLive) {
    pubsub_itc_fw::LeaseParticipant participant(1, lease_period, drift_allowance, start, 0, no_statements);
    const Clock::time_point granted_at = start + lease_period;
    EXPECT_EQ(participant.on_peer_request(2, 2, granted_at).answer.verdict, pubsub_itc_fw::LeaseVoter::Verdict::Granted);
    EXPECT_FALSE(participant.may_ask_to_lead(granted_at + milliseconds{2999}));
    EXPECT_TRUE(participant.may_ask_to_lead(granted_at + lease_period));
}

TEST(LeaseRulesTest, ParticipantAskingToLeadRefusesItsPeer) {
    pubsub_itc_fw::LeaseParticipant participant(2, lease_period, drift_allowance, start, 0, no_statements);
    const Clock::time_point now = start + lease_period;
    EXPECT_EQ(participant.begin_asking_to_lead(), 2);
    const auto outcome = participant.on_peer_request(1, 1, now);
    EXPECT_EQ(outcome.answer.verdict, pubsub_itc_fw::LeaseVoter::Verdict::RefusedPromisedElsewhere);
    EXPECT_FALSE(outcome.gave_up_asking_to_lead);
}

TEST(LeaseRulesTest, ParticipantAskingToLeadGivesWayToAHigherEpoch) {
    pubsub_itc_fw::LeaseParticipant participant(1, lease_period, drift_allowance, start, 0, no_statements);
    const Clock::time_point now = start + lease_period;
    EXPECT_EQ(participant.begin_asking_to_lead(), 1);
    const auto outcome = participant.on_peer_request(2, 2, now);
    EXPECT_TRUE(outcome.gave_up_asking_to_lead);
    EXPECT_EQ(outcome.answer.verdict, pubsub_itc_fw::LeaseVoter::Verdict::Granted);
    EXPECT_EQ(participant.state(), pubsub_itc_fw::LeaseHolder::State::Idle);
}

TEST(LeaseRulesTest, LeaderDoesNotGiveWayToItsPeer) {
    pubsub_itc_fw::LeaseParticipant participant(1, lease_period, drift_allowance, start, 0, no_statements);
    const Clock::time_point now = start + lease_period;
    EXPECT_EQ(participant.begin_asking_to_lead(), 1);
    const int64_t request = participant.record_request(3, now);
    EXPECT_EQ(participant.on_grant(3, request, 1, now), pubsub_itc_fw::LeaseHolder::Event::BecameLeader);
    const auto outcome = participant.on_peer_request(2, 6, now);
    EXPECT_FALSE(outcome.gave_up_asking_to_lead);
    EXPECT_EQ(outcome.answer.verdict, pubsub_itc_fw::LeaseVoter::Verdict::RefusedPromisedElsewhere);
    EXPECT_TRUE(participant.acting(now));
}

TEST(LeaseRulesTest, ParticipantStopsWhenItsLeaseRunsOut) {
    pubsub_itc_fw::LeaseParticipant participant(1, lease_period, drift_allowance, start, 0, no_statements);
    const Clock::time_point now = start + lease_period;
    EXPECT_EQ(participant.begin_asking_to_lead(), 1);
    const int64_t request = participant.record_request(3, now);
    EXPECT_EQ(participant.on_grant(3, request, 1, now), pubsub_itc_fw::LeaseHolder::Event::BecameLeader);
    EXPECT_FALSE(participant.stop_if_lease_ran_out(now + milliseconds{2749}));
    EXPECT_TRUE(participant.stop_if_lease_ran_out(now + milliseconds{2750}));
    EXPECT_EQ(participant.state(), pubsub_itc_fw::LeaseHolder::State::Idle);
    // Having stopped, it no longer votes for itself, so its peer can now be granted.
    EXPECT_EQ(participant.on_peer_request(2, 2, now + milliseconds{2750}).answer.verdict, pubsub_itc_fw::LeaseVoter::Verdict::Granted);
}

TEST(LeaseRulesTest, ParticipantStopsAndWaitsOnLearningOfANewerEpoch) {
    pubsub_itc_fw::LeaseParticipant participant(1, lease_period, drift_allowance, start, 0, no_statements);
    const Clock::time_point now = start + lease_period;
    EXPECT_EQ(participant.begin_asking_to_lead(), 1);
    const int64_t request = participant.record_request(3, now);
    EXPECT_EQ(participant.on_refusal(request, 6, now, milliseconds{500}), pubsub_itc_fw::LeaseHolder::Event::NewerEpochKnown);
    EXPECT_EQ(participant.state(), pubsub_itc_fw::LeaseHolder::State::Idle);
    EXPECT_EQ(participant.highest_epoch(), 6);
    EXPECT_FALSE(participant.may_ask_to_lead(now + milliseconds{499}));
    ASSERT_TRUE(participant.may_ask_to_lead(now + milliseconds{500}));
    EXPECT_EQ(participant.begin_asking_to_lead(), 9);
}

TEST(LeaseRulesTest, TwoInstancesAskingAtOnceWithNoArbiterSettleOnOneLeader) {
    // Both ask at the same moment and the arbiter is down, so each has only the other's vote to win.
    // Without the rule that a candidate gives way to a higher epoch, each refuses the other and the
    // same thing can happen on every attempt (docs/availability/tla/traces/lease-6-no-yield-livelock.txt).
    const Clock::time_point now = start + lease_period;
    pubsub_itc_fw::LeaseParticipant first(1, lease_period, drift_allowance, start, 0, no_statements);
    pubsub_itc_fw::LeaseParticipant second(2, lease_period, drift_allowance, start, 0, no_statements);
    const int32_t first_epoch = first.begin_asking_to_lead();
    const int32_t second_epoch = second.begin_asking_to_lead();
    const int64_t first_request = first.record_request(2, now);
    const int64_t second_request = second.record_request(1, now);

    const auto first_answer = first.on_peer_request(2, second_epoch, now);
    const auto second_answer = second.on_peer_request(1, first_epoch, now);

    for (const auto& reply : {std::make_pair(&first, &second_answer), std::make_pair(&second, &first_answer)}) {
        pubsub_itc_fw::LeaseParticipant& asker = *reply.first;
        const int64_t request = &asker == &first ? first_request : second_request;
        const int64_t voter = &asker == &first ? 2 : 1;
        if (reply.second->answer.verdict == pubsub_itc_fw::LeaseVoter::Verdict::Granted) {
            static_cast<void>(asker.on_grant(voter, request, asker.epoch(), now));
        } else {
            static_cast<void>(asker.on_refusal(request, reply.second->answer.highest_epoch, now, milliseconds{500}));
        }
    }
    EXPECT_NE(first.acting(now), second.acting(now));
    EXPECT_TRUE(second.acting(now));
}

TEST(LeaseRulesTest, VoterRefusesAnInstanceAStatementSaysMayNotLead) {
    pubsub_itc_fw::LeaseVoter voter(lease_period, start, 0);
    voter.record_statement(pubsub_itc_fw::LeaderStatement{1, 5, 1, false});
    const Clock::time_point now = start + lease_period;
    EXPECT_EQ(voter.consider(2, 6, now).verdict, pubsub_itc_fw::LeaseVoter::Verdict::RefusedMayNotLead);
    EXPECT_EQ(voter.consider(1, 9, now).verdict, pubsub_itc_fw::LeaseVoter::Verdict::Granted);
}

TEST(LeaseRulesTest, VoterToldAnInstanceMayNotLeadRefusesItsRenewalsUntilToldOtherwise) {
    pubsub_itc_fw::LeaseVoter voter(lease_period, start, 0);
    const Clock::time_point granted_at = start + lease_period;
    EXPECT_EQ(voter.consider(1, 1, granted_at).verdict, pubsub_itc_fw::LeaseVoter::Verdict::Granted);
    // The leading sequencer says instance 1, which this voter has promised to, may not lead: its renewal is refused, so
    // that its lease runs out.
    voter.set_instances_said_may_not_lead(pubsub_itc_fw::InstancesBarredFromLeading{true, false});
    EXPECT_EQ(voter.consider(1, 1, granted_at + milliseconds{1000}).verdict, pubsub_itc_fw::LeaseVoter::Verdict::RefusedMayNotLead);
    // Once its promise to instance 1 runs out, the other instance may have the vote.
    EXPECT_EQ(voter.consider(2, 2, granted_at + lease_period).verdict, pubsub_itc_fw::LeaseVoter::Verdict::Granted);
    voter.set_instances_said_may_not_lead(pubsub_itc_fw::InstancesBarredFromLeading{});
    EXPECT_TRUE(voter.instances_said_may_not_lead().empty());
    EXPECT_EQ(voter.consider(1, 5, granted_at + 2 * lease_period).verdict, pubsub_itc_fw::LeaseVoter::Verdict::Granted);
}

TEST(LeaseRulesTest, VoterToldNeitherInstanceMayLeadRefusesBoth) {
    pubsub_itc_fw::LeaseVoter voter(lease_period, start, 0);
    voter.set_instances_said_may_not_lead(pubsub_itc_fw::InstancesBarredFromLeading{true, true});
    const Clock::time_point now = start + lease_period;
    EXPECT_EQ(voter.consider(1, 1, now).verdict, pubsub_itc_fw::LeaseVoter::Verdict::RefusedMayNotLead);
    EXPECT_EQ(voter.consider(2, 2, now).verdict, pubsub_itc_fw::LeaseVoter::Verdict::RefusedMayNotLead);
}

TEST(LeaseRulesTest, ParticipantAskingToLeadDoesNotGiveWayToAPeerItMayNotLetLead) {
    pubsub_itc_fw::LeaseParticipant participant(2, lease_period, drift_allowance, start, 0, no_statements);
    const Clock::time_point now = start + lease_period;
    EXPECT_EQ(participant.begin_asking_to_lead(), 2);
    participant.set_instances_said_may_not_lead(pubsub_itc_fw::InstancesBarredFromLeading{true, false});
    // The barred peer asks at a higher epoch. Giving way would only abandon this instance's own request, since the vote
    // would then be refused anyway.
    const auto outcome = participant.on_peer_request(1, 5, now);
    EXPECT_FALSE(outcome.gave_up_asking_to_lead);
    EXPECT_NE(outcome.answer.verdict, pubsub_itc_fw::LeaseVoter::Verdict::Granted);
    EXPECT_EQ(participant.state(), pubsub_itc_fw::LeaseHolder::State::Candidate);
}

TEST(LeaseRulesTest, VoterKeepsOnlyTheNewestStatement) {
    pubsub_itc_fw::LeaseVoter voter(lease_period, start, 0);
    const Clock::time_point now = start + lease_period;
    voter.record_statement(pubsub_itc_fw::LeaderStatement{1, 5, 2, false});
    // An older statement from the same leadership arrives late, and must not let instance 2 lead.
    voter.record_statement(pubsub_itc_fw::LeaderStatement{1, 5, 1, true});
    EXPECT_FALSE(voter.holds_statement(pubsub_itc_fw::LeaderStatement{1, 5, 1, true}));
    EXPECT_EQ(voter.consider(2, 6, now).verdict, pubsub_itc_fw::LeaseVoter::Verdict::RefusedMayNotLead);
    voter.record_statement(pubsub_itc_fw::LeaderStatement{1, 5, 3, true});
    EXPECT_TRUE(voter.holds_statement(pubsub_itc_fw::LeaderStatement{1, 5, 3, true}));
    EXPECT_EQ(voter.consider(2, 6, now).verdict, pubsub_itc_fw::LeaseVoter::Verdict::Granted);
}

TEST(LeaseRulesTest, AStatementFromALaterEpochReplacesOneWithAHigherNumber) {
    pubsub_itc_fw::LeaseVoter voter(lease_period, start, 0);
    voter.record_statement(pubsub_itc_fw::LeaderStatement{1, 5, 7, false});
    voter.record_statement(pubsub_itc_fw::LeaderStatement{2, 6, 1, false});
    EXPECT_TRUE(voter.may_lead(2));
    EXPECT_FALSE(voter.may_lead(1));
}

TEST(LeaseRulesTest, VoterRejectsAStatementThatNamesNoLeader) {
    pubsub_itc_fw::LeaseVoter voter(lease_period, start, 0);
    EXPECT_THROW(voter.record_statement(pubsub_itc_fw::LeaderStatement{0, 5, 1, false}), pubsub_itc_fw::PreconditionAssertion);
    EXPECT_THROW(voter.record_statement(pubsub_itc_fw::LeaderStatement{1, 5, 0, false}), pubsub_itc_fw::PreconditionAssertion);
}

TEST(LeaseRulesTest, LeaderStartsEachLeadershipSayingItsPeerMayNotLead) {
    pubsub_itc_fw::LeaseParticipant participant(1, lease_period, drift_allowance, start, 0, statements);
    make_first_instance_lead(participant);
    EXPECT_FALSE(participant.statement().peer_may_lead);
    EXPECT_EQ(participant.statement().number, 1);
    EXPECT_EQ(participant.recorded_statement().instance_that_may_not_lead(), 2);
}

TEST(LeaseRulesTest, AnOldLeaderWhoseLeaseRanOutRefusesAPeerItsRecordSaysMayNotLead) {
    // An old leader that has not crashed, and whose lease has merely run out, would otherwise vote for a
    // peer lacking commands the engine acted on (docs/availability/tla/traces/behind-2-leader-keeps-no-record.txt).
    pubsub_itc_fw::LeaseParticipant participant(1, lease_period, drift_allowance, start, 0, statements);
    make_first_instance_lead(participant);
    const Clock::time_point later = start + lease_period + milliseconds{2750};
    ASSERT_TRUE(participant.stop_if_lease_ran_out(later));
    EXPECT_EQ(participant.on_peer_request(2, 2, later).answer.verdict, pubsub_itc_fw::LeaseVoter::Verdict::RefusedMayNotLead);
}

TEST(LeaseRulesTest, LeaderMayActWithoutItsPeerOnceThePeerEchoesTheStatement) {
    pubsub_itc_fw::LeaseParticipant participant(1, lease_period, drift_allowance, start, 0, statements);
    make_first_instance_lead(participant);
    EXPECT_FALSE(participant.may_act_without_peer());
    participant.note_echo_from_peer(5, 1);
    EXPECT_FALSE(participant.may_act_without_peer()) << "an echo for another epoch counts for nothing";
    participant.note_echo_from_peer(1, 1);
    EXPECT_TRUE(participant.may_act_without_peer());

    participant.peer_holds_everything();
    EXPECT_TRUE(participant.statement().peer_may_lead);
    EXPECT_EQ(participant.statement().number, 2);
    EXPECT_FALSE(participant.may_act_without_peer());
    EXPECT_EQ(participant.recorded_statement().instance_that_may_not_lead(), 0);

    participant.begin_running_without_peer();
    EXPECT_EQ(participant.statement().number, 3);
    participant.note_echo_from_peer(1, 2);
    EXPECT_FALSE(participant.may_act_without_peer()) << "an echo of an earlier statement must not count";
    participant.note_echo_from_peer(1, 3);
    EXPECT_TRUE(participant.may_act_without_peer());
}

TEST(LeaseRulesTest, LeaderMayActWithoutItsPeerOnlyOnceBothArbitersHoldTheStatement) {
    // One arbiter is not enough: if it stops and the other becomes active without the statement, the peer could be granted
    // the lead while lacking commands the leader acted on (docs/availability/tla/traces/behind-6-passive-arbiter-lacks-statement.txt).
    pubsub_itc_fw::LeaseParticipant participant(1, lease_period, drift_allowance, start, 0, statements);
    make_first_instance_lead(participant);
    const pubsub_itc_fw::LeaderStatement first{1, 1, 1, false};

    participant.note_held_by_arbiter(1, first, false);
    EXPECT_FALSE(participant.may_act_without_peer()) << "one arbiter alone must not be enough";
    participant.note_held_by_arbiter(1, first, false);
    EXPECT_FALSE(participant.may_act_without_peer()) << "the same arbiter twice is still one arbiter";
    participant.note_held_by_arbiter(3, first, false);
    EXPECT_FALSE(participant.may_act_without_peer()) << "an id outside the arbiter pool counts for nothing";
    participant.note_held_by_arbiter(2, pubsub_itc_fw::LeaderStatement{1, 5, 1, false}, false);
    EXPECT_FALSE(participant.may_act_without_peer()) << "a statement of another leadership counts for nothing";
    participant.note_held_by_arbiter(2, pubsub_itc_fw::LeaderStatement{2, 1, 1, false}, false);
    EXPECT_FALSE(participant.may_act_without_peer()) << "a statement of another instance counts for nothing";
    participant.note_held_by_arbiter(2, first, false);
    EXPECT_TRUE(participant.may_act_without_peer());

    participant.peer_holds_everything();
    participant.begin_running_without_peer();
    EXPECT_EQ(participant.statement().number, 3);
    EXPECT_FALSE(participant.may_act_without_peer()) << "confirmations of an earlier statement must not count";
    participant.note_held_by_arbiter(1, pubsub_itc_fw::LeaderStatement{1, 1, 3, false}, false);
    EXPECT_FALSE(participant.may_act_without_peer());
    participant.note_held_by_arbiter(2, pubsub_itc_fw::LeaderStatement{1, 1, 3, false}, false);
    EXPECT_TRUE(participant.may_act_without_peer());
}

TEST(LeaseRulesTest, LeaderMayActWithoutItsPeerOnceTheActiveArbiterConfirmsTheStatementAlone) {
    pubsub_itc_fw::LeaseParticipant participant(1, lease_period, drift_allowance, start, 0, statements);
    make_first_instance_lead(participant);
    participant.note_held_by_arbiter(2, pubsub_itc_fw::LeaderStatement{1, 5, 1, false}, true);
    EXPECT_FALSE(participant.may_act_without_peer()) << "an alone confirmation of another leadership counts for nothing";
    participant.note_held_by_arbiter(3, pubsub_itc_fw::LeaderStatement{1, 1, 1, false}, true);
    EXPECT_FALSE(participant.may_act_without_peer()) << "an id outside the arbiter pool counts for nothing, alone or not";
    participant.note_held_by_arbiter(2, pubsub_itc_fw::LeaderStatement{1, 1, 1, false}, true);
    EXPECT_TRUE(participant.may_act_without_peer());

    participant.peer_holds_everything();
    participant.begin_running_without_peer();
    EXPECT_FALSE(participant.may_act_without_peer()) << "an alone confirmation of an earlier statement must not count";
    participant.note_held_by_arbiter(2, pubsub_itc_fw::LeaderStatement{1, 1, 3, false}, true);
    EXPECT_TRUE(participant.may_act_without_peer());
}

TEST(LeaseRulesTest, SayingTheSameThingAgainDoesNotChangeTheStatement) {
    pubsub_itc_fw::LeaseParticipant participant(1, lease_period, drift_allowance, start, 0, statements);
    make_first_instance_lead(participant);
    participant.begin_running_without_peer();
    EXPECT_EQ(participant.statement().number, 1);
    participant.peer_holds_everything();
    participant.peer_holds_everything();
    EXPECT_EQ(participant.statement().number, 2);
}

TEST(LeaseRulesTest, APairThatMakesNoStatementsNeverStopsItsPeerLeading) {
    pubsub_itc_fw::LeaseParticipant participant(1, lease_period, drift_allowance, start, 0, no_statements);
    make_first_instance_lead(participant);
    EXPECT_EQ(participant.statement().leader_id, 0);
    EXPECT_EQ(participant.recorded_statement().instance_that_may_not_lead(), 0);
    EXPECT_THROW(participant.begin_running_without_peer(), pubsub_itc_fw::PreconditionAssertion);
    EXPECT_FALSE(participant.may_act_without_peer());
}

// The matching engine pair: a leadership starts by saying the peer may lead, and the leader says otherwise only for a
// reason of its own, which its voter then enforces as it does in the sequencer pair.
TEST(LeaseRulesTest, ALeaderThatSaysWhenItsPeerMayNotLeadStartsBySayingItMay) {
    pubsub_itc_fw::LeaseParticipant participant(1, lease_period, drift_allowance, start, 0, statements_when_needed);
    make_first_instance_lead(participant);
    EXPECT_EQ(participant.statement().leader_id, 1) << "it makes statements";
    EXPECT_TRUE(participant.statement().peer_may_lead);
    EXPECT_EQ(participant.statement().number, 1);
    EXPECT_EQ(participant.recorded_statement().instance_that_may_not_lead(), 0);
}

TEST(LeaseRulesTest, ALeaderThatSaysItsPeerMayNotLeadHasItsOwnVoterRefuseThePeer) {
    pubsub_itc_fw::LeaseParticipant participant(1, lease_period, drift_allowance, start, 0, statements_when_needed);
    make_first_instance_lead(participant);
    participant.say_peer_may_not_lead();
    EXPECT_FALSE(participant.statement().peer_may_lead);
    EXPECT_EQ(participant.statement().number, 2);
    EXPECT_EQ(participant.recorded_statement().instance_that_may_not_lead(), 2);

    const Clock::time_point later = start + lease_period + milliseconds{2750};
    ASSERT_TRUE(participant.stop_if_lease_ran_out(later));
    EXPECT_EQ(participant.on_peer_request(2, 2, later).answer.verdict, pubsub_itc_fw::LeaseVoter::Verdict::RefusedMayNotLead)
        << "the record outlives the leadership, as rule 11's does";
}

TEST(LeaseRulesTest, ALeaderCanSayItsPeerMayLeadAgain) {
    pubsub_itc_fw::LeaseParticipant participant(1, lease_period, drift_allowance, start, 0, statements_when_needed);
    make_first_instance_lead(participant);
    participant.say_peer_may_not_lead();
    participant.say_peer_may_not_lead();
    EXPECT_EQ(participant.statement().number, 2) << "saying the same thing again changes nothing";
    participant.say_peer_may_lead();
    EXPECT_TRUE(participant.statement().peer_may_lead);
    EXPECT_EQ(participant.statement().number, 3);
    EXPECT_EQ(participant.recorded_statement().instance_that_may_not_lead(), 0);
}

TEST(LeaseRulesTest, APairThatMakesNoStatementsCannotSayItsPeerMayNotLead) {
    pubsub_itc_fw::LeaseParticipant participant(1, lease_period, drift_allowance, start, 0, no_statements);
    make_first_instance_lead(participant);
    EXPECT_THROW(participant.say_peer_may_not_lead(), pubsub_itc_fw::PreconditionAssertion);
}

TEST(LeaseRulesTest, OnlyALeaderMakesStatements) {
    pubsub_itc_fw::LeaseParticipant participant(1, lease_period, drift_allowance, start, 0, statements);
    EXPECT_THROW(participant.begin_running_without_peer(), pubsub_itc_fw::PreconditionAssertion);
    EXPECT_THROW(participant.peer_holds_everything(), pubsub_itc_fw::PreconditionAssertion);
}

TEST(LeaseRulesTest, AnInstanceThatHoldsAStatementThatItMayNotLeadDoesNotAsk) {
    pubsub_itc_fw::LeaseParticipant participant(2, lease_period, drift_allowance, start, 0, statements);
    const Clock::time_point later = start + milliseconds{60'000};
    EXPECT_EQ(participant.record_peer_statement(pubsub_itc_fw::LeaderStatement{1, 1, 2, false}), 2);
    EXPECT_FALSE(participant.may_ask_to_lead(later));
    EXPECT_EQ(participant.record_peer_statement(pubsub_itc_fw::LeaderStatement{1, 1, 1, true}), 0) << "a late statement is not echoed";
    EXPECT_FALSE(participant.may_ask_to_lead(later));
    EXPECT_EQ(participant.record_peer_statement(pubsub_itc_fw::LeaderStatement{1, 1, 3, true}), 3);
    EXPECT_TRUE(participant.may_ask_to_lead(later));
}

TEST(LeaseRulesTest, ARestoredStatementIsHonouredAfterARestart) {
    pubsub_itc_fw::LeaseParticipant participant(2, lease_period, drift_allowance, start, 1, statements);
    participant.restore_recorded_statement(pubsub_itc_fw::LeaderStatement{1, 1, 1, false});
    EXPECT_FALSE(participant.may_ask_to_lead(start + milliseconds{60'000}));
}

// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <cstdint>

#include <gtest/gtest.h>

#include <pubsub_itc_fw/ConnectionID.hpp>

#include "BarredEngineRule.hpp"

namespace {

using sequencer::BarredEngineRule;

constexpr int64_t barred_process = 1000;
constexpr int64_t new_process = 2000;
const pubsub_itc_fw::ConnectionID barred_connection{7};
const pubsub_itc_fw::ConnectionID new_connection{9};

// Instance 1 barred, known to have started at barred_process on barred_connection.
const BarredEngineRule::Barred instance_one_barred{barred_process, barred_connection};

BarredEngineRule::Now following(int64_t process_started_ns, const pubsub_itc_fw::ConnectionID& connection, int64_t leading_engine_instance) {
    return BarredEngineRule::Now{false, process_started_ns, connection, leading_engine_instance};
}

TEST(BarredEngineRuleTest, ANewProcessMayLeadAgainOnceTheOtherEngineLeads) {
    EXPECT_TRUE(BarredEngineRule::may_lead_again(1, instance_one_barred, following(new_process, new_connection, 2)));
}

TEST(BarredEngineRuleTest, TheProcessBarredNeverMayLeadAgainHoweverLongItFollows) {
    EXPECT_FALSE(BarredEngineRule::may_lead_again(1, instance_one_barred, following(barred_process, barred_connection, 2)));
    EXPECT_FALSE(BarredEngineRule::may_lead_again(1, instance_one_barred, following(barred_process, new_connection, 2)));
}

TEST(BarredEngineRuleTest, ANewProcessWaitsUntilTheOtherEngineLeads) {
    EXPECT_FALSE(BarredEngineRule::may_lead_again(1, instance_one_barred, following(new_process, new_connection, 0)));
    EXPECT_FALSE(BarredEngineRule::may_lead_again(1, instance_one_barred, following(new_process, new_connection, 1)));
}

TEST(BarredEngineRuleTest, TheOtherEngineIsWhicheverInstanceWasNotBarred) {
    const BarredEngineRule::Barred instance_two_barred{barred_process, barred_connection};
    EXPECT_TRUE(BarredEngineRule::may_lead_again(2, instance_two_barred, following(new_process, new_connection, 1)));
    EXPECT_FALSE(BarredEngineRule::may_lead_again(2, instance_two_barred, following(new_process, new_connection, 2)));
}

TEST(BarredEngineRuleTest, AnAnswerThatSaysItLeadsOrGivesNoProcessWithdrawsNothing) {
    BarredEngineRule::Now leads = following(new_process, new_connection, 2);
    leads.answer_says_it_leads = true;
    EXPECT_FALSE(BarredEngineRule::may_lead_again(1, instance_one_barred, leads));
    EXPECT_FALSE(BarredEngineRule::may_lead_again(1, instance_one_barred, following(0, new_connection, 2)));
}

TEST(BarredEngineRuleTest, WhenTheBarredProcessNeverSaidWhenItStartedOnlyANewConnectionShowsANewProcess) {
    const BarredEngineRule::Barred unknown{0, barred_connection};
    EXPECT_FALSE(BarredEngineRule::may_lead_again(1, unknown, following(new_process, barred_connection, 2)));
    EXPECT_TRUE(BarredEngineRule::may_lead_again(1, unknown, following(new_process, new_connection, 2)));
}

} // namespaces

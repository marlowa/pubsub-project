// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <chrono>
#include <cstdint>
#include <utility>
#include <vector>

#include <gtest/gtest.h>

#include "GatewayOutageRule.hpp"

namespace sequencer {

namespace {

constexpr int16_t fix = 1;
constexpr int16_t binary = 2;
constexpr std::chrono::seconds wait{10};

using Kind = GatewayOutageRule::Report::Kind;

GatewayOutageRule::Clock::time_point at(int64_t seconds) {
    return GatewayOutageRule::Clock::time_point{std::chrono::seconds{seconds}};
}

// Two instances of each protocol's gateway, all connected to a sequencer that leads.
GatewayOutageRule with_every_gateway_up() {
    const std::vector<std::pair<int16_t, int16_t>> gateways{{fix, 1}, {fix, 2}, {binary, 1}, {binary, 2}};
    GatewayOutageRule rule{gateways, wait};
    rule.started_leading(at(0));
    for (const auto& [protocol, instance] : gateways) {
        rule.connected(protocol, instance, at(0));
    }
    return rule;
}

} // un-named namespace

TEST(GatewayOutageRuleTest, OneInstanceDownIsNeverReported) {
    GatewayOutageRule rule = with_every_gateway_up();
    rule.lost(fix, 1, 5, at(1));
    rule.lost(binary, 2, 5, at(1));
    EXPECT_TRUE(rule.check(at(1000)).empty());
    EXPECT_EQ(rule.outages(), 0);
}

TEST(GatewayOutageRuleTest, EveryInstanceOfOneProtocolDownIsReportedOnceAfterTheWait) {
    GatewayOutageRule rule = with_every_gateway_up();
    rule.lost(fix, 1, 5, at(100));
    rule.lost(fix, 2, 3, at(101));
    EXPECT_TRUE(rule.check(at(110)).empty());
    const std::vector<GatewayOutageRule::Report> reports = rule.check(at(111));
    ASSERT_EQ(reports.size(), 1U);
    EXPECT_EQ(reports[0].kind, Kind::OutageBegan);
    EXPECT_EQ(reports[0].protocol, fix);
    EXPECT_EQ(reports[0].instances, 2);
    EXPECT_EQ(reports[0].lasted, std::chrono::seconds{10});
    EXPECT_EQ(reports[0].sessions, 8);
    EXPECT_EQ(rule.outages(), 1);
    EXPECT_TRUE(rule.check(at(200)).empty());
}

TEST(GatewayOutageRuleTest, TheSessionsOfAnInstanceLostLongBeforeAreNotCountedAgain) {
    GatewayOutageRule rule = with_every_gateway_up();
    rule.lost(fix, 1, 5, at(100));
    rule.lost(fix, 2, 8, at(500));
    const std::vector<GatewayOutageRule::Report> reports = rule.check(at(510));
    ASSERT_EQ(reports.size(), 1U);
    EXPECT_EQ(reports[0].sessions, 8);
}

TEST(GatewayOutageRuleTest, TheReturnOfTheFirstInstanceIsReportedWithHowLongTheOutageLasted) {
    GatewayOutageRule rule = with_every_gateway_up();
    rule.lost(fix, 1, 0, at(100));
    rule.lost(fix, 2, 3, at(100));
    ASSERT_EQ(rule.check(at(110)).size(), 1U);
    rule.connected(fix, 2, at(130));
    EXPECT_EQ(rule.outages(), 0);
    const std::vector<GatewayOutageRule::Report> reports = rule.check(at(131));
    ASSERT_EQ(reports.size(), 1U);
    EXPECT_EQ(reports[0].kind, Kind::OutageEnded);
    EXPECT_EQ(reports[0].protocol, fix);
    EXPECT_EQ(reports[0].lasted, std::chrono::seconds{30});
    rule.connected(fix, 1, at(140));
    EXPECT_TRUE(rule.check(at(141)).empty());
}

TEST(GatewayOutageRuleTest, AnInstanceBackBeforeTheWaitIsOverLeavesNothingToReport) {
    GatewayOutageRule rule = with_every_gateway_up();
    rule.lost(fix, 1, 0, at(100));
    rule.lost(fix, 2, 0, at(100));
    rule.connected(fix, 1, at(105));
    EXPECT_TRUE(rule.check(at(200)).empty());
}

TEST(GatewayOutageRuleTest, GatewaysThatNeverConnectAreReported) {
    GatewayOutageRule rule{{{fix, 1}, {fix, 2}}, wait};
    rule.started_leading(at(50));
    EXPECT_TRUE(rule.check(at(59)).empty());
    ASSERT_EQ(rule.check(at(60)).size(), 1U);
}

TEST(GatewayOutageRuleTest, ASequencerThatDoesNotLeadReportsNothingAndWaitsAfreshWhenItLeads) {
    GatewayOutageRule rule{{{fix, 1}, {fix, 2}}, wait};
    rule.connected(fix, 1, at(0));
    rule.lost(fix, 1, 4, at(1));
    EXPECT_TRUE(rule.check(at(100)).empty());
    rule.started_leading(at(100));
    EXPECT_TRUE(rule.check(at(109)).empty());
    ASSERT_EQ(rule.check(at(110)).size(), 1U);
    rule.stopped_leading();
    EXPECT_EQ(rule.outages(), 0);
    rule.connected(fix, 1, at(120));
    EXPECT_TRUE(rule.check(at(121)).empty());
}

TEST(GatewayOutageRuleTest, GatewaysThatStopWhenTheDayHasEndedAreNotReported) {
    GatewayOutageRule rule = with_every_gateway_up();
    rule.note_the_day_has_ended();
    rule.lost(fix, 1, 5, at(100));
    rule.lost(fix, 2, 5, at(100));
    EXPECT_TRUE(rule.check(at(1000)).empty());
    EXPECT_EQ(rule.outages(), 0);
}

} // namespaces

// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <cstdint>

#include <gtest/gtest.h>

#include "ReplayStop.hpp"

namespace matching_engine_publisher {

namespace {

using Decision = ReplayStop::Decision;

constexpr bool subscribed = true;
constexpr bool not_subscribed = false;
constexpr int64_t last_report = 5000;

} // namespaces

TEST(ReplayStopTest, NothingIsDecidedBeforeTheRecorderHasSubscribed) {
    ReplayStop stop;
    EXPECT_EQ(stop.decide(not_subscribed, 0, last_report), Decision::NothingYet);
    EXPECT_EQ(stop.decide(not_subscribed, 0, last_report), Decision::NothingYet);
}

TEST(ReplayStopTest, NothingIsDecidedWhileTheRecorderIsSubscribedEvenWhenEverythingIsAcknowledged) {
    ReplayStop stop;
    EXPECT_EQ(stop.decide(subscribed, 0, last_report), Decision::NothingYet);
    EXPECT_EQ(stop.decide(subscribed, last_report, last_report), Decision::NothingYet);
}

TEST(ReplayStopTest, ARecorderThatStopsHavingAcknowledgedTheLastReportCompletesTheDay) {
    ReplayStop stop;
    EXPECT_EQ(stop.decide(subscribed, 0, last_report), Decision::NothingYet);
    EXPECT_EQ(stop.decide(not_subscribed, last_report, last_report), Decision::Stop);
}

TEST(ReplayStopTest, ARecorderThatStopsShortOfTheLastReportLeavesTheDayIncomplete) {
    ReplayStop stop;
    EXPECT_EQ(stop.decide(subscribed, 0, last_report), Decision::NothingYet);
    EXPECT_EQ(stop.decide(not_subscribed, last_report - 1, last_report), Decision::StopWithTheRecordIncomplete);
}

TEST(ReplayStopTest, ADayWithNoExecutionReportsIsCompleteOnceTheRecorderStops) {
    ReplayStop stop;
    EXPECT_EQ(stop.decide(subscribed, 0, 0), Decision::NothingYet);
    EXPECT_EQ(stop.decide(not_subscribed, 0, 0), Decision::Stop);
}

TEST(ReplayStopTest, ASubscriptionThatEndedBeforeThePublisherLookedStillCounts) {
    ReplayStop stop;
    stop.recorder_subscribed();
    EXPECT_EQ(stop.decide(not_subscribed, 0, 0), Decision::Stop);
}

TEST(ReplayStopTest, TheDecisionIsGivenOnlyOnce) {
    ReplayStop stop;
    EXPECT_EQ(stop.decide(subscribed, 0, last_report), Decision::NothingYet);
    EXPECT_EQ(stop.decide(not_subscribed, last_report, last_report), Decision::Stop);
    EXPECT_EQ(stop.decide(not_subscribed, last_report, last_report), Decision::NothingYet);
    EXPECT_EQ(stop.decide(subscribed, last_report, last_report), Decision::NothingYet);
}

} // namespaces

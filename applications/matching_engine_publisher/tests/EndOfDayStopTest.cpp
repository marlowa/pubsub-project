// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <chrono>
#include <cstdint>
#include <optional>

#include <gtest/gtest.h>

#include "EndOfDayStop.hpp"

namespace matching_engine_publisher {

namespace {

using Decision = EndOfDayStop::Decision;
using TimePoint = EndOfDayStop::Clock::time_point;

TimePoint at(int seconds) {
    return TimePoint{} + std::chrono::seconds(1000 + seconds);
}

constexpr bool leading = true;
constexpr bool following = false;

// Stays up 10 seconds after the end, and waits for the recorder for 60 seconds and the margin.
EndOfDayStop with_the_recorder() {
    EndOfDayStop stop(std::chrono::seconds(10), std::chrono::seconds(60));
    stop.last_execution_report_is(5000);
    return stop;
}

} // un-named namespace

TEST(EndOfDayStopTest, NothingIsDecidedBeforeTheDayEnds) {
    EndOfDayStop stop = with_the_recorder();
    EXPECT_EQ(stop.decide(at(0), leading, 5000, 5000), Decision::NothingYet);
    EXPECT_FALSE(stop.day_has_ended());
}

TEST(EndOfDayStopTest, WithoutTheRecorderItStopsOnceTheTimeToStayUpHasPassed) {
    EndOfDayStop stop(std::chrono::seconds(10), std::nullopt);
    stop.day_ended(at(0));
    EXPECT_EQ(stop.decide(at(9), leading, 0, 5000), Decision::NothingYet);
    EXPECT_EQ(stop.decide(at(10), leading, 0, 5000), Decision::Stop);
}

TEST(EndOfDayStopTest, WithNoTimeToStayUpItStopsAtOnce) {
    EndOfDayStop stop(std::chrono::seconds(0), std::nullopt);
    stop.day_ended(at(0));
    EXPECT_EQ(stop.decide(at(0), leading, 0, 5000), Decision::Stop);
}

TEST(EndOfDayStopTest, TheLeaderStopsOnceTheRecorderHasAcknowledgedTheDaysLastReport) {
    EndOfDayStop stop = with_the_recorder();
    stop.day_ended(at(0));
    EXPECT_EQ(stop.decide(at(10), leading, 4999, 5000), Decision::NothingYet);
    EXPECT_EQ(stop.decide(at(20), leading, 5000, 5000), Decision::Stop);
}

TEST(EndOfDayStopTest, TheLeaderStaysUpForTheTimeGivenEvenIfTheRecorderHasFinished) {
    EndOfDayStop stop = with_the_recorder();
    stop.day_ended(at(0));
    EXPECT_EQ(stop.decide(at(5), leading, 5000, 5000), Decision::NothingYet);
    EXPECT_EQ(stop.decide(at(10), leading, 5000, 5000), Decision::Stop);
}

TEST(EndOfDayStopTest, TheLeaderReportsTheDayIncompleteOnlyAfterTheRecordersWaitAndTheMargin) {
    EndOfDayStop stop = with_the_recorder();
    stop.day_ended(at(0));
    EXPECT_EQ(stop.decide(at(60), leading, 4000, 5000), Decision::NothingYet) << "the recorder may still be finishing";
    EXPECT_EQ(stop.decide(at(64), leading, 4000, 5000), Decision::NothingYet);
    EXPECT_EQ(stop.decide(at(65), leading, 4000, 5000), Decision::StopWithTheRecordIncomplete);
}

TEST(EndOfDayStopTest, AFollowerDoesNotWaitForTheRecorder) {
    EndOfDayStop stop = with_the_recorder();
    stop.day_ended(at(0));
    EXPECT_EQ(stop.decide(at(10), following, 0, 5000), Decision::Stop);
}

TEST(EndOfDayStopTest, TheDecisionToStopIsGivenOnce) {
    EndOfDayStop stop = with_the_recorder();
    stop.day_ended(at(0));
    EXPECT_EQ(stop.decide(at(70), leading, 0, 5000), Decision::StopWithTheRecordIncomplete);
    EXPECT_EQ(stop.decide(at(71), leading, 0, 5000), Decision::NothingYet);
    EXPECT_EQ(stop.decide(at(72), leading, 5000, 5000), Decision::NothingYet);
}

TEST(EndOfDayStopTest, TheReportTheBeginNamesIsWaitedForNotTheNewestWritten) {
    EndOfDayStop stop = with_the_recorder();
    stop.day_ended(at(0));
    // A publisher started after the day's reports were written has noted none of them as written.
    EXPECT_EQ(stop.decide(at(10), leading, 0, 0), Decision::NothingYet);
    EXPECT_EQ(stop.decide(at(11), leading, 5000, 0), Decision::Stop);
}

TEST(EndOfDayStopTest, WithoutTheBeginTheNewestReportWrittenIsWaitedFor) {
    EndOfDayStop stop(std::chrono::seconds(10), std::chrono::seconds(60));
    stop.day_ended(at(0));
    EXPECT_EQ(stop.decide(at(10), leading, 2999, 3000), Decision::NothingYet);
    EXPECT_EQ(stop.decide(at(11), leading, 3000, 3000), Decision::Stop);
}

TEST(EndOfDayStopTest, ADayWithNoExecutionReportNeedsNothingFromTheRecorder) {
    EndOfDayStop stop(std::chrono::seconds(10), std::chrono::seconds(60));
    stop.last_execution_report_is(0);
    stop.day_ended(at(0));
    EXPECT_EQ(stop.decide(at(10), leading, 0, 0), Decision::Stop);
}

TEST(EndOfDayStopTest, OnlyTheFirstEndCounts) {
    EndOfDayStop stop = with_the_recorder();
    stop.day_ended(at(0));
    stop.day_ended(at(50));
    EXPECT_EQ(stop.decide(at(65), leading, 0, 5000), Decision::StopWithTheRecordIncomplete);
}

} // namespaces

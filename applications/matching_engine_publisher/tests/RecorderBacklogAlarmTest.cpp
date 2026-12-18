// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <chrono>
#include <cstdint>

#include <gtest/gtest.h>

#include "RecorderBacklogAlarm.hpp"

namespace matching_engine_publisher {

namespace {

using Change = RecorderBacklogAlarm::Change;
using TimePoint = RecorderBacklogAlarm::Clock::time_point;

TimePoint at(int seconds) {
    return TimePoint{} + std::chrono::seconds(1000 + seconds);
}

} // un-named namespace

// The alarm is checked once a second and sounds when a report has waited 60 seconds.
class RecorderBacklogAlarmTest : public ::testing::Test {
  protected:
    RecorderBacklogAlarm alarm_{std::chrono::seconds(60), std::chrono::seconds(1)};

    // Checks once a second from @p first to @p last, writing a report before each check, and acknowledging each report that is
    // @p behind seconds old. Returns the first change seen, or None.
    Change run(int first, int last, int behind) {
        for (int second = first; second <= last; ++second) {
            alarm_.report_written(second);
            if (second - behind >= 0) {
                alarm_.acknowledged(second - behind);
            }
            const Change change = alarm_.check(at(second));
            if (change != Change::None) {
                return change;
            }
        }
        return Change::None;
    }
};

TEST_F(RecorderBacklogAlarmTest, NothingIsReportedBeforeThePublisherLeads) {
    alarm_.report_written(1);
    EXPECT_EQ(alarm_.check(at(0)), Change::None);
    EXPECT_EQ(alarm_.check(at(1000)), Change::None);
}

TEST_F(RecorderBacklogAlarmTest, ThePublisherWatchesOnlyWhileItLeads) {
    EXPECT_FALSE(alarm_.watching());
    alarm_.start_watching(at(0));
    EXPECT_TRUE(alarm_.watching());
    static_cast<void>(alarm_.stop_watching());
    EXPECT_FALSE(alarm_.watching());
}

TEST_F(RecorderBacklogAlarmTest, ARecorderThatAcknowledgesNothingIsReportedOnceAfterTheLimit) {
    alarm_.start_watching(at(0));
    alarm_.report_written(1);
    EXPECT_EQ(alarm_.check(at(1)), Change::None);
    EXPECT_EQ(alarm_.check(at(60)), Change::None);
    EXPECT_EQ(alarm_.check(at(61)), Change::Raised);
    EXPECT_EQ(alarm_.waiting_age(at(61)), std::chrono::seconds(60));
    EXPECT_TRUE(alarm_.raised());
    for (int second = 62; second < 200; ++second) {
        alarm_.report_written(second);
        EXPECT_EQ(alarm_.check(at(second)), Change::None);
    }
}

TEST_F(RecorderBacklogAlarmTest, ARecorderSteadilyBehindByLessThanTheLimitIsNotReported) {
    alarm_.start_watching(at(0));
    // Under load, with acknowledgements always some seconds behind, the venue is never wholly caught up.
    EXPECT_EQ(run(0, 600, 30), Change::None);
    EXPECT_FALSE(alarm_.raised());
}

TEST_F(RecorderBacklogAlarmTest, ARecorderThatFallsBehindIsReportedAndThenToldCaughtUp) {
    alarm_.start_watching(at(0));
    EXPECT_EQ(run(0, 10, 0), Change::None);
    // Acknowledgements stop at 10 while reports go on being written.
    for (int second = 11; second <= 70; ++second) {
        alarm_.report_written(second);
        EXPECT_EQ(alarm_.check(at(second)), Change::None) << "at " << second;
    }
    alarm_.report_written(71);
    EXPECT_EQ(alarm_.check(at(71)), Change::Raised);
    // Halfway through catching up it is still behind, so nothing changes.
    alarm_.acknowledged(40);
    alarm_.report_written(72);
    EXPECT_EQ(alarm_.check(at(72)), Change::None);
    // Every report written before the previous check is acknowledged.
    alarm_.acknowledged(72);
    alarm_.report_written(73);
    EXPECT_EQ(alarm_.check(at(73)), Change::Cleared);
    EXPECT_FALSE(alarm_.raised());
    EXPECT_EQ(alarm_.check(at(74)), Change::None);
}

TEST_F(RecorderBacklogAlarmTest, TheAgeIsThatOfTheOldestReportStillWaiting) {
    alarm_.start_watching(at(0));
    for (int second = 1; second <= 50; ++second) {
        alarm_.report_written(second);
        static_cast<void>(alarm_.check(at(second)));
    }
    alarm_.acknowledged(20);
    static_cast<void>(alarm_.check(at(50)));
    EXPECT_EQ(alarm_.waiting_age(at(50)), std::chrono::seconds(29));
}

TEST_F(RecorderBacklogAlarmTest, AnAcknowledgementInTimeMeansNoReport) {
    alarm_.start_watching(at(0));
    alarm_.report_written(5);
    EXPECT_EQ(alarm_.check(at(1)), Change::None);
    EXPECT_EQ(alarm_.check(at(59)), Change::None);
    alarm_.acknowledged(5);
    EXPECT_EQ(alarm_.check(at(61)), Change::None);
    EXPECT_EQ(alarm_.waiting_age(at(61)), std::chrono::seconds(0));
}

TEST_F(RecorderBacklogAlarmTest, AnAcknowledgementGoesOnlyForward) {
    alarm_.start_watching(at(0));
    alarm_.acknowledged(100);
    alarm_.acknowledged(40);
    EXPECT_EQ(alarm_.acknowledged_through(), 100);
    alarm_.report_written(90);
    EXPECT_EQ(alarm_.check(at(100)), Change::None);
    EXPECT_EQ(alarm_.waiting_age(at(100)), std::chrono::seconds(0));
}

TEST_F(RecorderBacklogAlarmTest, APublisherThatStartsToLeadCountsWhatIsWaitingFromThen) {
    // Written while it followed, and never acknowledged to it.
    alarm_.report_written(500);
    alarm_.start_watching(at(100));
    EXPECT_EQ(alarm_.check(at(159)), Change::None);
    EXPECT_EQ(alarm_.check(at(160)), Change::Raised);
}

TEST_F(RecorderBacklogAlarmTest, APublisherThatStopsLeadingStopsReporting) {
    alarm_.start_watching(at(0));
    alarm_.report_written(1);
    EXPECT_EQ(alarm_.check(at(1)), Change::None);
    EXPECT_EQ(alarm_.check(at(61)), Change::Raised);
    EXPECT_TRUE(alarm_.stop_watching());
    EXPECT_FALSE(alarm_.raised());
    alarm_.report_written(2);
    EXPECT_EQ(alarm_.check(at(500)), Change::None);
    EXPECT_FALSE(alarm_.stop_watching());
}

TEST_F(RecorderBacklogAlarmTest, AnOutageLongerThanTheSamplesCoverIsStillReportedAndCleared) {
    alarm_.start_watching(at(0));
    // An hour with nothing acknowledged: many more checks than there are places for samples.
    Change seen = Change::None;
    for (int second = 1; second <= 3600; ++second) {
        alarm_.report_written(second);
        const Change change = alarm_.check(at(second));
        if (change != Change::None) {
            EXPECT_EQ(seen, Change::None) << "a second change at " << second;
            seen = change;
        }
    }
    EXPECT_EQ(seen, Change::Raised);
    EXPECT_GE(alarm_.waiting_age(at(3600)), std::chrono::seconds(3599));
    // Catching up: acknowledgements reach the reports of a minute ago, then of a second ago.
    alarm_.acknowledged(3540);
    alarm_.report_written(3601);
    EXPECT_EQ(alarm_.check(at(3601)), Change::None);
    alarm_.acknowledged(3601);
    alarm_.report_written(3602);
    EXPECT_EQ(alarm_.check(at(3602)), Change::Cleared);
}

TEST_F(RecorderBacklogAlarmTest, AFreshOutageAfterCatchingUpIsReportedAgain) {
    alarm_.start_watching(at(0));
    alarm_.report_written(1);
    EXPECT_EQ(alarm_.check(at(1)), Change::None);
    EXPECT_EQ(alarm_.check(at(61)), Change::Raised);
    alarm_.acknowledged(1);
    EXPECT_EQ(alarm_.check(at(62)), Change::Cleared);
    alarm_.report_written(2);
    EXPECT_EQ(alarm_.check(at(63)), Change::None);
    EXPECT_EQ(alarm_.check(at(122)), Change::None);
    EXPECT_EQ(alarm_.check(at(123)), Change::Raised);
}

} // namespaces

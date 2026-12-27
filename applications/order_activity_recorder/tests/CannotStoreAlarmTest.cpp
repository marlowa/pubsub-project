// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <chrono>
#include <optional>

#include <gtest/gtest.h>

#include "CannotStoreAlarm.hpp"

namespace order_activity_recorder {

namespace {

using Change = CannotStoreAlarm::Change;
using TimePoint = CannotStoreAlarm::Clock::time_point;

TimePoint at(int seconds) {
    return TimePoint{} + std::chrono::seconds(1000 + seconds);
}

} // un-named namespace

class CannotStoreAlarmTest : public ::testing::Test {
  protected:
    CannotStoreAlarm alarm_{std::chrono::seconds(60)};
};

TEST_F(CannotStoreAlarmTest, ALostConnectionIsReportedOnceWhenItHasLastedAndOnceWhenItIsBack) {
    EXPECT_EQ(alarm_.check(at(0)), Change::None);
    alarm_.disconnected(at(0), "all brokers down");
    EXPECT_EQ(alarm_.check(at(59)), Change::None);
    alarm_.disconnected(at(59), "still down");
    EXPECT_EQ(alarm_.check(at(60)), Change::Raised);
    EXPECT_EQ(alarm_.why(), "still down");
    EXPECT_EQ(alarm_.check(at(1000)), Change::None);
    alarm_.connected();
    EXPECT_EQ(alarm_.check(at(1001)), Change::Cleared);
    EXPECT_EQ(alarm_.check(at(1002)), Change::None);
}

TEST_F(CannotStoreAlarmTest, ItSaysSinceWhenThereHasBeenNoConnection) {
    EXPECT_FALSE(alarm_.disconnected_since().has_value());
    alarm_.disconnected(at(10), "all brokers down");
    alarm_.disconnected(at(20), "still down");
    const std::optional<TimePoint> lost_since = alarm_.disconnected_since();
    if (!lost_since.has_value()) {
        FAIL() << "the alarm holds no time at which the connection was lost";
    }
    EXPECT_EQ(*lost_since, at(10)) << "a connection still lost keeps the time it was first lost";
    alarm_.connected();
    EXPECT_FALSE(alarm_.disconnected_since().has_value());
}

TEST_F(CannotStoreAlarmTest, AConnectionBackInTimeIsNotReported) {
    alarm_.disconnected(at(0), "restarting");
    alarm_.connected();
    EXPECT_EQ(alarm_.check(at(100)), Change::None);
    alarm_.disconnected(at(100), "restarting");
    EXPECT_EQ(alarm_.check(at(159)), Change::None);
}

TEST_F(CannotStoreAlarmTest, NotKnowingWhereToResumeIsReported) {
    alarm_.position_unknown(at(0), "no such topic");
    EXPECT_EQ(alarm_.check(at(60)), Change::Raised);
    EXPECT_EQ(alarm_.why(), "no such topic");
    alarm_.position_known();
    EXPECT_EQ(alarm_.check(at(61)), Change::Cleared);
}

TEST_F(CannotStoreAlarmTest, EventsWaitingAreReportedOnlyWhileNoneIsStored) {
    alarm_.event_waiting(at(0));
    alarm_.event_waiting(at(30));
    alarm_.event_stored(at(50));
    EXPECT_EQ(alarm_.check(at(109)), Change::None);
    EXPECT_EQ(alarm_.check(at(110)), Change::Raised);
    // Others are still waiting, as they always are while the venue is busy.
    alarm_.event_stored(at(120));
    EXPECT_EQ(alarm_.check(at(121)), Change::Cleared);
    EXPECT_EQ(alarm_.check(at(179)), Change::None);
    EXPECT_EQ(alarm_.check(at(180)), Change::Raised);
    alarm_.no_event_waiting();
    EXPECT_EQ(alarm_.check(at(181)), Change::Cleared);
    EXPECT_EQ(alarm_.check(at(1000)), Change::None);
}

TEST_F(CannotStoreAlarmTest, TheAlarmIsOverOnlyWhenEveryCauseIs) {
    alarm_.disconnected(at(0), "down");
    alarm_.event_waiting(at(10));
    EXPECT_EQ(alarm_.check(at(60)), Change::Raised);
    alarm_.connected();
    EXPECT_EQ(alarm_.check(at(61)), Change::None);
    alarm_.event_stored(at(62));
    EXPECT_EQ(alarm_.check(at(62)), Change::Cleared);
}

TEST_F(CannotStoreAlarmTest, AChangeOfRoleHasAProblemThatLastsToldAgain) {
    alarm_.disconnected(at(0), "down");
    EXPECT_EQ(alarm_.check(at(60)), Change::Raised);
    alarm_.role_changed();
    EXPECT_EQ(alarm_.check(at(61)), Change::Raised);
    EXPECT_EQ(alarm_.check(at(62)), Change::None);
    alarm_.connected();
    EXPECT_EQ(alarm_.check(at(63)), Change::Cleared);
}

TEST_F(CannotStoreAlarmTest, AChangeOfRoleEndsWhatOnlyMattersToALeader) {
    alarm_.position_unknown(at(0), "no such topic");
    alarm_.event_waiting(at(0));
    EXPECT_EQ(alarm_.check(at(60)), Change::Raised);
    alarm_.role_changed();
    EXPECT_EQ(alarm_.check(at(61)), Change::Cleared);
    EXPECT_EQ(alarm_.check(at(200)), Change::None);
    // A change of role with nothing wrong is not a problem.
    alarm_.role_changed();
    EXPECT_EQ(alarm_.check(at(300)), Change::None);
}

} // namespaces

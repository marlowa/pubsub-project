// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <gtest/gtest.h>

#include "ReplayPace.hpp"

#include <chrono>
#include <cstdint>

namespace matching_engine_publisher {

namespace {

const std::chrono::steady_clock::time_point started = std::chrono::steady_clock::time_point{} + std::chrono::hours(1);

} // namespaces

TEST(ReplayPaceTest, NothingIsAllowedBeforeOrAtTheStart) {
    const ReplayPace pace(100'000, started);
    EXPECT_EQ(pace.allowed_by(started - std::chrono::seconds(1)), 0);
    EXPECT_EQ(pace.allowed_by(started), 0);
}

TEST(ReplayPaceTest, AllowsTheRateTimesTheTimeSinceTheStart) {
    const ReplayPace pace(100'000, started);
    EXPECT_EQ(pace.allowed_by(started + std::chrono::milliseconds(1)), 100);
    EXPECT_EQ(pace.allowed_by(started + std::chrono::seconds(1)), 100'000);
    EXPECT_EQ(pace.allowed_by(started + std::chrono::milliseconds(2500)), 250'000);
}

TEST(ReplayPaceTest, RoundsDownWithinAReport) {
    const ReplayPace pace(3, started);
    EXPECT_EQ(pace.allowed_by(started + std::chrono::milliseconds(333)), 0);
    EXPECT_EQ(pace.allowed_by(started + std::chrono::milliseconds(334)), 1);
    EXPECT_EQ(pace.allowed_by(started + std::chrono::milliseconds(999)), 2);
    EXPECT_EQ(pace.allowed_by(started + std::chrono::seconds(1)), 3);
}

TEST(ReplayPaceTest, AHighRateOverALongReplayDoesNotOverflow) {
    const ReplayPace pace(10'000'000, started);
    const int64_t a_day_in_seconds = 24 * 60 * 60;
    EXPECT_EQ(pace.allowed_by(started + std::chrono::seconds(a_day_in_seconds) + std::chrono::nanoseconds(500)), a_day_in_seconds * 10'000'000 + 5);
}

} // namespaces

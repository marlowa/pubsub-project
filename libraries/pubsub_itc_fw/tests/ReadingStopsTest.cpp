// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <chrono>

#include <gtest/gtest.h>

#include <pubsub_itc_fw/ReadingStops.hpp>

using pubsub_itc_fw::ReadingStops;

namespace {

constexpr auto limit = std::chrono::seconds(5);
constexpr ReadingStops::TimePoint start{std::chrono::hours(1)};

} // namespaces

TEST(ReadingStopsTest, ManyStopsAreOneCountWhichIsNotReportedTwice) {
    ReadingStops stops;
    for (int stop = 0; stop < 1000; ++stop) {
        stops.stopped(start);
        EXPECT_FALSE(stops.started_again(start + std::chrono::milliseconds(1)).has_value());
    }
    EXPECT_EQ(stops.take_stops_to_report(), 1000);
    EXPECT_EQ(stops.take_stops_to_report(), 0);
}

TEST(ReadingStopsTest, AStopThatLastsIsReportedOnceAndSoIsItsEnd) {
    ReadingStops stops;
    stops.stopped(start);
    EXPECT_FALSE(stops.long_stop(start + limit - std::chrono::milliseconds(1), limit).has_value());
    EXPECT_EQ(stops.long_stop(start + limit, limit), limit);
    EXPECT_FALSE(stops.long_stop(start + 2 * limit, limit).has_value()) << "the same stop was reported twice";
    EXPECT_EQ(stops.started_again(start + 3 * limit), 3 * limit);
}

TEST(ReadingStopsTest, StopsThatEndSoonAreNeverALongStopHoweverManyThereAre) {
    ReadingStops stops;
    for (int second = 0; second < 60; ++second) {
        const auto now = start + std::chrono::seconds(second);
        stops.stopped(now);
        EXPECT_FALSE(stops.long_stop(now + std::chrono::milliseconds(900), limit).has_value());
        EXPECT_FALSE(stops.started_again(now + std::chrono::milliseconds(950)).has_value());
    }
    EXPECT_FALSE(stops.long_stop(start + std::chrono::hours(1), limit).has_value()) << "a connection being read was reported as stopped";
}

TEST(ReadingStopsTest, ASecondLongStopIsReportedToo) {
    ReadingStops stops;
    stops.stopped(start);
    EXPECT_TRUE(stops.long_stop(start + limit, limit).has_value());
    EXPECT_TRUE(stops.started_again(start + limit).has_value());
    stops.stopped(start + 2 * limit);
    EXPECT_TRUE(stops.long_stop(start + 3 * limit, limit).has_value());
}

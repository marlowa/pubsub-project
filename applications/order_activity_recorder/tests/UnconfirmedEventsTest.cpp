// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <chrono>
#include <cstdint>
#include <optional>
#include <vector>

#include <gtest/gtest.h>

#include "UnconfirmedEvents.hpp"

namespace order_activity_recorder {

namespace {

using TimePoint = UnconfirmedEvents::Clock::time_point;

TimePoint at(int seconds) {
    return TimePoint{} + std::chrono::seconds(seconds);
}

} // un-named namespace

TEST(UnconfirmedEventsTest, OneConfirmationCoversEveryEventBeforeIt) {
    UnconfirmedEvents events;
    EXPECT_EQ(events.oldest_handed_over(), std::nullopt);
    events.add(2, at(1));
    events.add(5, at(2));
    events.add(9, at(3));
    EXPECT_EQ(events.count(), 3);
    EXPECT_EQ(events.oldest_handed_over(), at(1));
    EXPECT_EQ(events.confirm_through(5), std::optional<int64_t>(5));
    EXPECT_EQ(events.count(), 1);
    EXPECT_EQ(events.oldest_handed_over(), at(3));
    EXPECT_EQ(events.confirm_through(9), std::optional<int64_t>(9));
    EXPECT_EQ(events.count(), 0);
}

TEST(UnconfirmedEventsTest, ARecordWithNoEventIsFinishedWithTheEventBeforeIt) {
    UnconfirmedEvents events;
    EXPECT_TRUE(events.pass_over(1));
    events.add(2, at(1));
    EXPECT_FALSE(events.pass_over(3));
    EXPECT_FALSE(events.pass_over(4));
    events.add(5, at(2));
    EXPECT_FALSE(events.pass_over(6));
    EXPECT_EQ(events.confirm_through(2), std::optional<int64_t>(4));
    EXPECT_EQ(events.confirm_through(5), std::optional<int64_t>(6));
    EXPECT_TRUE(events.pass_over(7));
}

TEST(UnconfirmedEventsTest, AConfirmationOfNoEventHeldChangesNothing) {
    UnconfirmedEvents events;
    EXPECT_EQ(events.confirm_through(10), std::nullopt);
    events.add(20, at(1));
    EXPECT_EQ(events.confirm_through(19), std::nullopt);
    EXPECT_EQ(events.count(), 1);
    events.clear();
    EXPECT_EQ(events.confirm_through(20), std::nullopt);
}

TEST(UnconfirmedEventsTest, EachEventConfirmedIsReportedWithWhenItWasHandedOverOldestFirst) {
    UnconfirmedEvents events;
    events.add(2, at(1));
    events.add(5, at(2));
    events.add(9, at(3));
    std::vector<TimePoint> handed_over;
    EXPECT_EQ(events.confirm_through(5, [&handed_over](TimePoint when) { handed_over.push_back(when); }), std::optional<int64_t>(5));
    EXPECT_EQ(handed_over, (std::vector<TimePoint>{at(1), at(2)}));
    handed_over.clear();
    EXPECT_EQ(events.confirm_through(4, [&handed_over](TimePoint when) { handed_over.push_back(when); }), std::nullopt);
    EXPECT_TRUE(handed_over.empty());
}

} // namespaces

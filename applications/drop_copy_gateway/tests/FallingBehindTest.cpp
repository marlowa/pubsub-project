// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <gtest/gtest.h>

#include "FallingBehind.hpp"

namespace drop_copy_gateway {

// Under the limit, and at it, nothing is reported.
TEST(FallingBehindTest, AtOrUnderTheLimitNothingIsReported) {
    FallingBehind falling_behind(100);
    EXPECT_EQ(falling_behind.note(150, 100), FallingBehind::Change::None);
    EXPECT_EQ(falling_behind.note(200, 100), FallingBehind::Change::None);
    EXPECT_EQ(falling_behind.records_behind(), 100);
}

// Going over the limit is reported once, however many pages stay over it.
TEST(FallingBehindTest, GoingOverTheLimitIsReportedOnce) {
    FallingBehind falling_behind(100);
    EXPECT_EQ(falling_behind.note(201, 100), FallingBehind::Change::FellBehind);
    EXPECT_EQ(falling_behind.records_behind(), 101);
    EXPECT_EQ(falling_behind.note(500, 150), FallingBehind::Change::None);
    EXPECT_EQ(falling_behind.note(900, 200), FallingBehind::Change::None);
}

// Coming back to the limit or under it is reported once, and going over again is reported again.
TEST(FallingBehindTest, CatchingUpIsReportedOnceAndFallingBehindAgainIsReportedAgain) {
    FallingBehind falling_behind(100);
    EXPECT_EQ(falling_behind.note(300, 100), FallingBehind::Change::FellBehind);
    EXPECT_EQ(falling_behind.note(300, 200), FallingBehind::Change::CaughtUp);
    EXPECT_EQ(falling_behind.note(300, 290), FallingBehind::Change::None);
    EXPECT_EQ(falling_behind.note(500, 290), FallingBehind::Change::FellBehind);
}

// A publisher whose last page said less than the session has looked at, such as one that has just started and appended
// nothing, gives 0, never a negative figure.
TEST(FallingBehindTest, ANewestBelowWhatWasLookedAtCountsAsNone) {
    FallingBehind falling_behind(100);
    EXPECT_EQ(falling_behind.note(10, 50), FallingBehind::Change::None);
    EXPECT_EQ(falling_behind.records_behind(), 0);
}

// After a reset the session is reported afresh if it is still behind.
TEST(FallingBehindTest, AfterAResetASessionStillBehindIsReportedAgain) {
    FallingBehind falling_behind(100);
    EXPECT_EQ(falling_behind.note(300, 100), FallingBehind::Change::FellBehind);
    falling_behind.reset();
    EXPECT_EQ(falling_behind.records_behind(), 0);
    EXPECT_EQ(falling_behind.note(300, 100), FallingBehind::Change::FellBehind);
}

} // namespaces

// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <gtest/gtest.h>

#include "WhereReportsStart.hpp"

namespace sequencer::tests {

TEST(WhereReportsStartTest, ReportsStartAfterTheNumberGivenAndAreNotMarked) {
    const WhereReportsStart start = where_reports_start(700, 900);
    EXPECT_EQ(start.after, 700);
    EXPECT_FALSE(start.possible_repeat) << "the member says it does not have them";
}

TEST(WhereReportsStartTest, TheWalsLastRecordIsANumberTheMemberCanHave) {
    const WhereReportsStart start = where_reports_start(900, 900);
    EXPECT_EQ(start.after, 900);
    EXPECT_FALSE(start.possible_repeat);
}

TEST(WhereReportsStartTest, ANumberAboveTheWalsLastRecordStartsFromTheBeginningOfTheDayMarked) {
    const WhereReportsStart start = where_reports_start(901, 900);
    EXPECT_EQ(start.after, 0);
    EXPECT_TRUE(start.possible_repeat) << "the member may have some of them";
}

} // namespaces

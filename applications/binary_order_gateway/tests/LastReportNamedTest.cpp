// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <gtest/gtest.h>

#include "LastReportNamed.hpp"

namespace binary_order_gateway::tests {

TEST(LastReportNamedTest, ANumberFromThisTradingDayIsUsed) {
    EXPECT_EQ(report_to_carry_on_after(1234, 20'261'228, 20'261'228), 1234);
}

TEST(LastReportNamedTest, ANumberFromAnotherTradingDayMeansEveryReportOfTheDay) {
    EXPECT_EQ(report_to_carry_on_after(1234, 20'261'227, 20'261'228), 0) << "from the day before";
    EXPECT_EQ(report_to_carry_on_after(1234, 0, 20'261'228), 0) << "with no day given";
}

TEST(LastReportNamedTest, AMemberThatHasKeptNothingIsSentEveryReportOfTheDay) {
    EXPECT_EQ(report_to_carry_on_after(0, 0, 20'261'228), 0);
    EXPECT_EQ(report_to_carry_on_after(0, 20'261'228, 20'261'228), 0);
}

TEST(LastReportNamedTest, ANegativeNumberMeansEveryReportOfTheDay) {
    EXPECT_EQ(report_to_carry_on_after(-1, 20'261'228, 20'261'228), 0);
}

} // namespaces

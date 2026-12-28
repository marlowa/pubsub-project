// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <cstddef>
#include <cstdint>

#include <gtest/gtest.h>

#include "ReportsNotYetTaken.hpp"

namespace {

using fix_common::ReportsNotYetTaken;
using Next = ReportsNotYetTaken::Next;

constexpr ReportsNotYetTaken::Limits limits{4096, 1'000'000};
constexpr size_t small_report = 10;

// Sends @p count small reports, each of which must need nothing done.
void send_quietly(ReportsNotYetTaken& reports, int64_t count) {
    for (int64_t sent = 0; sent < count; ++sent) {
        ASSERT_EQ(reports.sent(small_report, limits), Next::Nothing) << "report " << sent;
    }
}

} // un-named namespace

TEST(ReportsNotYetTakenTest, AsksOnceInEveryThousandOrSoReports) {
    ReportsNotYetTaken reports;
    send_quietly(reports, ReportsNotYetTaken::ask_every - 1);
    EXPECT_EQ(reports.sent(small_report, limits), Next::AskWhenTaken);
    reports.asked();
    send_quietly(reports, 500);
    reports.taken();
    EXPECT_EQ(reports.reports(), 500);
    send_quietly(reports, ReportsNotYetTaken::ask_every - 501);
    EXPECT_EQ(reports.sent(small_report, limits), Next::AskWhenTaken);
}

TEST(ReportsNotYetTakenTest, AMemberThatTakesNothingFallsBehindAtTheReportAfterTheLimit) {
    ReportsNotYetTaken reports;
    for (int64_t sent = 0; sent < limits.reports; ++sent) {
        if (reports.sent(small_report, limits) == Next::AskWhenTaken) {
            reports.asked();
        }
    }
    EXPECT_EQ(reports.reports(), limits.reports);
    EXPECT_EQ(reports.sent(small_report, limits), Next::FellBehind);
}

TEST(ReportsNotYetTakenTest, FewLargeReportsAreAskedAboutAndCanReachTheLimitOnBytes) {
    ReportsNotYetTaken reports;
    constexpr size_t large_report = 125'000;
    EXPECT_EQ(reports.sent(large_report, limits), Next::AskWhenTaken);
    reports.asked();
    for (int more = 0; more < 7; ++more) {
        EXPECT_EQ(reports.sent(large_report, limits), Next::Nothing);
    }
    EXPECT_EQ(reports.sent(large_report, limits), Next::FellBehind);
    reports.taken();
    EXPECT_EQ(reports.reports(), 8);
}

// What was sent after the first question may not have been taken when its answer comes.
TEST(ReportsNotYetTakenTest, AnAnswerCountsOnlyForWhatHadBeenSentAtTheFirstQuestion) {
    ReportsNotYetTaken reports;
    send_quietly(reports, 100);
    reports.asked();
    send_quietly(reports, 50);
    reports.asked();
    reports.taken();
    EXPECT_EQ(reports.reports(), 50);
    reports.taken();
    EXPECT_EQ(reports.reports(), 50) << "an answer to no question was counted";
    reports.asked();
    reports.taken();
    EXPECT_EQ(reports.reports(), 0);
}

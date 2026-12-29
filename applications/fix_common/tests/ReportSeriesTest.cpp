// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

// Tests for when a gateway may treat a report as the member's next one in the WAL after the last it sent. A series that goes on when it
// should not makes a resend count wrongly, and send the member reports on numbers that held others (docs/bug_list.md, BUG-0398).

#include <gtest/gtest.h>

#include "ReportSeries.hpp"
#include "SeqNumRanges.hpp"

namespace {

using fix_common::ReportSeries;
using fix_common::SeriesStep;

TEST(ReportSeriesTest, TheFirstReportStartsASeriesAndLaterOnesContinueIt) {
    ReportSeries series;
    EXPECT_EQ(series.next(3, 1, 100), SeriesStep::Starts);
    EXPECT_EQ(series.next(3, 1, 104), SeriesStep::Continues);
    EXPECT_EQ(series.next(3, 1, 109), SeriesStep::Continues);
}

TEST(ReportSeriesTest, AReportFromAnotherSequencerStartsASeries) {
    ReportSeries series;
    static_cast<void>(series.next(3, 1, 100));
    EXPECT_EQ(series.next(4, 1, 104), SeriesStep::Starts);
    EXPECT_EQ(series.next(4, 1, 105), SeriesStep::Continues);
}

TEST(ReportSeriesTest, AChangeOfLeaderStartsASeriesEvenOnTheSameConnection) {
    // The same instance leads again after another has: that other one may have written reports for the member that were never sent.
    ReportSeries series;
    static_cast<void>(series.next(3, 1, 100));
    EXPECT_EQ(series.next(3, 3, 104), SeriesStep::Starts);
    EXPECT_EQ(series.next(3, 3, 105), SeriesStep::Continues);
}

TEST(ReportSeriesTest, AReportThatCouldNotBeSentEndsTheSeries) {
    ReportSeries series;
    static_cast<void>(series.next(3, 1, 100));
    series.broken();
    EXPECT_EQ(series.next(3, 1, 104), SeriesStep::Starts);
    EXPECT_EQ(series.next(3, 1, 105), SeriesStep::Continues);
}

TEST(ReportSeriesTest, AnOlderReportIsASeriesOfItsOwn) {
    // Record 104 is sent a second time. Neither it nor the report after it can be counted together with what went before.
    ReportSeries series;
    static_cast<void>(series.next(3, 1, 100));
    static_cast<void>(series.next(3, 1, 104));
    static_cast<void>(series.next(3, 1, 108));
    EXPECT_EQ(series.next(3, 1, 104), SeriesStep::Starts);
    EXPECT_EQ(series.next(3, 1, 112), SeriesStep::Starts);
    EXPECT_EQ(series.next(3, 1, 113), SeriesStep::Continues);
}

} // namespaces

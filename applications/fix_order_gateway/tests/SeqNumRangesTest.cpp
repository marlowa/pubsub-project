// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

// Tests for the record of which outbound sequence numbers held an execution report.
//
// What is protected here is the fact a resend is built on. A number this record covers is
// replayed onto; a number it does not cover is gap-filled. Get the second case wrong in the
// permissive direction and the venue replays a report onto a number that held a heartbeat,
// which puts more messages into a range than it holds numbers -- the member counts every
// message it is handed, so the two sides come out of the resend disagreeing and the session
// dies on the venue's next message. That was BUG-0051.
//
// The end-to-end scenarios (ha_test.py 22, 23 and 40) exercise the common shapes. What they
// cannot reach is the arithmetic at the edges: ranges that abut, ranges that overlap, a query
// that straddles a boundary, and what trimming leaves behind. Those are here.

#include <gtest/gtest.h>

#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <vector>

#include "SeqNumRanges.hpp"

namespace {

using fix_common::ReportsToFetch;
using fix_common::SeqNumRange;
using fix_common::SeriesStep;
namespace ranges = fix_common::seq_num_ranges;

std::vector<SeqNumRange> made_of(std::initializer_list<SeqNumRange> entries) {
    return std::vector<SeqNumRange>{entries};
}

TEST(SeqNumRangesTest, AppendStartsARangeAndExtendsIt) {
    std::vector<SeqNumRange> recorded;
    ranges::append(recorded, 10, 1000, SeriesStep::Continues);
    ranges::append(recorded, 11, 1100, SeriesStep::Continues);
    ranges::append(recorded, 12, 1200, SeriesStep::Continues);

    ASSERT_EQ(recorded.size(), 1U);
    EXPECT_EQ(recorded[0].from_seq_num, 10);
    EXPECT_EQ(recorded[0].to_seq_num, 12);
}

TEST(SeqNumRangesTest, AppendStartsANewRangeWhenANumberIsSkipped) {
    // The skipped number held something the venue cannot replay -- a heartbeat, most often --
    // and the gap between the two runs is the whole point of keeping this.
    std::vector<SeqNumRange> recorded;
    ranges::append(recorded, 10, 1000, SeriesStep::Continues);
    ranges::append(recorded, 12, 1200, SeriesStep::Continues);

    ASSERT_EQ(recorded.size(), 2U);
    EXPECT_EQ(recorded[1].from_seq_num, 12);
    EXPECT_FALSE(ranges::covers(recorded, 11));
}

TEST(SeqNumRangesTest, AppendIgnoresANumberAlreadyCovered) {
    // A replay re-sends reports onto numbers this already covers. Recording them again would
    // describe the same numbers twice and, worse, out of order.
    std::vector<SeqNumRange> recorded = made_of({{10, 20}});
    ranges::append(recorded, 15, 1500, SeriesStep::Continues);

    ASSERT_EQ(recorded.size(), 1U);
    EXPECT_EQ(recorded[0].to_seq_num, 20);
}

TEST(SeqNumRangesTest, MergeJoinsRangesThatAbut) {
    // 5..9 and 10..12 are one run of numbers, and leaving them as two would still answer every
    // query correctly -- but the records travel on every session update, so they are joined.
    std::vector<SeqNumRange> recorded = made_of({{5, 9}});
    ranges::merge(recorded, made_of({{10, 12}}));

    ASSERT_EQ(recorded.size(), 1U);
    EXPECT_EQ(recorded[0].from_seq_num, 5);
    EXPECT_EQ(recorded[0].to_seq_num, 12);
}

TEST(SeqNumRangesTest, MergeIsIdempotentAndAcceptsOverlap) {
    // The sequencer merges what a gateway reports without knowing what it has already been
    // told. An update repeated after a retry, or one overlapping the last, must not corrupt it.
    std::vector<SeqNumRange> recorded = made_of({{5, 20}});
    ranges::merge(recorded, made_of({{5, 20}}));
    ranges::merge(recorded, made_of({{15, 25}}));

    ASSERT_EQ(recorded.size(), 1U);
    EXPECT_EQ(recorded[0].from_seq_num, 5);
    EXPECT_EQ(recorded[0].to_seq_num, 25);
}

TEST(SeqNumRangesTest, MergeSortsRangesArrivingOutOfOrder) {
    std::vector<SeqNumRange> recorded = made_of({{30, 40}});
    ranges::merge(recorded, made_of({{5, 10}}));

    ASSERT_EQ(recorded.size(), 2U);
    EXPECT_EQ(recorded[0].from_seq_num, 5);
    EXPECT_EQ(recorded[1].from_seq_num, 30);
}

TEST(SeqNumRangesTest, CoversIsInclusiveAtBothEnds) {
    const std::vector<SeqNumRange> recorded = made_of({{10, 12}});

    EXPECT_FALSE(ranges::covers(recorded, 9));
    EXPECT_TRUE(ranges::covers(recorded, 10));
    EXPECT_TRUE(ranges::covers(recorded, 12));
    EXPECT_FALSE(ranges::covers(recorded, 13));
}

TEST(SeqNumRangesTest, CountInCountsOnlyTheOverlap) {
    // This is what a resend asks the sequencer for, so counting one too many means one report
    // too many comes back and lands on a number that held something else.
    const std::vector<SeqNumRange> recorded = made_of({{10, 19}, {30, 39}});

    EXPECT_EQ(ranges::count_in(recorded, 1, 100), 20);
    EXPECT_EQ(ranges::count_in(recorded, 15, 34), 10); // 15..19 and 30..34
    EXPECT_EQ(ranges::count_in(recorded, 20, 29), 0);  // entirely between the two runs
    EXPECT_EQ(ranges::count_in(recorded, 19, 19), 1);  // a single number at a boundary
}

TEST(SeqNumRangesTest, CountInIsEmptyForAnInvertedRange) {
    const std::vector<SeqNumRange> recorded = made_of({{10, 19}});
    EXPECT_EQ(ranges::count_in(recorded, 19, 10), 0);
}

TEST(SeqNumRangesTest, FromSeqNumClipsTheRangeItStartsIn) {
    // Used to report only what has happened since the last update, so a range straddling the
    // watermark must come back clipped rather than whole or dropped.
    const std::vector<SeqNumRange> recorded = made_of({{10, 19}, {30, 39}});
    const std::vector<SeqNumRange> tail = ranges::from_seq_num(recorded, 15);

    ASSERT_EQ(tail.size(), 2U);
    EXPECT_EQ(tail[0].from_seq_num, 15);
    EXPECT_EQ(tail[0].to_seq_num, 19);
    EXPECT_EQ(tail[1].from_seq_num, 30);
}

TEST(SeqNumRangesTest, TrimKeepsTheMostRecentNumbersAndDropsTheRest) {
    // What is dropped becomes uncovered, which is the same state as a number that never held a
    // report: the venue gap-fills it. Retention therefore shortens a resend's reach without
    // ever making one wrong, which is why there is no second mechanism to keep in step.
    std::vector<SeqNumRange> recorded = made_of({{1, 100}});
    ranges::trim(recorded, 10);

    ASSERT_EQ(recorded.size(), 1U);
    EXPECT_EQ(recorded[0].from_seq_num, 91);
    EXPECT_EQ(recorded[0].to_seq_num, 100);
    EXPECT_FALSE(ranges::covers(recorded, 90));
}

TEST(SeqNumRangesTest, TrimLeavesAShortRecordAlone) {
    std::vector<SeqNumRange> recorded = made_of({{1, 5}});
    ranges::trim(recorded, 100);

    ASSERT_EQ(recorded.size(), 1U);
    EXPECT_EQ(recorded[0].from_seq_num, 1);
}

TEST(SeqNumRangesTest, TrimDropsWholeRangesThatFallBelowTheWindow) {
    std::vector<SeqNumRange> recorded = made_of({{1, 10}, {90, 100}});
    ranges::trim(recorded, 11);

    ASSERT_EQ(recorded.size(), 1U);
    EXPECT_EQ(recorded[0].from_seq_num, 90);
}

TEST(SeqNumRangesTest, AnEmptyRecordCoversNothingAndCountsNothing) {
    // The state a gateway is in when it takes on a session whose previous instance died
    // without reporting. Every number is uncovered, so the whole range is gap-filled and
    // nothing is guessed at.
    const std::vector<SeqNumRange> recorded;

    EXPECT_FALSE(ranges::covers(recorded, 1));
    EXPECT_EQ(ranges::count_in(recorded, 1, 1000), 0);
    EXPECT_TRUE(ranges::from_seq_num(recorded, 1).empty());
}

// The rest are about series: numbers whose reports follow one another in the WAL, so that the sequencer can find one from another by
// counting. A resend that counted across the end of a series would put reports on the wrong numbers (docs/bug_list.md, BUG-0398).

/// Numbers 1 to 5, a heartbeat on 6, 7 to 9, and then after a change of leader 10 to 12.
std::vector<SeqNumRange> two_series() {
    std::vector<SeqNumRange> recorded;
    for (int32_t number = 1; number <= 9; ++number) {
        if (number != 6) {
            ranges::append(recorded, number, 100 + number, number == 1 ? SeriesStep::Starts : SeriesStep::Continues);
        }
    }
    for (int32_t number = 10; number <= 12; ++number) {
        ranges::append(recorded, number, 200 + number, number == 10 ? SeriesStep::Starts : SeriesStep::Continues);
    }
    return recorded;
}

TEST(SeqNumRangesTest, ARangeRemembersItsSeriesAndItsLastRecord) {
    const std::vector<SeqNumRange> recorded = two_series();

    ASSERT_EQ(recorded.size(), 3U);
    EXPECT_EQ(recorded[0].to_seq_num, 5);
    EXPECT_EQ(recorded[0].series_position, 5);
    EXPECT_EQ(recorded[0].last_wal_seq_no, 105);
    // The heartbeat ended the range and not the series.
    EXPECT_EQ(recorded[1].series_start_seq_num, 1);
    EXPECT_EQ(recorded[1].series_position, 8);
    EXPECT_EQ(recorded[1].last_wal_seq_no, 109);
    // Number 10 follows 9 directly, and is kept apart from it.
    EXPECT_EQ(recorded[2].from_seq_num, 10);
    EXPECT_EQ(recorded[2].series_start_seq_num, 10);
    EXPECT_EQ(recorded[2].series_position, 3);
}

TEST(SeqNumRangesTest, AResendAsksForOneSeriesAtATimeAcrossHeartbeats) {
    const std::vector<SeqNumRange> recorded = two_series();

    const ReportsToFetch first = ranges::first_to_fetch(recorded, 2, 11).value_or(ReportsToFetch{});
    EXPECT_EQ(first.from_seq_num, 2);
    EXPECT_EQ(first.to_seq_num, 9);
    EXPECT_EQ(first.count, 7); // 2 to 5 and 7 to 9
    EXPECT_EQ(first.skip, 0);
    EXPECT_EQ(first.last_wal_seq_no, 109);

    const ReportsToFetch second = ranges::first_to_fetch(recorded, 10, 11).value_or(ReportsToFetch{});
    EXPECT_EQ(second.from_seq_num, 10);
    EXPECT_EQ(second.to_seq_num, 11);
    EXPECT_EQ(second.count, 2);
    EXPECT_EQ(second.skip, 1); // number 12, which was not asked for
    EXPECT_EQ(second.last_wal_seq_no, 212);

    EXPECT_FALSE(ranges::first_to_fetch(recorded, 12, 11).has_value());
}

TEST(SeqNumRangesTest, AResendThatEndsInsideARangeCountsFromTheEndOfThatRange) {
    const ReportsToFetch fetch = ranges::first_to_fetch(two_series(), 1, 3).value_or(ReportsToFetch{});
    EXPECT_EQ(fetch.count, 3);
    EXPECT_EQ(fetch.skip, 2);
    EXPECT_EQ(fetch.last_wal_seq_no, 105);
}

TEST(SeqNumRangesTest, NothingIsAskedForWhenNoNumberHeldAReport) {
    EXPECT_FALSE(ranges::first_to_fetch(two_series(), 6, 6).has_value());
    EXPECT_FALSE(ranges::first_to_fetch(two_series(), 13, 20).has_value());
    EXPECT_FALSE(ranges::first_to_fetch({}, 1, 20).has_value());
}

TEST(SeqNumRangesTest, ASeriesWithReportsMissingFromTheRecordIsAskedForInParts) {
    // The update that told of number 7 was lost, so the record does not say how many reports lie between 5 and 8, but the positions do.
    const std::vector<SeqNumRange> recorded = made_of({{1, 5, 1, 5, 105}, {8, 9, 1, 8, 109}});
    const ReportsToFetch fetch = ranges::first_to_fetch(recorded, 1, 9).value_or(ReportsToFetch{});
    EXPECT_EQ(fetch.to_seq_num, 5);
    EXPECT_EQ(fetch.last_wal_seq_no, 105);
}

TEST(SeqNumRangesTest, TwoSeriesAreAskedForSeparatelyEvenWhenTheirPositionsFollowOn) {
    // The start of the second series was lost from the record. What is left of it begins at position 6, and the first series ends at 5.
    const std::vector<SeqNumRange> recorded = made_of({{1, 5, 1, 5, 105}, {17, 19, 12, 8, 219}});
    const ReportsToFetch fetch = ranges::first_to_fetch(recorded, 1, 19).value_or(ReportsToFetch{});
    EXPECT_EQ(fetch.to_seq_num, 5);
    EXPECT_EQ(fetch.count, 5);
    EXPECT_EQ(fetch.last_wal_seq_no, 105);
}

TEST(SeqNumRangesTest, ARecordSentInPiecesComesOutTheSame) {
    // As the gateway sends it to the sequencer: each update holds what has happened since the last, and some of it twice.
    const std::vector<SeqNumRange> whole = two_series();
    std::vector<SeqNumRange> received;
    std::vector<SeqNumRange> so_far;
    for (int32_t number = 1; number <= 12; ++number) {
        if (number == 6) {
            continue;
        }
        const bool starts = number == 1 || number == 10;
        ranges::append(so_far, number, (number < 10 ? 100 : 200) + number, starts ? SeriesStep::Starts : SeriesStep::Continues);
        ranges::merge(received, ranges::from_seq_num(so_far, number - 1));
    }

    ASSERT_EQ(received.size(), whole.size());
    for (size_t index = 0; index < whole.size(); ++index) {
        EXPECT_EQ(received[index].from_seq_num, whole[index].from_seq_num);
        EXPECT_EQ(received[index].to_seq_num, whole[index].to_seq_num);
        EXPECT_EQ(received[index].series_start_seq_num, whole[index].series_start_seq_num);
        EXPECT_EQ(received[index].series_position, whole[index].series_position);
        EXPECT_EQ(received[index].last_wal_seq_no, whole[index].last_wal_seq_no);
    }
}

} // namespaces

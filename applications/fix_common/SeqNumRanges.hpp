#pragma once

// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <algorithm>
#include <cstdint> // IWYU pragma: keep
#include <iterator>
#include <optional>
#include <vector>

namespace fix_common {

/**
 * @brief An inclusive run of outbound sequence numbers that carried execution reports.
 *
 * Ranges rather than individual numbers because reports arrive in runs: a member sending
 * orders is sent a contiguous block of numbered reports, broken only when it goes quiet long
 * enough for a heartbeat to take a number. A burst of ten thousand orders is one range.
 *
 * A range also says where its last report is in the sequencer's WAL, and which series it belongs to. A series is a number of reports
 * that follow one another in the WAL with none of the member's other reports among them, so that within a series, and only there, one
 * report is found from another by counting. A heartbeat ends a range and not a series: it takes a number, and has no
 * record in the WAL. A change of sequencer leader ends both, because the new leader may write reports to the WAL a second time.
 */
struct SeqNumRange {
    int32_t from_seq_num{0};
    int32_t to_seq_num{0};           ///< inclusive
    int32_t series_start_seq_num{0}; ///< the number of the first report of the series, which is what tells one series from another
    int32_t series_position{0};      ///< how many reports the series has, up to and including the one on to_seq_num
    int64_t last_wal_seq_no{0};      ///< the WAL sequence number of the report on to_seq_num
};

/// Whether a report follows the one before it in the WAL, with none of the member's other reports between them (ReportSeries).
enum class SeriesStep : uint8_t { Starts, Continues };

/// Reports of one series that a resend asks the sequencer for: @c count of them, found by starting at the WAL record @c last_wal_seq_no,
/// counting the member's reports back from there, and passing over the first @c skip.
struct ReportsToFetch {
    int32_t from_seq_num{0}; ///< the lowest number wanted
    int32_t to_seq_num{0};   ///< the highest number wanted
    int32_t count{0};
    int32_t skip{0};
    int64_t last_wal_seq_no{0};
};

/**
 * @brief Which outbound sequence numbers carried a message the venue can replay.
 *
 * A resend rewinds a session's outbound number and refills the range from the sequencer's WAL,
 * which holds execution reports and nothing else. Every other message the member was sent -- a
 * Logon, a heartbeat, a reject, a report the gateway synthesised for an order the sequencer
 * never saw -- occupied a number in that range and cannot be produced again. FIX says to gap-fill
 * exactly those, and to do that the venue has to know which they were.
 *
 * These functions maintain that record. A number this covers carried a report and is replayed
 * onto; a number it does not cover is gap-filled, and it does not matter whether that is because
 * nothing replayable was there or because the record no longer reaches back that far. **The two
 * cases want the same treatment, which is why one record answers both** and no separate notion of
 * how far back the venue can vouch for is needed.
 *
 * See docs/availability/resend_provenance.md, and BUG-0051 for what filling every number with a
 * report instead does to a member.
 *
 * Every function here assumes the vector is sorted and non-overlapping, and that two ranges of one series do not meet, which is what
 * append() and merge() maintain. Two ranges of different series may meet, and are kept apart.
 */
namespace seq_num_ranges {

/// Records that @p seq_num held the report in WAL record @p wal_seq_no: extends the last range, or starts a new one. Numbers must arrive in
/// increasing order.
inline void append(std::vector<SeqNumRange>& ranges, int32_t seq_num, int64_t wal_seq_no, SeriesStep step) {
    if (!ranges.empty() && seq_num <= ranges.back().to_seq_num) {
        return; // already covered: a replay re-sending a number it recorded the first time
    }
    if (ranges.empty() || step == SeriesStep::Starts) {
        ranges.push_back(SeqNumRange{seq_num, seq_num, seq_num, 1, wal_seq_no});
        return;
    }
    SeqNumRange& last = ranges.back();
    if (last.to_seq_num + 1 == seq_num) {
        last.to_seq_num = seq_num;
        ++last.series_position;
        last.last_wal_seq_no = wal_seq_no;
        return;
    }
    const SeqNumRange after_a_break{seq_num, seq_num, last.series_start_seq_num, last.series_position + 1, wal_seq_no};
    ranges.push_back(after_a_break);
}

/// Folds `incoming` into `ranges`, joining ranges of one series that meet. Both must be sorted.
inline void merge(std::vector<SeqNumRange>& ranges, const std::vector<SeqNumRange>& incoming) {
    if (incoming.empty()) {
        return;
    }
    ranges.insert(ranges.end(), incoming.begin(), incoming.end());
    std::sort(ranges.begin(), ranges.end(), [](const SeqNumRange& left, const SeqNumRange& right) { return left.from_seq_num < right.from_seq_num; });

    std::vector<SeqNumRange> joined;
    joined.reserve(ranges.size());
    for (const SeqNumRange& range : ranges) {
        if (!joined.empty() && range.series_start_seq_num == joined.back().series_start_seq_num && range.from_seq_num <= joined.back().to_seq_num + 1) {
            if (range.to_seq_num > joined.back().to_seq_num) {
                const int32_t from_seq_num = joined.back().from_seq_num;
                joined.back() = range;
                joined.back().from_seq_num = from_seq_num;
            }
            continue;
        }
        joined.push_back(range);
    }
    ranges.swap(joined);
}

/// True when this number carried a report the venue can replay.
inline bool covers(const std::vector<SeqNumRange>& ranges, int32_t seq_num) {
    const auto next =
        std::upper_bound(ranges.begin(), ranges.end(), seq_num, [](int32_t value, const SeqNumRange& range) { return value < range.from_seq_num; });
    return next != ranges.begin() && seq_num <= std::prev(next)->to_seq_num;
}

/// How many covered numbers lie in [from, to] inclusive.
inline int32_t count_in(const std::vector<SeqNumRange>& ranges, int32_t from_seq_num, int32_t to_seq_num) {
    int32_t total = 0;
    for (const SeqNumRange& range : ranges) {
        if (range.from_seq_num > to_seq_num) {
            break;
        }
        const int32_t overlap_from = std::max(range.from_seq_num, from_seq_num);
        const int32_t overlap_to = std::min(range.to_seq_num, to_seq_num);
        if (overlap_from <= overlap_to) {
            total += overlap_to - overlap_from + 1;
        }
    }
    return total;
}

/// The ranges from `floor` upward, for shipping only what the far side has not been told.
inline std::vector<SeqNumRange> from_seq_num(const std::vector<SeqNumRange>& ranges, int32_t floor_seq_num) {
    std::vector<SeqNumRange> tail;
    for (const SeqNumRange& range : ranges) {
        if (range.to_seq_num < floor_seq_num) {
            continue;
        }
        tail.push_back(range);
        tail.back().from_seq_num = std::max(range.from_seq_num, floor_seq_num);
    }
    return tail;
}

/**
 * @brief The reports to ask the sequencer for first, to send again those on the numbers in [from, to] inclusive.
 *
 * They are all of one series, so that the sequencer can find them by counting. They may be spread over several ranges, with the numbers
 * of heartbeats between them. When the numbers wanted span more than one series, the caller asks again from the number after the last of
 * these. Two ranges of one series with a report missing between them, because the record of it was lost, are asked for separately too.
 *
 * @return Nothing when none of the numbers held a report.
 */
inline std::optional<ReportsToFetch> first_to_fetch(const std::vector<SeqNumRange>& ranges, int32_t from_seq_num, int32_t to_seq_num) {
    std::optional<ReportsToFetch> fetch;
    const SeqNumRange* previous = nullptr;
    for (const SeqNumRange& range : ranges) {
        if (range.to_seq_num < from_seq_num) {
            continue;
        }
        const int32_t first = std::max(range.from_seq_num, from_seq_num);
        const int32_t last = std::min(range.to_seq_num, to_seq_num);
        if (first > last) {
            break;
        }
        if (!fetch.has_value()) {
            fetch = ReportsToFetch{first, last, 0, 0, 0};
        } else {
            const int32_t reports_in_range = range.to_seq_num - range.from_seq_num + 1;
            if (range.series_start_seq_num != previous->series_start_seq_num || range.series_position - reports_in_range != previous->series_position) {
                break;
            }
        }
        fetch->to_seq_num = last;
        fetch->count += last - first + 1;
        fetch->skip = range.to_seq_num - last;
        fetch->last_wal_seq_no = range.last_wal_seq_no;
        previous = &range;
    }
    return fetch;
}

/**
 * @brief Drops what falls below the retention window, keeping at most `keep` numbers covered.
 *
 * What is dropped becomes uncovered, which is the same state as a number that never carried a
 * report: the venue gap-fills it. So retention degrades a resend's reach without ever making it
 * wrong, and there is no second mechanism to keep in step with this one.
 */
inline void trim(std::vector<SeqNumRange>& ranges, int32_t keep) {
    if (ranges.empty() || keep <= 0) {
        return;
    }
    const int32_t highest = ranges.back().to_seq_num;
    const int32_t floor_seq_num = highest - keep + 1;
    if (floor_seq_num <= ranges.front().from_seq_num) {
        return;
    }
    std::vector<SeqNumRange> kept = from_seq_num(ranges, floor_seq_num);
    ranges.swap(kept);
}

/**
 * @brief How many numbers a session remembers as having carried a report.
 *
 * Bounded so the record cannot grow for the life of a session -- the shape of BUG-0048, which
 * this must not repeat. The value is a constant rather than configuration until the WAL's own
 * retention is settled: the two have to agree, because provenance for numbers whose reports the
 * WAL no longer holds buys nothing, and a venue that believed it could serve a range it cannot
 * would gap-fill after promising otherwise. See docs/availability/resend_provenance.md.
 */
inline constexpr int32_t max_remembered = 100'000;

} // namespaces

} // namespaces

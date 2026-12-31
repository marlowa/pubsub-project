#pragma once

// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <cstddef>
#include <cstdint>
#include <optional>
#include <vector>

#include "HeldEngineReport.hpp"

namespace matching_engine {

/**
 * @brief The most recent reports the matching engine has numbered, kept so that they can be sent to a sequencer that did
 *        not receive them.
 *
 * Every report is put here when it is given its number, whether or not it can be sent at that moment. When the store is
 * full, the oldest reports are overwritten. Reports are found by their place: the first report ever put in has place 0, the
 * next place 1, and so on, so that a place goes on meaning the same report however many are overwritten.
 *
 * All the memory is allocated when this is made, and never grows. One thread, the engine's, calls every member function.
 */
class NumberedReports {
  public:
    /// Where a report stands in the engine's reports: the epoch it was numbered under, and its number under that epoch.
    struct Position {
        int32_t epoch{0};
        int64_t number{0};

        [[nodiscard]] bool is_after(const Position& other) const {
            return epoch > other.epoch || (epoch == other.epoch && number > other.number);
        }
    };

    /**
     * @param[in] most_reports How many reports are kept at most.
     * @param[in] most_bytes   How many bytes their encoded forms may take together.
     */
    NumberedReports(int64_t most_reports, int64_t most_bytes);

    /**
     * @brief Copies @p report into the store, overwriting the oldest reports if there is no room.
     * @param[in] report The report, numbered. Its position must be after that of every report already here.
     * @return Its place.
     */
    int64_t add(const HeldEngineReport& report);

    /// The place of the oldest report kept; end() when there is none.
    [[nodiscard]] int64_t begin() const {
        return begin_;
    }

    /// The place the next report will have.
    [[nodiscard]] int64_t end() const {
        return end_;
    }

    /// The report at @p place, which must be from begin() to just before end(). Its bytes are valid until the next add().
    [[nodiscard]] const HeldEngineReport& at(int64_t place) const {
        return reports_[index_of(place)];
    }

    /// The place of the first report kept whose position is after @p position; end() when there is none.
    [[nodiscard]] int64_t first_after(const Position& position) const;

    /// The position of the latest report that was overwritten; none when none has been since the store was last cleared.
    [[nodiscard]] const std::optional<Position>& last_overwritten() const {
        return last_overwritten_;
    }

    /// Forgets every report. Places go on counting.
    void clear();

  private:
    [[nodiscard]] size_t index_of(int64_t place) const {
        return static_cast<size_t>(place) % reports_.size();
    }
    [[nodiscard]] static Position position_of(const HeldEngineReport& report) {
        return Position{report.report_engine_epoch, report.report_number};
    }
    // Where @p report's bytes begin in bytes_.
    [[nodiscard]] size_t offset_of(const HeldEngineReport& report) const {
        return static_cast<size_t>(report.bytes - bytes_.data());
    }
    void overwrite_oldest();

    // The report at place p is at index p modulo the size.
    std::vector<HeldEngineReport> reports_;
    // The encoded reports, one after another. One that does not fit before the end is put at the beginning.
    std::vector<uint8_t> bytes_;
    size_t next_offset_{0};
    int64_t begin_{0};
    int64_t end_{0};
    std::optional<Position> last_overwritten_;
};

} // namespaces

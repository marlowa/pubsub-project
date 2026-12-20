#pragma once

// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <chrono>
#include <cstdint>

namespace matching_engine_publisher {

/**
 * @brief Says how many execution reports a replay at a rate may have written by a given time.
 *
 * A replay at a rate (`[recorder_backlog] replay_execution_reports_per_second`) writes the records of a trading day that has ended into
 * a new WAL, for the order activity recorder to read as it would on a trading day, so that the recorder can be measured at that rate
 * (docs/pubsub/oar_build_plan.md, step 14). The publisher writes, every millisecond, records until the number of execution reports
 * written reaches the number this class gives for the time since writing started. The other records of the day, which are not
 * execution reports, are written as they come between them, and are not counted.
 *
 * The number is worked out from the whole time since writing started, not added to at each turn, so that a turn that comes late
 * does not slow the rate: the next turn writes what the late one did not.
 *
 * This class only counts. The publisher reads and writes the records.
 */
class ReplayPace {
  public:
    /**
     * @param[in] execution_reports_per_second The rate. Must be more than 0.
     * @param[in] started When writing started.
     */
    ReplayPace(int64_t execution_reports_per_second, std::chrono::steady_clock::time_point started)
        : execution_reports_per_second_(execution_reports_per_second), started_(started) {}

    /**
     * @brief How many execution reports may have been written by @p now, rounded down: the rate times the time since writing started.
     *        None before writing started.
     */
    [[nodiscard]] int64_t allowed_by(std::chrono::steady_clock::time_point now) const {
        if (now <= started_) {
            return 0;
        }
        // Whole seconds and the nanoseconds left over are multiplied separately, so that a long replay at a high rate cannot
        // overflow, and nothing is lost to rounding.
        const int64_t elapsed_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(now - started_).count();
        constexpr int64_t nanoseconds_per_second = 1'000'000'000;
        return (elapsed_ns / nanoseconds_per_second) * execution_reports_per_second_ +
               (elapsed_ns % nanoseconds_per_second) * execution_reports_per_second_ / nanoseconds_per_second;
    }

    /// When writing started.
    [[nodiscard]] std::chrono::steady_clock::time_point started() const {
        return started_;
    }

  private:
    int64_t execution_reports_per_second_;
    std::chrono::steady_clock::time_point started_;
};

} // namespaces

#pragma once

// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <cstdint>

#include <chrono>
#include <string>
#include <vector>

#include <pubsub_itc_fw/HighResolutionClock.hpp>
#include <pubsub_itc_fw/SharedMemoryFailure.hpp>

namespace pubsub_itc_fw {

/** @ingroup messaging_subsystem */

/**
 * @brief Counts how often shared memory has failed between this program and one other, and says when to stop using it
 *        (docs/framework/shared_memory_between_programs.md, "Shared memory keeps failing between two programs").
 *
 * It is given up once there have been a set number of failures within a set time. It then stays given up, until the other
 * program has been started again. If this program is started again the count is gone with it.
 *
 * It outlives the connections it counts for. Each connection must be counted once at most, which its owner sees to.
 */
class SharedMemoryFailureCount {
  public:
    /**
     * @param[in] most Shared memory is given up at this many failures, at least 1.
     * @param[in] within The time they must fall within.
     */
    SharedMemoryFailureCount(int32_t most, std::chrono::nanoseconds within);

    /// Says which run of the other program is at the other end of a new connection. The count begins again if it is not the run
    /// the count is for.
    void other_program_is(int64_t run);

    /// Counts a failure of one connection, found at @p now.
    void count(SharedMemoryFailure failure, HighResolutionClock::time_point now);

    [[nodiscard]] bool given_up() const {
        return given_up_;
    }

    /// The failures counted, oldest first, in words for an operator. Once shared memory is given up they are the ones that decided it.
    [[nodiscard]] std::string description() const;

  private:
    struct Counted {
        SharedMemoryFailure failure;
        HighResolutionClock::time_point when;
    };

    int32_t most_;
    std::chrono::nanoseconds within_;
    int64_t other_run_{0};
    bool other_run_known_{false};
    bool given_up_{false};
    std::vector<Counted> counted_;
};

} // namespaces

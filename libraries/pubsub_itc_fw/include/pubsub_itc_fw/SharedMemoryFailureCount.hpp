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
 * @brief Counts how many times shared memory has failed between this program and one other, and decides when to stop using it.
 *
 * **What it is for.** When shared memory fails, the connection is closed and the two programs connect again with new memory. That is
 * enough if something went wrong once. But if the cause is still there, perhaps a fault in one of the programs or in the
 * machine, the new connection will fail too, and so will the one after it, and each time the two programs lose time in catching up. It is
 * then better to stop using shared memory between them and to use a socket, which is slower but works.
 *
 * **When shared memory is given up.** It is given up when there have been a certain number of failures within a certain time. Both are
 * given to the constructor. A failure longer ago than that time is forgotten. The kinds of failure that count are listed in
 * SharedMemoryFailure. They do not include a program being killed or started again, because those do not mean that
 * anything is wrong with the memory.
 *
 * **How long that lasts.** Once shared memory has been given up, it stays given up for as long as both programs keep running. If either is started
 * again, the fault may have gone with the old one, so the count begins again. If this program is started again, its count is lost, because it is
 * held only in this object. If the other program is started again, this program finds out from other_program_is(), which
 * SharedMemoryAgreement calls each time the two connect.
 *
 * **How it is used.** Keep one for each program that this one shares memory with, and keep it for as long as this program runs. It must not be destroyed
 * with the connection, or the failures of earlier connections would be forgotten. Call count() when a connection fails. Each
 * connection must be counted only once, even if both programs find something wrong with it. This class cannot tell one connection from
 * another, so the caller must make sure of that.
 *
 * SharedMemoryAgreement looks at given_up() when two programs connect. description() lists the failures, for the alarm that tells an
 * operator that shared memory is no longer being used.
 *
 * The reasons for these rules are in docs/framework/shared_memory_between_programs.md, under "Shared memory keeps failing between two
 * programs".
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

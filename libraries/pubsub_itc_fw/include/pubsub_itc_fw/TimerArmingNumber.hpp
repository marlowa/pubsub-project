#pragma once

// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <atomic>
#include <cstdint>

#include <pubsub_itc_fw/WrappedInteger.hpp>

namespace pubsub_itc_fw {

/** @ingroup threading_subsystem */

/**
 * @brief A tag struct for the TimerArmingNumber class.
 *
 * Serves only as the template parameter that makes TimerArmingNumber a type of its own.
 */
struct TimerArmingNumberTag {};

/**
 * @brief Says which arming of a timer a ring belongs to, so that a ring left over from an earlier arming is dropped.
 *
 * A timer keeps one TimerID all day, and is started and stopped many times. The id alone therefore cannot tell a ring
 * of the current start from a ring of an earlier one that was already in the owning thread's queue when the timer was
 * stopped or started again. Acting on such a ring would, for example, time out a member's logon that has just
 * succeeded.
 *
 * So the owning thread keeps, for each of its timers, a number that changes every time the timer is armed or disarmed:
 * every ApplicationThread::start_timer, and every ApplicationThread::stop_timer of a running timer, moves it on to
 * the next number. A start sends the new number to the reactor with the command, the reactor keeps it beside the
 * timer's descriptor, and puts it on every ring of that start. When the thread takes a ring from its queue, it
 * compares the ring's number with the timer's current one, and drops the ring if they differ
 * (docs/framework/timers_created_once.md, "A ring from an earlier start").
 *
 * A default-constructed TimerArmingNumber holds zero, which no timer is ever given: next_arming_number never returns
 * it, so a timer never yet started has a number no ring can carry.
 */
using TimerArmingNumber = WrappedInteger<TimerArmingNumberTag, uint32_t>;

/**
 * @brief The arming number of a ring of one timer that is waiting in its owning thread's queue, or zero when none is.
 *
 * Each timer has one, kept by the owning thread and written by two threads. The reactor writes the arming number of the
 * ring it puts in the queue, and sends nothing while the number already holds the current start's arming number, so at
 * most one ring of each start waits. The owning thread puts zero back when it takes that ring, by a compare-and-swap that
 * expects the ring's own arming number, before it runs the handler (docs/framework/one_timer_ring_waiting.md).
 */
using WaitingRingArmingNumber = std::atomic<uint32_t>;

/**
 * @brief The number a timer moves on to when it is next armed or disarmed.
 * @param[in] current The timer's number now.
 * @return The number after @p current, which is never zero: after the largest number comes one.
 */
[[nodiscard]] inline TimerArmingNumber next_arming_number(TimerArmingNumber current) {
    const uint32_t next = current.get_value() + 1U;
    return TimerArmingNumber(next == 0U ? 1U : next);
}

} // namespaces

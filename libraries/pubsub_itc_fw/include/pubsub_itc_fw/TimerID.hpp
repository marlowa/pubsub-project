#pragma once

// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <limits>

#include <pubsub_itc_fw/WrappedInteger.hpp>

namespace pubsub_itc_fw {

/** @ingroup threading_subsystem */

/**
 * @brief A tag struct for the TimerID class.
 *
 * This struct serves as a unique tag to make the TimerID distinct from
 * any other ID class. It has no members and serves no purpose other than
 * as a template parameter for the generic `WrappedInteger` class.
 */
struct TimerIDTag {};

/**
 * @brief A strongly typed ID for a timer.
 *
 * This class is an alias of the generic `WrappedInteger` template, instantiated with
 * the `TimerIDTag`. This ensures that a `TimerID` is a distinct type from
 * other IDs in the framework.
 */
using TimerID = WrappedInteger<TimerIDTag, int>;

/**
 * @brief How many timer numbers each thread has to give out.
 *
 * A thread numbers the timers it creates itself, from a block of numbers that belongs to it alone, so that giving out a
 * number needs no lock and asks no other thread. Thread t's block runs from t * timers_in_a_block up to
 * t * timers_in_a_block + timers_in_a_block - 1. The first number of each block is not used, so that zero, which is
 * thread 0's first number, stays the number of no timer: a default-constructed TimerID, which is_valid() reports as
 * invalid. A thread may therefore create at most timers_in_a_block - 1 timers.
 *
 * Thread 0 is the reactor's own, and its block holds the reactor's housekeeping timer.
 */
constexpr int timers_in_a_block = 65'536;

/// The highest thread id whose block of timer numbers fits in a TimerID.
constexpr int highest_thread_id_with_timers = (std::numeric_limits<int>::max() - (timers_in_a_block - 1)) / timers_in_a_block;

} // namespaces

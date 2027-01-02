#pragma once

// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <cstdint>

namespace pubsub_itc_fw {

/**
 * @brief The ways in which shared memory between two programs can fail that are counted by SharedMemoryFailureCount.
 *
 * Each of these means that something is wrong with the memory, or with a program that uses it. Things that happen in ordinary use, such as
 * a program being stopped or a ring buffer being full, are not failures of the memory and are not listed here.
 */
enum class SharedMemoryFailure : uint8_t {
    /// The check value of a message did not go with what was in it.
    WrongCheckValue,
    /// A position, a mark or a length could not be right.
    ImpossibleValue,
    /// Slots were reserved for a message, and it was not complete within the time limit.
    MessageNotCompleted,
    /// The other program said on the socket that it had found a failure.
    FoundByTheOther
};

} // namespaces

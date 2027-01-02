#pragma once

// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <cstdint>

namespace pubsub_itc_fw {

/// What went wrong with shared memory between two programs, of the kinds that are counted before it is given up
/// (docs/framework/shared_memory_between_programs.md, "Shared memory keeps failing between two programs").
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

#pragma once

// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <cstdint>

#include <atomic>

namespace pubsub_itc_fw {

/** @ingroup messaging_subsystem */

/// The part of a ring buffer in shared memory that the receiving program writes, and the sending program only reads.
struct SharedRingBufferReaderPart {
    /// Up to which position messages have been read. The slots before it are free.
    alignas(64) std::atomic<int64_t> read_position{0};

    /// Whether the reader is about to sleep, or sleeping, until there is a message.
    /// Zero means no and any other value yes. It is a number and not a bool because the other program could put any byte
    /// here, and what a bool that is neither true nor false does is undefined.
    alignas(64) std::atomic<uint64_t> reader_sleeps{0};
};

} // namespaces

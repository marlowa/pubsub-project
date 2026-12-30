#pragma once

// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <cstdint>

namespace pubsub_itc_fw {

/**
 * @brief The moments in sending and receiving through a ring buffer in shared memory at which a test may act, to hold a
 *        thread up there or to damage the memory. Each names what has just been done.
 */
enum class SharedRingBufferStep : int8_t {
    /// Before every single use of the shared memory. The others say what has just been done.
    AboutToUseSharedMemory,
    WriterFoundRoom,
    WriterReservedSlots,
    WriterPublishedPosition,
    WriterCopiedMessage,
    WriterWroteHeader,
    WriterSetMark,
    ReaderFoundMark,
    ReaderReadHeader,
    ReaderCopiedMessage,
    ReaderFreedSlots,
    SleeperSetFlag
};

/// Does nothing at every step, and so costs nothing. What the venue uses.
struct NoSharedRingBufferObserver {
    void operator()(SharedRingBufferStep) const {}

    /// Called with each value read from the shared memory.
    void loaded(uint64_t) const {}
};

} // namespaces

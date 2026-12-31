#pragma once

// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <cstdint>

namespace pubsub_itc_fw {

/// What became of a message given to SharedRingBufferWriter::send.
enum class SharedRingBufferSendOutcome : int8_t {
    Sent,
    /// There are not enough free slots. Nothing was written.
    Full,
    /// The position up to which the reader says it has read is impossible, so the memory is damaged and the connection must be closed.
    ReaderPositionDamaged
};

/// What SharedRingBufferReader::take found.
enum class SharedRingBufferTakeOutcome : int8_t {
    Message,
    /// The next message is not complete, or there is none.
    Nothing,
    /// The memory is damaged, and the connection must be closed. SharedRingBufferReader::damage says what was found.
    Damaged
};

/// What was wrong with the memory.
enum class SharedRingBufferDamage : int8_t {
    None,
    /// The mark is for a later message than the next one, which has therefore been overwritten.
    LaterMark,
    ImpossibleLength,
    /// The header's check value does not come from the message's position, length and content.
    WrongCheckValue,
    /// The slots were reserved again while the message was being copied out, so the copy may be of two messages.
    ReservedAgainWhileCopying,
    /// The position the reader published is no longer the one it wrote, so a writer may be waiting for room that there is.
    PublishedReadPositionChanged
};

} // namespaces

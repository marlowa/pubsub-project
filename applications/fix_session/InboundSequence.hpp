#pragma once

// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <cstdint>

#include "FixMessage.hpp"

namespace fix_session {

/**
 * @brief Where an inbound message sits relative to the sequence number expected next from the far side of a session.
 *
 * The FIX session layer's whole answer to "may this message be processed". See docs/fix/inbound_sequence_checking.md.
 */
enum class InboundSequence : uint8_t {
    InSequence, ///< the number expected: process it, and the number expected advances
    Duplicate,  ///< below expected but marked PossDupFlag: already processed, discard
    Gap,        ///< above expected: messages are missing, ask for them and process nothing
    TooLow,     ///< below expected and not marked: the far side has gone backwards
    Unnumbered, ///< no readable MsgSeqNum: nothing to place it by
};

/**
 * @brief Reads a message's MsgSeqNum (34).
 *
 * @param[in] message The message.
 * @return The number, or 0 when the message carries none that can be read as a positive number.
 */
[[nodiscard]] int inbound_seq_num_of(const ParsedFixMessage& message);

/**
 * @brief Reads a SequenceReset's NewSeqNo (36).
 *
 * @param[in] message The SequenceReset.
 * @return The number, or 0 when the message carries none that can be read as a positive number.
 */
[[nodiscard]] int new_seq_no_of(const ParsedFixMessage& message);

/**
 * @brief Whether a SequenceReset is a gap fill (GapFillFlag (123) = Y).
 *
 * A gap fill is numbered and checked like any other message. A reset that is not a gap fill has its own number ignored.
 *
 * @param[in] message The SequenceReset.
 * @return True if the message says it is a gap fill.
 */
[[nodiscard]] bool is_gap_fill(const ParsedFixMessage& message);

/**
 * @brief Places an inbound message against the sequence number expected next.
 *
 * It has no side effects, so that different paths through a session can ask the same question and then act on the
 * answer differently. A number above the one expected means the far side skipped numbers, not that messages are still
 * on their way: one TCP connection delivers in order. A number below it is a message already processed when it is
 * marked PossDupFlag (43) = Y, and otherwise means the far side has gone backwards, which FIXT.1.1 treats as a serious
 * error.
 *
 * @param[in] expected_inbound_seq_num The sequence number expected next from the far side.
 * @param[in] message                  The message received.
 * @return Where the message sits.
 */
[[nodiscard]] InboundSequence classify_inbound_sequence(int expected_inbound_seq_num, const ParsedFixMessage& message);

} // namespaces

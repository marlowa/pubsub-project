#pragma once

// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <cstdint>

namespace fix_session {

/**
 * @brief What a resend that has just ended did, for the program to log and report.
 */
struct ResendSummary {
    int64_t messages_sent_again{0}; ///< How many messages the program placed on the numbers of the range.
    int32_t gap_filled_from{0};     ///< The first number of the gap fill that closed the range, or 0 if none was needed.
    int32_t gap_filled_to{0};       ///< The NewSeqNo of that gap fill: the number the far side expects next. 0 if none.
};

} // namespaces

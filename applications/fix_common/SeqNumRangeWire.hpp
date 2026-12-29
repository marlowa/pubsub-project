#pragma once

// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <venue_messages.hpp>

#include "SeqNumRanges.hpp"

namespace fix_common::session_wire {

/// A range as the gateway and the sequencer send it to each other.
inline pubsub_itc_fw_app::SeqNumRange to_wire(const SeqNumRange& range) {
    return {range.from_seq_num, range.to_seq_num, range.series_start_seq_num, range.series_position, range.last_wal_seq_no};
}

/// A range received, as the functions of seq_num_ranges work on it.
inline SeqNumRange from_wire(const pubsub_itc_fw_app::SeqNumRangeView& range) {
    return {range.from_seq_num, range.to_seq_num, range.series_start_seq_num, range.series_position, range.last_wal_seq_no};
}

} // namespaces

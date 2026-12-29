#pragma once

// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <vector>

#include <pubsub_itc_fw/BumpAllocator.hpp>
#include <pubsub_itc_fw/WalEntryContents.hpp>

#include <fix_orders.hpp>
#include <venue_messages.hpp>

namespace sequencer {

/// A report in the WAL: the record that holds it, and the encoded report.
struct ReportInWal {
    int64_t report_seq_no{0};
    std::vector<uint8_t> payload;
};

/**
 * @brief The first report answering the command in record @p command_seq_no, reading forward from where @p cursor stands.
 *
 * Never asks for a record after @p read_through. That matters when it is the last record written, because the cursor would
 * then check the rest of the segment for zeros, which takes milliseconds.
 *
 * @tparam Cursor Reads the WAL as pubsub_itc_fw::WalCursor does.
 * @param[in] cursor Open at or before the command's record.
 * @param[in] command_seq_no The command's record.
 * @param[in] read_through The last record to read.
 * @return The report, or nothing if none of those records answers the command.
 */
template <typename Cursor> [[nodiscard]] std::optional<ReportInWal> find_report_answering(Cursor& cursor, int64_t command_seq_no, int64_t read_through) {
    int64_t record_id = 0;
    const uint8_t* payload = nullptr;
    size_t size = 0;
    // An arena of its own: the command being answered was decoded into the thread's decode arena, and its fields may
    // point into it. Each record's decoding starts it again from the beginning.
    std::array<uint8_t, 64 * 1024> record_arena_buffer{};
    while (record_id < read_through && cursor.read_next(record_id, payload, size)) {
        if (record_id > read_through) {
            return std::nullopt;
        }
        if (record_id <= command_seq_no) {
            continue;
        }
        const std::optional<pubsub_itc_fw::WalEntryContents> contents = pubsub_itc_fw::read_wal_entry_contents(payload, size);
        if (!contents.has_value() || contents->size == 0) {
            continue;
        }
        pubsub_itc_fw::BumpAllocator arena(record_arena_buffer.data(), record_arena_buffer.size());
        size_t consumed = 0;
        size_t needed = 0;
        pubsub_itc_fw_app::WalRecordView stored{};
        if (!pubsub_itc_fw_app::decode(stored, contents->bytes, contents->size, consumed, arena, needed)) {
            continue;
        }
        if (stored.pdu_id == static_cast<int16_t>(pubsub_itc_fw_app::ExecutionReport::message_pdu_id) && stored.has_answers_seq_no &&
            stored.answers_seq_no == command_seq_no) {
            return ReportInWal{record_id, std::vector<uint8_t>(stored.payload.data, stored.payload.data + stored.payload.size)};
        }
    }
    return std::nullopt;
}

} // namespaces

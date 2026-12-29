// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <cstddef>
#include <cstdint>
#include <optional>
#include <utility>
#include <vector>

#include <gtest/gtest.h>

#include "ReportAnsweringCommand.hpp"

#include <fix_orders.hpp>
#include <pubsub_itc_fw/WalEntryContents.hpp>
#include <venue_messages.hpp>

namespace {

using sequencer::find_report_answering;
using sequencer::ReportInWal;

// Stands in for pubsub_itc_fw::WalCursor over records numbered from first, and counts how often it is asked for one.
class CountingCursor {
  public:
    CountingCursor(int64_t first, std::vector<std::vector<uint8_t>> entries) : next_(first), first_(first), entries_(std::move(entries)) {}

    bool read_next(int64_t& record_id, const uint8_t*& payload, size_t& size) {
        ++reads_;
        const auto index = static_cast<size_t>(next_ - first_);
        if (index >= entries_.size()) {
            return false;
        }
        record_id = next_++;
        payload = entries_[index].data();
        size = entries_[index].size();
        return true;
    }

    [[nodiscard]] int reads() const {
        return reads_;
    }

  private:
    int64_t next_;
    int64_t first_;
    std::vector<std::vector<uint8_t>> entries_;
    int reads_{0};
};

// An entry of the WAL holding an execution report that answers the command in record answers, as the sequencer writes one.
std::vector<uint8_t> report_entry(int64_t answers) {
    const std::vector<uint8_t> report{1, 2, 3};
    pubsub_itc_fw_app::WalRecord record{};
    record.pdu_id = static_cast<int16_t>(pubsub_itc_fw_app::ExecutionReport::message_pdu_id);
    record.payload = pubsub_itc_fw_app::BytesView{report.data(), report.size()};
    record.has_answers_seq_no = true;
    record.answers_seq_no = answers;
    size_t bytes_written = 0;
    size_t bytes_needed = 0;
    static_cast<void>(pubsub_itc_fw_app::encode(record, nullptr, 0, bytes_written, bytes_needed));
    std::vector<uint8_t> entry(pubsub_itc_fw::wal_entry_header_size + bytes_needed);
    pubsub_itc_fw::write_wal_entry_header(entry.data(), 1, 1, pubsub_itc_fw_app::WalRecord::message_pdu_id);
    EXPECT_TRUE(pubsub_itc_fw_app::encode(record, entry.data() + pubsub_itc_fw::wal_entry_header_size, bytes_needed, bytes_written, bytes_needed));
    return entry;
}

} // namespaces

TEST(ReportAnsweringCommandTest, FindsTheFirstReportAnsweringTheCommand) {
    CountingCursor cursor(10, {report_entry(3), report_entry(4), report_entry(10), report_entry(10)});
    const std::optional<ReportInWal> found = find_report_answering(cursor, 10, 13);
    if (!found.has_value()) {
        FAIL() << "no report was found";
    }
    EXPECT_EQ(found->report_seq_no, 12);
    EXPECT_EQ(found->payload, (std::vector<uint8_t>{1, 2, 3}));
}

// Asked for a record after the last one written, the real cursor checks the rest of the segment, which takes milliseconds.
TEST(ReportAnsweringCommandTest, NeverAsksForARecordAfterTheLastItMayRead) {
    CountingCursor cursor(10, {report_entry(3), report_entry(4), report_entry(5)});
    EXPECT_FALSE(find_report_answering(cursor, 10, 12).has_value());
    EXPECT_EQ(cursor.reads(), 3);
}

TEST(ReportAnsweringCommandTest, AReportAfterTheLastRecordItMayReadIsNotFound) {
    CountingCursor cursor(10, {report_entry(3), report_entry(4), report_entry(10)});
    EXPECT_FALSE(find_report_answering(cursor, 10, 11).has_value());
}

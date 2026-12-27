#pragma once

// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

#include <gtest/gtest.h>

#include <pubsub_itc_fw/WalEntryContents.hpp>

#include <fix_orders.hpp>
#include <leader_follower.hpp>

namespace order_activity_recorder {

/// The records of a trading day, as the matching engine publisher's WAL holds them, for tests of the recorder.
class DayOfRecords {
  public:
    static constexpr int32_t trading_day = 20'261'215;

    /// What the record with this number is. The first is the start of the day. Of every ten after it, one is an order, which is not in
    /// the topic, two are rejections, for which there is no event, two are cancellations, and five are new orders.
    enum class RecordKind : uint8_t { StartOfDay, NewOrder, Rejection, Cancellation, Acceptance };

    static RecordKind kind_of(int64_t seq_no) {
        if (seq_no == 1) {
            return RecordKind::StartOfDay;
        }
        switch (static_cast<int>(seq_no % 10)) {
            case 3:
                return RecordKind::NewOrder;
            case 4:
            case 0:
                return RecordKind::Rejection;
            case 5:
            case 8:
                return RecordKind::Cancellation;
            default:
                return RecordKind::Acceptance;
        }
    }

    /// Whether the recorder should publish an event for the record.
    static bool has_event(int64_t seq_no) {
        return kind_of(seq_no) == RecordKind::Cancellation || kind_of(seq_no) == RecordKind::Acceptance;
    }

    /// The record as an entry in the WAL.
    static std::vector<uint8_t> entry_for(int64_t seq_no) {
        switch (kind_of(seq_no)) {
            case RecordKind::StartOfDay: {
                pubsub_itc_fw_app::TechnicalEvent event{};
                event.phase = pubsub_itc_fw_app::TradingPhase::StartOfDay;
                event.trading_day = trading_day;
                event.reason = pubsub_itc_fw_app::TechnicalEventReason::Scheduled;
                return wal_entry(seq_no, pubsub_itc_fw_app::TechnicalEvent::message_pdu_id, encoded(event), "");
            }
            case RecordKind::NewOrder:
                return wal_entry(seq_no, pubsub_itc_fw_app::NewOrderSingle::message_pdu_id, {1, 2, 3}, "MEMBER1");
            case RecordKind::Rejection:
                return wal_entry(seq_no, pubsub_itc_fw_app::ExecutionReport::message_pdu_id, execution_report(seq_no, pubsub_itc_fw_app::ExecType::Rejected),
                                 "MEMBER1");
            case RecordKind::Cancellation:
                return wal_entry(seq_no, pubsub_itc_fw_app::ExecutionReport::message_pdu_id, execution_report(seq_no, pubsub_itc_fw_app::ExecType::Canceled),
                                 "MEMBER2");
            case RecordKind::Acceptance:
                break;
        }
        return wal_entry(seq_no, pubsub_itc_fw_app::ExecutionReport::message_pdu_id, execution_report(seq_no, pubsub_itc_fw_app::ExecType::New), "MEMBER1");
    }

    /// Whether the record is an execution report: every record but the start of the day and the members' orders.
    static bool is_execution_report(int64_t seq_no) {
        return kind_of(seq_no) != RecordKind::StartOfDay && kind_of(seq_no) != RecordKind::NewOrder;
    }

    /// The latest execution report among the records 1 to @p last, as the end-of-day begin names it; 0 if there is none.
    static int64_t last_execution_report_up_to(int64_t last) {
        for (int64_t seq_no = last; seq_no > 0; --seq_no) {
            if (is_execution_report(seq_no)) {
                return seq_no;
            }
        }
        return 0;
    }

    /// The technical event entering @p phase, as an entry in the WAL. @p last_report is what the end-of-day begin names.
    static std::vector<uint8_t> phase_entry(int64_t seq_no, pubsub_itc_fw_app::TradingPhase phase, int64_t last_report) {
        pubsub_itc_fw_app::TechnicalEvent event{};
        event.phase = phase;
        event.trading_day = trading_day;
        event.reason = pubsub_itc_fw_app::TechnicalEventReason::Scheduled;
        event.last_execution_report_seq_no = phase == pubsub_itc_fw_app::TradingPhase::EndOfDayBegin ? last_report : 0;
        return wal_entry(seq_no, pubsub_itc_fw_app::TechnicalEvent::message_pdu_id, encoded(event), "");
    }

    /// An entry that says it is an execution report but does not decode as one.
    static std::vector<uint8_t> unreadable_entry(int64_t seq_no) {
        return wal_entry(seq_no, pubsub_itc_fw_app::ExecutionReport::message_pdu_id, {1, 2, 3}, "MEMBER1");
    }

  private:
    // One message in the sequencer's envelope, as the matching engine publisher's WAL holds it.
    static std::vector<uint8_t> wal_entry(int64_t seq_no, int16_t pdu_id, const std::vector<uint8_t>& payload, const std::string& comp_id) {
        pubsub_itc_fw_app::WalRecord envelope{};
        envelope.seq_no = seq_no;
        envelope.pdu_id = pdu_id;
        envelope.payload = pubsub_itc_fw_app::BytesView{payload.data(), payload.size()};
        envelope.has_sender_comp_id = !comp_id.empty();
        envelope.sender_comp_id = comp_id;
        std::vector<uint8_t> entry(pubsub_itc_fw::wal_entry_header_size + pubsub_itc_fw_app::encoded_size(envelope));
        pubsub_itc_fw::write_wal_entry_header(entry.data(), 1'797'235'200'000'000'000 + seq_no, 0, pdu_id);
        size_t written = 0;
        size_t needed = 0;
        EXPECT_TRUE(pubsub_itc_fw_app::encode(envelope, entry.data() + pubsub_itc_fw::wal_entry_header_size,
                                              entry.size() - pubsub_itc_fw::wal_entry_header_size, written, needed));
        return entry;
    }

    template <typename Message> static std::vector<uint8_t> encoded(const Message& message) {
        std::vector<uint8_t> bytes(pubsub_itc_fw_app::encoded_size(message));
        size_t written = 0;
        size_t needed = 0;
        EXPECT_TRUE(pubsub_itc_fw_app::encode(message, bytes.data(), bytes.size(), written, needed));
        return bytes;
    }

    static std::vector<uint8_t> execution_report(int64_t seq_no, pubsub_itc_fw_app::ExecType exec_type) {
        const std::string order_id = "ORD-" + std::to_string(seq_no);
        const std::string exec_id = "EXEC-" + std::to_string(seq_no);
        pubsub_itc_fw_app::ExecutionReport report{};
        report.order_id = order_id;
        report.exec_id = exec_id;
        report.exec_type = exec_type;
        report.symbol = seq_no % 2 == 0 ? "VOD" : "BARC";
        report.side = pubsub_itc_fw_app::Side::Buy;
        report.leaves_qty = "100";
        report.cum_qty = "0";
        report.avg_px = "0";
        report.transact_time = 1'797'235'200'000'000'000 + seq_no;
        return encoded(report);
    }
};

} // namespaces

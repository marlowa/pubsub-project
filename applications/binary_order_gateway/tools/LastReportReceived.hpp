#pragma once

// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>
#include <system_error>
#include <vector>

#include <fmt/format.h> // IWYU pragma: keep

#include <pubsub_itc_fw/BumpAllocator.hpp>

#include <binary_session.hpp>
#include <fix_orders.hpp>

namespace binary_order_gateway {

/**
 * @brief What a member of the binary gateway keeps so that no report is lost to it: the last report it has received, and on
 *        which trading day.
 *
 * Every report from the venue carries its sequence number in the PDU header. The member keeps the highest, and gives it in
 * its next Logon, and the venue sends it every report after that one. A message the gateway makes itself carries zero, and
 * changes nothing here. The trading day comes from the TradingSessionStatus the gateway sends at each logon. Sequence
 * numbers start again each trading day, so the number kept is dropped when the day changes.
 *
 * The two are kept in a small file, one for each comp id, so that the next run of a client carries on where the last one
 * stopped. Without a directory to keep it in, nothing is read or written, and the client is sent every report of the day
 * each time it logs on.
 */
class LastReportReceived {
  public:
    /// Reads what an earlier run kept for @p comp_id in @p directory, if anything. An empty directory means keep no file.
    LastReportReceived(const std::string& directory, const std::string& comp_id) {
        if (directory.empty()) {
            return;
        }
        path_ = directory + "/" + comp_id + ".last_report";
        std::ifstream file(path_);
        int32_t trading_day = 0;
        int64_t sequence_number = 0;
        if (file >> trading_day >> sequence_number) {
            trading_day_ = trading_day;
            sequence_number_ = sequence_number;
        }
    }

    /// Puts what has been kept into @p logon.
    void put_in(pubsub_itc_fw_app::Logon& logon) const {
        logon.last_report_received = sequence_number_;
        logon.last_report_trading_day = trading_day_;
    }

    /// Notes a message from the gateway: its PDU id, the sequence number in its header, and its payload.
    void note(int16_t pdu_id, int64_t sequence_number, const std::vector<uint8_t>& payload) {
        if (pdu_id == pubsub_itc_fw_app::ExecutionReport::message_pdu_id || pdu_id == pubsub_itc_fw_app::OrderCancelReject::message_pdu_id) {
            sequence_number_ = std::max(sequence_number_, sequence_number);
            return;
        }
        if (pdu_id != pubsub_itc_fw_app::TradingSessionStatus::message_pdu_id) {
            return;
        }
        std::vector<uint8_t> arena_buffer(arena_size);
        pubsub_itc_fw::BumpAllocator arena(arena_buffer.data(), arena_buffer.size());
        size_t bytes_consumed = 0;
        size_t arena_bytes_needed = 0;
        pubsub_itc_fw_app::TradingSessionStatusView status{};
        if (pubsub_itc_fw_app::decode(status, payload.data(), payload.size(), bytes_consumed, arena, arena_bytes_needed) &&
            status.trading_day != trading_day_) {
            trading_day_ = status.trading_day;
            sequence_number_ = 0;
        }
    }

    /// Writes the file for the next run. Says so on standard output, and returns false, if it cannot.
    [[nodiscard]] bool save() const {
        if (path_.empty()) {
            return true;
        }
        std::error_code error;
        std::filesystem::create_directories(std::filesystem::path(path_).parent_path(), error);
        // Written beside the real file and renamed over it, so that a reader never sees part of one.
        const std::string temporary_path = path_ + ".new";
        std::ofstream file(temporary_path, std::ios::trunc);
        file << trading_day_ << " " << sequence_number_ << "\n";
        file.close();
        if (!file || std::rename(temporary_path.c_str(), path_.c_str()) != 0) {
            fmt::print("could not write {}\n", path_);
            return false;
        }
        return true;
    }

  private:
    static constexpr size_t arena_size = 4096;

    std::string path_;
    int32_t trading_day_{0};
    int64_t sequence_number_{0};
};

} // namespaces

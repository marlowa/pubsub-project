#pragma once

// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <cstdint>

namespace binary_order_gateway {

/**
 * @brief The WAL sequence number a member's reports are to be sent after, from what the member's Logon says.
 *
 * Every trading day starts with a new WAL, whose sequence numbers start again. A number the member received on another day
 * therefore says nothing about this day's reports, and is taken as zero, which means every report since the start of the day.
 *
 * @param[in] last_report_received The highest sequence number of any report the member has received, or zero.
 * @param[in] received_on The trading day, as YYYYMMDD, on which it received that report, or zero.
 * @param[in] trading_day The trading day this gateway was started for, as YYYYMMDD.
 */
[[nodiscard]] inline int64_t report_to_carry_on_after(int64_t last_report_received, int32_t received_on, int32_t trading_day) {
    if (received_on != trading_day || last_report_received < 0) {
        return 0;
    }
    return last_report_received;
}

} // namespaces

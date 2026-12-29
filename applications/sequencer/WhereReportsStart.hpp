#pragma once

// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <cstdint>

namespace sequencer {

/**
 * @brief Where in the WAL to start sending a binary member its reports.
 */
struct WhereReportsStart {
    int64_t after{0};            ///< The reports sent are those after this sequence number.
    bool possible_repeat{false}; ///< Whether each is marked as one the member may already have.
};

/**
 * @brief Decides where a binary member's reports start, from the last report its gateway says it has had.
 *
 * The venue cannot have sent the member a report the WAL does not hold, so a number above the WAL's last record is a mistake.
 * Starting after it would leave out reports the member may never have had. So every report for the member's session since
 * the start of the day is sent instead, marked as a possible repeat: a member can recognise a report it already has, but
 * cannot ask for one it does not know is missing.
 *
 * @param[in] last_report_had The sequence number the gateway gives, which at a logon is the member's own.
 * @param[in] last_in_the_wal The sequence number of the WAL's last record.
 */
[[nodiscard]] inline WhereReportsStart where_reports_start(int64_t last_report_had, int64_t last_in_the_wal) {
    if (last_report_had > last_in_the_wal) {
        return WhereReportsStart{0, true};
    }
    return WhereReportsStart{last_report_had, false};
}

} // namespaces

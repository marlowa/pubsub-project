#pragma once

// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <cstddef>
#include <cstdint> // IWYU pragma: keep

#include "SessionIdentity.hpp"

namespace matching_engine {

/**
 * @brief A report from the matching engine as it is kept: by EngineReportSending until the engine knows whether it serves,
 *        and by NumberedReports once it is numbered, so that it can be sent to a sequencer that did not receive it.
 *        The reports an engine kept while it followed the WAL are handed to EngineReportSending in this form when it
 *        takes the lead.
 *
 * The encoded bytes are held rather than the ExecutionReport, whose string fields point into the decode arena and do
 * not outlive the record that produced them.
 */
struct HeldEngineReport {
    /// The encoded ExecutionReport: in a store, its bytes in the store's block, which never moves; given
    /// to EngineReportSending::hold, bytes the caller keeps valid until the call returns, which the store copies.
    const uint8_t* bytes{nullptr};
    size_t size{0};
    /// The number of the command the report answers, sent in the transport header, as a live report's is; 0 for a report
    /// that answers no member's command.
    int64_t seq_no{0};
    /// The number of the command being applied when the report was produced, sent on the envelope.
    int64_t produced_by_seq_no{0};
    /// The member's session the report is for.
    fix_common::SessionIdentity session;
    /// Whether the report is marked as a possible repeat.
    bool poss_resend{false};
    /// The report's number in the engine's reports, and the epoch it was numbered under; 0 until it is numbered. It keeps
    /// that number, so that both sequencers see the same number for it, however often it is sent.
    int32_t report_engine_epoch{0};
    int64_t report_number{0};
};

} // namespaces

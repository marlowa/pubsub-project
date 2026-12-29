#pragma once

// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <algorithm>
#include <cstdint>

#include "SeqNumRanges.hpp"

namespace fix_common {

/**
 * @brief Decides whether each execution report a gateway sends a member is, in the sequencer's WAL, the member's next report after the
 *        one sent before it.
 *
 * A resend finds the reports to send again by counting the member's reports back through the WAL. That is only right while
 * the member was sent every one of its reports in that part of the WAL, once each and in order. The gateway cannot see the WAL, so it
 * starts a new series whenever something has happened after which that may not be so:
 *
 * - the report came from another sequencer connection, or another sequencer has led since. A leader that dies can leave reports in the
 *   WAL that it never forwarded, and the new leader writes those to the WAL a second time;
 * - the report before it could not be sent to the member, so the WAL holds one that has no number (broken());
 * - the report is not newer in the WAL than every report sent before it, or the one before it was not.
 *
 * Starting a series that was not needed does no harm: a resend that spans two series asks the sequencer twice.
 */
class ReportSeries {
  public:
    /// The report in WAL record @p wal_seq_no, which came on @p connection while the sequencer of @p leader_epoch led, is about to be
    /// sent to the member.
    [[nodiscard]] SeriesStep next(int connection, int32_t leader_epoch, int64_t wal_seq_no) {
        const bool continues = unbroken_ && connection == connection_ && leader_epoch == leader_epoch_ && previous_wal_seq_no_ == highest_wal_seq_no_ &&
                               wal_seq_no > highest_wal_seq_no_;
        unbroken_ = true;
        connection_ = connection;
        leader_epoch_ = leader_epoch;
        previous_wal_seq_no_ = wal_seq_no;
        highest_wal_seq_no_ = std::max(highest_wal_seq_no_, wal_seq_no);
        return continues ? SeriesStep::Continues : SeriesStep::Starts;
    }

    /// A report for the member was not sent to it, and will not be. The next one sent starts a new series.
    void broken() {
        unbroken_ = false;
    }

  private:
    bool unbroken_{false};
    int connection_{0};
    int32_t leader_epoch_{0};
    int64_t previous_wal_seq_no_{0};
    int64_t highest_wal_seq_no_{0};
};

} // namespaces

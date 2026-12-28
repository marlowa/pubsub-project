// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include "KeptReports.hpp"
#include "EngineReportPosition.hpp"

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <optional>

#include <pubsub_itc_fw/FwLogLevel.hpp>
#include <pubsub_itc_fw/LoggingMacros.hpp>
#include <pubsub_itc_fw/QuillLogger.hpp>

namespace sequencer {

KeptReports::KeptReports(Clock::duration lease_period, Clock::duration drift_allowance, KeptReportsLinksInterface& links, pubsub_itc_fw::QuillLogger& logger)
    : lease_period_(lease_period), drift_allowance_(drift_allowance), links_(links), logger_(logger) {}

KeptReports::Clock::time_point KeptReports::needed_from() const {
    // Before this instance has granted any request, no leader has been seen forwarding anything, so every kept report may
    // be needed.
    if (last_granted_to_leader_ == Clock::time_point{}) {
        return Clock::time_point::min();
    }
    return last_granted_to_leader_ - lease_period_ - drift_allowance_;
}

void KeptReports::keep(int64_t execution_report_seq_no, const uint8_t* bytes, size_t size, const std::optional<EngineReportPosition>& position,
                       Clock::time_point now) {
    const Clock::time_point from = needed_from();
    store_.discard_without_position_received_before(from);
    // The timer discards the reports the leader forwarded once a second, and during a flood more than the store holds can
    // arrive in that time. Discarding them now, before any copy is overwritten, means a copy is overwritten, and counted as
    // lost, only when the leader's records do not yet say it was forwarded.
    if (!store_.has_room_for(size)) {
        discard_those_the_leader_forwarded();
    }
    store_.keep(execution_report_seq_no, bytes, size, now, from, position);
    const auto lost_now = store_.lost();
    if (lost_now == lost_reported_) {
        return;
    }
    if (!losing_) {
        losing_ = true;
        lost_before_this_run_ = lost_reported_;
        PUBSUB_LOG_STR(logger_, pubsub_itc_fw::FwLogLevel::Warning,
                       "KeptReports: the store of reports kept in case this instance takes the lead is full, and reports still needed are being "
                       "overwritten. If this instance takes the lead now, those reports reach their members only if the leader forwarded them before "
                       "it stopped. How many is said once a second passes with none overwritten");
    }
    lost_reported_ = lost_now;
    links_.kept_reports_lost(lost_now);
}

void KeptReports::leader_record_written(int64_t written_ns, const std::optional<EngineReportPosition>& through) {
    latest_record_written_ns_ = std::max(latest_record_written_ns_, written_ns);
    if (!through.has_value()) {
        return;
    }
    const auto sample = [this](size_t before_the_newest) -> ForwardedSample& {
        return samples_[(samples_head_ + samples_count_ - 1 - before_the_newest) % forwarded_sample_capacity];
    };
    // Only a change is worth keeping: the samples say when the leader's position moved.
    if (samples_count_ > 0 && !through->is_after(sample(0).through)) {
        return;
    }
    // The newest sample gives way to this one while both come within sample_spacing of the one before them. The newest is
    // therefore always what the leader last said, which matters when its next record comes much later. A record that seems
    // older than the samples comes from a new leader whose clock is behind the old one's, and is a sample of its own.
    if (samples_count_ >= 2) {
        const int64_t since_the_one_before_ns = written_ns - sample(1).written_ns;
        if (since_the_one_before_ns >= 0 && since_the_one_before_ns < std::chrono::duration_cast<std::chrono::nanoseconds>(sample_spacing).count()) {
            sample(0) = ForwardedSample{written_ns, *through};
            return;
        }
    }
    if (samples_count_ == forwarded_sample_capacity) {
        samples_head_ = (samples_head_ + 1) % forwarded_sample_capacity;
        --samples_count_;
    }
    samples_[(samples_head_ + samples_count_) % forwarded_sample_capacity] = ForwardedSample{written_ns, *through};
    ++samples_count_;
}

void KeptReports::discard_those_the_leader_forwarded() {
    const int64_t cutoff_ns = latest_record_written_ns_ - std::chrono::duration_cast<std::chrono::nanoseconds>(reports_forwarded_delay).count();
    // The newest sample written at or before the cutoff is the one that applies; older ones are no longer needed.
    while (samples_count_ >= 2 && samples_[(samples_head_ + 1) % forwarded_sample_capacity].written_ns <= cutoff_ns) {
        samples_head_ = (samples_head_ + 1) % forwarded_sample_capacity;
        --samples_count_;
    }
    if (samples_count_ == 0 || samples_[samples_head_].written_ns > cutoff_ns) {
        return;
    }
    discarded_as_forwarded_ += static_cast<int64_t>(store_.discard_through(samples_[samples_head_].through));
}

void KeptReports::tick(Clock::time_point now) {
    if (now - discarded_at_ >= discard_interval) {
        discarded_at_ = now;
        discard_those_the_leader_forwarded();
        if (losing_ && lost_reported_ == lost_at_last_interval_) {
            losing_ = false;
            PUBSUB_LOG(logger_, pubsub_itc_fw::FwLogLevel::Warning,
                       "KeptReports: no kept report has been overwritten for a second -- {} report(s) still needed were overwritten while the store "
                       "was full, {} in all since this instance started",
                       lost_reported_ - lost_before_this_run_, lost_reported_);
        }
        lost_at_last_interval_ = lost_reported_;
    }
}

void KeptReports::forward_all() {
    store_.discard_without_position_received_before(needed_from());
    // Those the old leader said it forwarded were discarded just before this, on taking the lead; this says how many.
    PUBSUB_LOG(logger_, pubsub_itc_fw::FwLogLevel::Info,
               "KeptReports: taking the lead -- {} kept report(s) discarded because the old leader said it had "
               "forwarded them",
               discarded_as_forwarded_);
    const size_t count = store_.count();
    const size_t bytes = store_.bytes_used();
    PUBSUB_LOG(logger_, pubsub_itc_fw::FwLogLevel::Info,
               "KeptReports: taking the lead -- forwarding {} kept report(s) ({} bytes), each marked as a possible repeat", count, bytes);
    links_.kept_reports_forwarded(discarded_as_forwarded_, static_cast<int64_t>(count), static_cast<int64_t>(bytes));
    discarded_as_forwarded_ = 0;
    store_.take_all(
        [this](int64_t execution_report_seq_no, const uint8_t* report, size_t size) { links_.forward_kept_report(execution_report_seq_no, report, size); });
}

} // namespaces

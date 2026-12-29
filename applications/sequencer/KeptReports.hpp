#pragma once

// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <chrono>
#include <cstddef>
#include <cstdint> // IWYU pragma: keep
#include <optional>
#include <vector>

#include <pubsub_itc_fw/QuillLogger.hpp>

#include "EngineReportPosition.hpp"
#include "KeptReportStore.hpp"

namespace sequencer {

/**
 * @brief What the sequencer thread supplies so that KeptReports can forward reports and tell the test.
 */
class KeptReportsLinksInterface {
  public:
    virtual ~KeptReportsLinksInterface() = default;

    /// Forwards a kept report, @p size bytes at @p bytes, the report's envelope as the engine sent it, with the number
    /// @p execution_report_seq_no sent with it, as a report kept while this instance did not lead.
    virtual void forward_kept_report(int64_t execution_report_seq_no, const uint8_t* bytes, size_t size) = 0;

    /// The gauge of kept reports lost because the store was full, now @p total.
    virtual void kept_reports_lost(int64_t total) = 0;

    /// The test event KeptReportsForwarded.
    virtual void kept_reports_forwarded(int64_t discarded_as_forwarded, int64_t count, int64_t bytes) = 0;
};

/**
 * @brief The reports from the matching engine kept while this instance does not lead, so that it can forward them if it
 *        takes the lead, and the discarding of those no longer needed
 *        (docs/availability/change_of_sequencer_leader.md, section 4.4;
 *        docs/venue/dividing_the_sequencer_and_matching_engine.md, section 6.16).
 *
 * A kept report is no longer needed when either:
 *
 * - a record the leader wrote at least reports_forwarded_delay before the latest record this instance holds says the
 *   leader had forwarded it. The leader's "forwarded" means handed to its connection to the gateway, not received
 *   there, and a report still in its send buffers when its machine fails is lost; hence the delay, by the leader's
 *   clock. The engine numbers every report it sends, so this is how almost every kept report is discarded; or
 * - it does not say where it stands in the engine's reports, so the leader's records cannot cover it, and it arrived
 *   more than a lease period plus the drift allowance before the last time this instance granted its leader a lease.
 *   A leader forwards a report it can forward within a small fraction of a second, so a report that old has been
 *   forwarded unless the leader was holding it back. Reports age only against that time, not against the clock: once
 *   the leader stops asking, because it has died, nothing more ages however long the change of leader takes.
 *
 * A report that says where it stands is never discarded by age. The leader holds back a report for a gateway that has
 * no connection for reports, and one for a member's session that no gateway has yet announced, for as long as that
 * lasts, and its records say it has forwarded only the reports before the oldest it holds back. Discarding by age would
 * throw away the follower's copy of a report the leader never sent, and if the leader then died, the member would
 * never receive it.
 *
 * On taking the lead, those the leader had forwarded are discarded, and the rest forwarded to their members, marked as
 * possible repeats.
 *
 * What the store must hold when a leader dies is the reports the leader had not yet forwarded. The gateways bound them,
 * whatever the rate: each stops reading its members at 16,384 commands with no answer forwarded to it
 * (docs/availability/a_gateway_limits_its_unanswered_commands.md), so the four gateways of a venue have at most about
 * 65,536 between them, and at one and a half reports a command that is about 98,000 reports. The store holds up to
 * 262,144, and 128 MiB of their bytes, allocated once.
 *
 * The timer discards the reports the leader forwarded once a discard_interval, and in a flood more reports than the store
 * holds can arrive in that time, so a full store first discards them without waiting for the timer. A copy is overwritten,
 * and counted as lost, only when the leader's records do not yet say it was forwarded.
 *
 * A report the leader is holding back is kept for as long as the leader holds it, so a gateway without a connection for
 * reports for a long time can fill the store; the oldest copies are then overwritten, and counted as lost. So can a flood
 * of reports for sessions connected nowhere while a configured gateway instance has not announced its sessions
 * (docs/bug_list.md, BUG-0258).
 *
 * One thread, the sequencer's, calls every member function.
 */
class KeptReports {
  public:
    using Clock = std::chrono::steady_clock;

    static constexpr size_t capacity_bytes = 128U * 1024U * 1024U;
    static constexpr size_t capacity_reports = 262'144;
    /// How long before the latest record a record saying how far the leader had forwarded must have been written.
    static constexpr std::chrono::milliseconds reports_forwarded_delay{100};
    /// How often, while not leading, the reports the leader forwarded are discarded.
    static constexpr std::chrono::milliseconds discard_interval{1000};

    /**
     * @param[in] lease_period    The lease period.
     * @param[in] drift_allowance The allowance for the drift between the two machines' clocks.
     */
    KeptReports(Clock::duration lease_period, Clock::duration drift_allowance, KeptReportsLinksInterface& links, pubsub_itc_fw::QuillLogger& logger);

    /// This instance granted its leader's request to lead at @p at.
    void granted_lease_to_leader(Clock::time_point at) {
        last_granted_to_leader_ = at;
    }

    /// Keeps a report from the engine, received at @p now while this instance does not lead: @p size bytes at @p bytes,
    /// with the number @p execution_report_seq_no sent with it, at @p position in the engine's reports if it says.
    void keep(int64_t execution_report_seq_no, const uint8_t* bytes, size_t size, const std::optional<EngineReportPosition>& position, Clock::time_point now);

    /// A record the leader wrote at @p written_ns, by its clock, says it had forwarded every report through @p through,
    /// if it says.
    void leader_record_written(int64_t written_ns, const std::optional<EngineReportPosition>& through);

    /// Discards the kept reports the leader had forwarded at least reports_forwarded_delay before the latest record.
    void discard_those_the_leader_forwarded();

    /// A tick of the timer, at @p now, while this instance does not lead: discards those the leader forwarded, once a
    /// discard_interval.
    void tick(Clock::time_point now);

    /// This instance takes the lead: every kept report still needed is forwarded, and the store emptied.
    void forward_all();

    [[nodiscard]] size_t count() const {
        return store_.count();
    }
    [[nodiscard]] size_t lost() const {
        return store_.lost();
    }

  private:
    // How long before the last grant to the leader a kept report must have arrived to be no longer needed.
    [[nodiscard]] Clock::time_point needed_from() const;

    struct ForwardedSample {
        int64_t written_ns{0};
        EngineReportPosition through{};
    };
    static constexpr size_t forwarded_sample_capacity = 4096;
    // The least time between a sample and the next but one. The leader writes many records a millisecond when it is busy, and
    // almost every one moves its position. Were each one kept as a sample, the samples held could all be more recent than
    // reports_forwarded_delay, and no kept report would ever be discarded (docs/bug_list.md, BUG-0395).
    static constexpr std::chrono::milliseconds sample_spacing{1};
    static_assert(sample_spacing * (forwarded_sample_capacity / 2) > 2 * reports_forwarded_delay,
                  "the samples held must reach back well beyond the delay, or none is ever old enough to be used");

    const Clock::duration lease_period_;
    const Clock::duration drift_allowance_;
    KeptReportsLinksInterface& links_;
    pubsub_itc_fw::QuillLogger& logger_;

    KeptReportStore store_{capacity_bytes, capacity_reports};
    Clock::time_point last_granted_to_leader_{};
    // The number of kept reports lost so far, as last given to the gauge.
    int64_t lost_reported_{0};
    // Whether the store is losing reports now: set by the first report lost, and cleared once a whole discard interval has
    // passed with none lost, so that a run of losses is said twice, when it begins and when it ends, not once for each
    // report. One report kept without a loss does not end it: making room by bytes can free two copies at once.
    bool losing_{false};
    // The number lost before the present run of losses began, and when the last discard interval ended.
    int64_t lost_before_this_run_{0};
    int64_t lost_at_last_interval_{0};
    Clock::time_point discarded_at_{};
    int64_t discarded_as_forwarded_{0};
    // The positions the leader's records have said it forwarded through, oldest first. The newest is what it last
    // said, and any other is at least sample_spacing older than the next but one.
    std::vector<ForwardedSample> samples_ = std::vector<ForwardedSample>(forwarded_sample_capacity);
    size_t samples_head_{0};
    size_t samples_count_{0};
    int64_t latest_record_written_ns_{0};
};

} // namespaces

#pragma once

// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <chrono>
#include <cstdint>
#include <optional>

namespace matching_engine_publisher {

/**
 * @brief Decides when the matching engine publisher stops at the end of the trading day, and whether it reports that the day's
 *        record in the external messaging system is incomplete (docs/venue/start_and_end_of_day.md, section 4.4, and
 *        docs/pubsub/oar_external_stream.md, section 13.6).
 *
 * What the publisher waits for
 * ----------------------------
 * Once the end-of-day end is in the publisher's WAL, every other component stops. The publisher stays up a little longer, for
 * two reasons.
 *
 * The first applies to every publisher. A subscriber that reconnects just after the end-of-day end was written must still be
 * able to receive it, so the publisher always stays up for the time given as @p stay_up.
 *
 * The second applies only to the leading publisher, in an environment that runs the order activity recorder. The recorder
 * reads the execution reports from the leading publisher, publishes an event for each to the external messaging system, and
 * acknowledges each to the publisher once it is finished with it: its event is confirmed by the external messaging system, or
 * it has no event. The publisher stays up until the recorder has acknowledged the day's last execution report, so that the
 * acknowledgement has somewhere to go, and so that the publisher can tell a person if it never comes. The end-of-day begin
 * names the day's last execution report (R-0242); if this publisher never saw the begin, the newest execution report in its
 * WAL is taken instead, which is the same one, because none follows the begin.
 *
 * The recorder itself stops trying after its own end_of_day_wait, counted from when it received the end-of-day end, which is
 * a little after the publisher wrote it. So the publisher waits for the same time and a margin more (margin_beyond_the_recorder),
 * so that a recorder which finishes just at the end of its own wait is not reported as having failed. If the time passes
 * first, the publisher stops, and reports at Critical that the day's external record is incomplete, naming the last execution
 * report the recorder acknowledged. It reports this even when no recorder is running at all, which the recorder itself cannot.
 *
 * The end of the day never waits for any of this: the sequencers and the gateways have already stopped. Only the publisher's
 * own stop is put off.
 *
 * This class only decides. The publisher stops, and writes the log records.
 */
class EndOfDayStop {
  public:
    using Clock = std::chrono::steady_clock;

    /// How much longer than the recorder's own end_of_day_wait the publisher waits for it.
    static constexpr std::chrono::seconds margin_beyond_the_recorder{5};

    /// What the publisher should do now.
    enum class Decision : uint8_t {
        NothingYet,                 ///< The day has not ended, or the publisher is still waiting, or it has already been told to stop.
        Stop,                       ///< Stop for the end of the day. Nothing is missing from the day's external record.
        StopWithTheRecordIncomplete ///< Report at Critical that the day's external record is incomplete, then stop.
    };

    /**
     * @param[in] stay_up        How long every publisher stays up after the end-of-day end, from [end_of_day]
     *                           stay_up_after_the_end_seconds.
     * @param[in] recorder_wait  The recorder's end_of_day_wait, from [recorder_backlog] end_of_day_wait, in an environment that
     *                           runs the recorder; nothing in one that does not.
     */
    EndOfDayStop(std::chrono::milliseconds stay_up, std::optional<std::chrono::milliseconds> recorder_wait)
        : stay_up_(stay_up), recorder_wait_(recorder_wait) {}

    /// The end-of-day begin has been written to the WAL, naming the day's last execution report, or 0 if the day had none.
    void last_execution_report_is(int64_t seq_no) {
        last_execution_report_ = seq_no;
    }

    /// The end-of-day end has been written to the WAL at @p now. Only the first call counts.
    void day_ended(Clock::time_point now) {
        if (!ended_at_.has_value()) {
            ended_at_ = now;
        }
    }

    /// How long ago, at @p now, the end-of-day end was written; nothing if it has not been.
    [[nodiscard]] Clock::duration since_the_end(Clock::time_point now) const {
        return ended_at_.has_value() ? now - *ended_at_ : Clock::duration::zero();
    }

    /// Whether the end-of-day end has been written.
    [[nodiscard]] bool day_has_ended() const {
        return ended_at_.has_value();
    }

    /// Whether this publisher waits for the recorder when it leads, which it does in an environment that runs the recorder.
    [[nodiscard]] bool waits_for_the_recorder() const {
        return recorder_wait_.has_value();
    }

    /// The longest the leading publisher waits for the recorder after the end-of-day end.
    [[nodiscard]] std::chrono::milliseconds longest_wait_for_the_recorder() const {
        return recorder_wait_.value_or(std::chrono::milliseconds::zero()) + margin_beyond_the_recorder;
    }

    /// The day's last execution report: the one the begin named, or else the newest execution report written, @p newest_written.
    [[nodiscard]] int64_t last_execution_report(int64_t newest_written) const {
        return last_execution_report_.value_or(newest_written);
    }

    /**
     * @brief What the publisher should do now. Returns Stop or StopWithTheRecordIncomplete only once.
     *
     * @param[in] now                  The time now.
     * @param[in] leads                Whether this publisher leads. Only the leader serves the recorder, so only it waits for it.
     * @param[in] acknowledged_through The last execution report the recorder has acknowledged.
     * @param[in] newest_written       The newest execution report written to this publisher's WAL.
     */
    Decision decide(Clock::time_point now, bool leads, int64_t acknowledged_through, int64_t newest_written) {
        if (!ended_at_.has_value() || decided_) {
            return Decision::NothingYet;
        }
        const Clock::duration since_the_end = now - *ended_at_;
        if (since_the_end < stay_up_) {
            return Decision::NothingYet;
        }
        if (!recorder_wait_.has_value() || !leads || acknowledged_through >= last_execution_report(newest_written)) {
            decided_ = true;
            return Decision::Stop;
        }
        if (since_the_end < longest_wait_for_the_recorder()) {
            return Decision::NothingYet;
        }
        decided_ = true;
        return Decision::StopWithTheRecordIncomplete;
    }

  private:
    std::chrono::milliseconds stay_up_;
    std::optional<std::chrono::milliseconds> recorder_wait_;
    std::optional<int64_t> last_execution_report_;
    std::optional<Clock::time_point> ended_at_;
    bool decided_{false};
};

} // namespaces

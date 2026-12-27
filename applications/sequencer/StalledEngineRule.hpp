#pragma once

// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <chrono>
#include <cstdint>
#include <optional>

#include <pubsub_itc_fw/RequiredValue.hpp>

namespace sequencer {

/**
 * @brief Decides whether a matching engine that stays connected has stopped working: stopped applying the commands it
 *        is sent, or stopped sending the reports of those it has applied.
 *
 * A connection, a lease and a heartbeat show that an engine can communicate, not that it works. The evidence of work is
 * its progress, which the sequencer asks for once a second with EnginePositionQuery. Each query and the answer to it are
 * a round. Starting a round judges the round just ended and then sends a new query
 * (docs/availability/a_matching_engine_that_stops_working.md, section 3). Two times are kept:
 *
 * - the time without applying a command: it runs while the engine has been sent a command it has not applied, and
 *   neither its highest applied command nor the last report it sent has changed since the previous answer. A report
 *   sent counts as progress here too, because one command can take seconds to apply while it sends report after
 *   report: a member's session ending with hundreds of thousands of resting orders is one command, cancelling them in
 *   pieces, during which the highest applied command does not move;
 * - the time without sending a report: it runs while the engine holds reports and the last report it sent, the pair of
 *   epoch and number, has not changed since the previous answer. The pair is compared, because a report's number starts
 *   again under each new epoch.
 *
 * A round whose answer does not arrive counts as no movement, and an answer counts only for the round whose request id
 * it carries, so a late answer to an earlier query can neither show progress nor hide its absence. The engine is judged
 * by time without progress, not by how far behind it is: under overload a healthy engine is tens of thousands of
 * commands behind, and still moves.
 *
 * The sequencer's own sight of the engine's reports counts too: when the last report it has received from the engine has
 * moved since the previous round, the engine has made progress, whatever its answer says or however late it is. An engine
 * that pauses reading commands while its reports wait to be written answers its query late, but its reports keep
 * arriving.
 *
 * While the sequencer has messages from the engine it has not yet taken, both times start again from zero: the engine
 * may be paused waiting for the sequencer to read its reports, and the delay is then the sequencer's, not the engine's.
 * The same holds for a round that starts more than two query intervals after the one before: the sequencer was not
 * judging meanwhile, so the round says nothing about the engine. The sequencer starts its rounds on a timer checked
 * between messages, as it renews its lease, so that a backlog in its own queue does not hold them up; this is the
 * guard for whatever does.
 *
 * A time that starts runs from the moment the round being judged began, which is the latest moment at which the engine
 * can be shown to have moved, or from the moment the sequencer was first seen with nothing unread from the engine, if
 * that is later. So the engine is judged stopped between the limit and the limit plus one round after it stops, and
 * never sooner than the limit after the sequencer has caught up with it.
 *
 * It decides; it does not log, write or send. One thread, the sequencer's, calls every member function. Times are
 * nanoseconds on one clock, whichever the caller uses.
 */
class StalledEngineRule {
  public:
    /// What the engine said in EnginePosition.
    struct Position {
        int64_t highest_applied{0};
        int32_t reports_sent_epoch{0};
        int64_t reports_sent_through{0};
        int64_t reports_held{0};
    };

    /// The last report the sequencer has received from the engine: the epoch it was numbered under, and its number.
    struct ReportReceived {
        int32_t epoch{0};
        int64_t number{0};

        [[nodiscard]] bool operator!=(const ReportReceived& other) const {
            return epoch != other.epoch || number != other.number;
        }
    };

    /// What was known of the round last judged, for the test event that describes a round without progress.
    struct RoundJudged {
        // When its query was sent.
        int64_t started_ns{0};
        // From the start of the round before it to its own start; 0 for the first.
        int64_t gap_since_previous_ns{0};
        // Whether the answer to its query arrived before the next round started.
        bool answered{false};
        // From its query to the answer arriving, if it arrived.
        int64_t answer_delay_ns{0};
        // The answer, if it arrived.
        Position answer{};
        // The highest command sent to the engine when the round started.
        int64_t highest_sent{0};
        // Whether the sequencer had unread messages from the engine when it was judged.
        bool unread_from_engine{false};
        // How long a time had run when judging this round stopped it, the longer if both did; 0 if none did.
        int64_t ended_after_ns{0};
    };

    /// The judgement made at the start of a round.
    enum class Verdict : uint8_t { working, stopped_applying, stopped_sending };

    /// How often the sequencer asks the engine for its position, and so how long a round lasts.
    static constexpr std::chrono::seconds query_interval{1};

    explicit StalledEngineRule(std::chrono::seconds limit) : limit_ns_{std::chrono::duration_cast<std::chrono::nanoseconds>(limit).count()} {}

    /**
     * @brief Judges the round just ended, then starts a new one. Called once a second, just before the query is sent.
     * @param[in] now_ns             The time now.
     * @param[in] highest_sent       The highest sequence number of a command sent to the engine so far.
     * @param[in] unread_from_engine Whether the sequencer has, now, messages from the engine it has not yet taken.
     * @param[in] report_received    The last report the sequencer has received from the engine, now.
     * @return The judgement of the engine as of the round just ended.
     */
    [[nodiscard]] Verdict start_round(int64_t now_ns, int64_t highest_sent, bool unread_from_engine, const ReportReceived& report_received) {
        if (round_open_) {
            last_round_judged_ = RoundJudged{round_started_ns_,
                                             previous_round_started_ns_.has_value() ? round_started_ns_ - *previous_round_started_ns_ : 0,
                                             round_answer_.has_value(),
                                             round_answer_.has_value() ? round_answer_arrived_ns_ - round_started_ns_ : 0,
                                             round_answer_.value_or(Position{}),
                                             round_highest_sent_,
                                             unread_from_engine};
            round_stopped_after_ns_ = 0;
            const bool reports_arrived = last_report_received_.has_value() && report_received != *last_report_received_;
            judge_round(now_ns, unread_from_engine, reports_arrived);
            last_round_judged_.ended_after_ns = round_stopped_after_ns_;
            previous_round_started_ns_ = round_started_ns_;
        }
        last_report_received_ = report_received;
        round_open_ = true;
        ++request_id_;
        round_started_ns_ = now_ns;
        round_highest_sent_ = highest_sent;
        round_answer_.reset();
        return verdict(now_ns);
    }

    /// The request id to send on the query of the round just started.
    [[nodiscard]] int64_t request_id() const {
        return request_id_;
    }

    /**
     * @brief The engine's answer to a query. Ignored unless it answers the query of the present round.
     * @param[in] request_id The request id the answer carries.
     * @param[in] position   What the engine said.
     * @param[in] arrived_ns When this thread took the answer, on the clock start_round is given.
     */
    void answer(int64_t request_id, const Position& position, int64_t arrived_ns) {
        if (!round_open_ || request_id != request_id_) {
            return;
        }
        round_answer_ = position;
        round_answer_arrived_ns_ = arrived_ns;
    }

    /// What was known of the round last judged, by the latest call to start_round.
    [[nodiscard]] const RoundJudged& last_round_judged() const {
        return last_round_judged_;
    }

    /// Forgets everything about the engine, for when the sequencer stops judging it or starts judging another.
    void restart() {
        round_open_ = false;
        previous_round_started_ns_.reset();
        last_report_received_.reset();
        round_answer_.reset();
        last_answer_.reset();
        without_applying_.reset();
        without_sending_.reset();
        with_nothing_unread_.reset();
    }

    /// The longest either time has run, in nanoseconds, since the rule was made: the longest an engine has been seen
    /// without progress while it had work.
    [[nodiscard]] int64_t longest_without_progress_ns() const {
        return longest_without_progress_ns_;
    }

    /// How long the time without applying a command has run, or 0 if it is not running.
    [[nodiscard]] int64_t applying_without_progress_ns(int64_t now_ns) const {
        return without_applying_.running ? now_ns - without_applying_.since_ns : 0;
    }

    /// How long the time without sending a report has run, or 0 if it is not running.
    [[nodiscard]] int64_t sending_without_progress_ns(int64_t now_ns) const {
        return without_sending_.running ? now_ns - without_sending_.since_ns : 0;
    }

    /// How long the engine has gone without progress, by whichever time has run longer, or 0 if neither runs.
    [[nodiscard]] int64_t without_progress_ns(int64_t now_ns) const {
        const int64_t applying = applying_without_progress_ns(now_ns);
        const int64_t sending = sending_without_progress_ns(now_ns);
        return applying > sending ? applying : sending;
    }

    /// The limit, in nanoseconds.
    [[nodiscard]] int64_t limit_ns() const {
        return limit_ns_;
    }

  private:
    // A time that may be running: whether it runs, and since when. It is not a std::optional<int64_t>, because gcc 8.5,
    // the compiler on RHEL 8, reports an optional's value as possibly used uninitialised even where the code reads it
    // only after checking that it is there, and the build treats every warning as an error.
    struct RunningTime {
        bool running{false};
        int64_t since_ns{0};

        void start(int64_t at_ns) {
            running = true;
            since_ns = at_ns;
        }

        void reset() {
            running = false;
            since_ns = 0;
        }
    };

    void judge_round(int64_t now_ns, bool unread_from_engine, bool reports_arrived) {
        const std::optional<Position> previous = last_answer_;
        if (round_answer_.has_value()) {
            last_answer_ = round_answer_;
        }
        if (unread_from_engine) {
            stop(without_applying_, now_ns);
            stop(without_sending_, now_ns);
            with_nothing_unread_.reset();
            return;
        }
        if (now_ns - round_started_ns_ > 2 * query_interval_ns) {
            // The sequencer was not judging: the times start again from now.
            stop(without_applying_, now_ns);
            stop(without_sending_, now_ns);
            with_nothing_unread_.start(now_ns);
            return;
        }
        if (!with_nothing_unread_.running) {
            with_nothing_unread_.start(now_ns);
        }
        if (reports_arrived) {
            stop(without_applying_, now_ns);
            stop(without_sending_, now_ns);
            return;
        }
        judge_applying(now_ns, previous);
        judge_sending(now_ns, previous);
    }

    static constexpr int64_t query_interval_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(query_interval).count();

    void judge_applying(int64_t now_ns, const std::optional<Position>& previous) {
        if (round_answer_.has_value()) {
            const bool moved = !previous.has_value() || round_answer_->highest_applied != previous->highest_applied || reports_moved(*previous);
            const bool work_outstanding = round_highest_sent_ > round_answer_->highest_applied;
            if (moved || !work_outstanding) {
                stop(without_applying_, now_ns);
                return;
            }
        } else {
            const int64_t applied_known = previous.has_value() ? previous->highest_applied : 0;
            if (round_highest_sent_ <= applied_known) {
                stop(without_applying_, now_ns);
                return;
            }
        }
        run(without_applying_);
    }

    // Whether the last report sent, the pair of epoch and number, differs in this round's answer from @p previous.
    [[nodiscard]] bool reports_moved(const Position& previous) const {
        const Position& this_round = pubsub_itc_fw::required_value(round_answer_, "StalledEngineRule: this round's answer");
        return this_round.reports_sent_epoch != previous.reports_sent_epoch || this_round.reports_sent_through != previous.reports_sent_through;
    }

    void judge_sending(int64_t now_ns, const std::optional<Position>& previous) {
        if (round_answer_.has_value()) {
            const bool moved = !previous.has_value() || reports_moved(*previous);
            if (moved || round_answer_->reports_held == 0) {
                stop(without_sending_, now_ns);
                return;
            }
        } else if (!previous.has_value() || previous->reports_held == 0) {
            stop(without_sending_, now_ns);
            return;
        }
        run(without_sending_);
    }

    // A time that starts runs from the start of the round being judged, or from when the sequencer was first seen with
    // nothing unread from the engine, if that is later.
    void run(RunningTime& time) const {
        if (!time.running) {
            const int64_t caught_up_ns = with_nothing_unread_.running ? with_nothing_unread_.since_ns : 0;
            time.start(round_started_ns_ > caught_up_ns ? round_started_ns_ : caught_up_ns);
        }
    }

    // A time that stops is recorded, if it is the longest seen, and starts again from zero.
    void stop(RunningTime& time, int64_t now_ns) {
        if (time.running) {
            note_longest(now_ns - time.since_ns);
            if (now_ns - time.since_ns > round_stopped_after_ns_) {
                round_stopped_after_ns_ = now_ns - time.since_ns;
            }
        }
        time.reset();
    }

    void note_longest(int64_t elapsed_ns) {
        if (elapsed_ns > longest_without_progress_ns_) {
            longest_without_progress_ns_ = elapsed_ns;
        }
    }

    [[nodiscard]] Verdict verdict(int64_t now_ns) {
        if (without_applying_.running) {
            note_longest(now_ns - without_applying_.since_ns);
            if (now_ns - without_applying_.since_ns >= limit_ns_) {
                return Verdict::stopped_applying;
            }
        }
        if (without_sending_.running) {
            note_longest(now_ns - without_sending_.since_ns);
            if (now_ns - without_sending_.since_ns >= limit_ns_) {
                return Verdict::stopped_sending;
            }
        }
        return Verdict::working;
    }

    int64_t limit_ns_;
    bool round_open_{false};
    int64_t request_id_{0};
    int64_t round_started_ns_{0};
    int64_t round_highest_sent_{0};
    std::optional<Position> round_answer_;
    int64_t round_answer_arrived_ns_{0};
    std::optional<int64_t> previous_round_started_ns_;
    std::optional<ReportReceived> last_report_received_;
    RoundJudged last_round_judged_{};
    int64_t round_stopped_after_ns_{0};
    std::optional<Position> last_answer_;
    RunningTime without_applying_;
    RunningTime without_sending_;
    RunningTime with_nothing_unread_;
    int64_t longest_without_progress_ns_{0};
};

} // namespaces

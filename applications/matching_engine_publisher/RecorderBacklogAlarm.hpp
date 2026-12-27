#pragma once

// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace matching_engine_publisher {

/**
 * @brief Decides when the matching engine publisher should tell a person that the order activity recorder has fallen behind,
 *        and when it should tell them that the recorder has caught up again (docs/pubsub/oar_external_stream.md, section 13.2).
 *
 * What "behind" means
 * -------------------
 * The order activity recorder reads execution reports from the publisher and publishes an event for each one to the external
 * messaging system, such as Kafka. Once the external messaging system has confirmed that it holds the event, the recorder sends
 * the publisher an acknowledgement that names the sequence number of that execution report. So at any moment some execution
 * reports have been written to the publisher's WAL but not yet acknowledged. Normally the oldest of these is only a fraction of
 * a second old. If the recorder has stopped, or cannot reach the external messaging system, the oldest one gets older and
 * older.
 *
 * When the oldest execution report that has not been acknowledged is older than the limit given to the constructor, check()
 * returns Raised, once. The publisher then writes a log record at Critical. Later, when the recorder has acknowledged every
 * execution report that was written before the previous check, check() returns Cleared, and the publisher writes a log record
 * at Info. Nothing here affects trading. This class only decides when to tell someone; the publisher writes the log records.
 *
 * How the age is measured
 * -----------------------
 * The publisher does not keep the time at which each execution report was written, because during a long outage that would
 * be millions of times. Instead, each time check() is called, which is once a second, this class writes down a sample: the
 * sequence number of the newest execution report written so far, and the time of the check.
 *
 * Suppose the recorder has acknowledged everything up to sequence number 1000. The oldest report still waiting is the first
 * one after 1000. Look for the oldest sample whose sequence number is greater than 1000. That report was certainly written by
 * the time that sample was taken, because the sample's sequence number had already reached it. So the time since that sample
 * was taken is a lower bound on how long the report has been waiting. It can be short by at most the time between two checks,
 * which is one second. It is never too long, so the alarm is never raised early.
 *
 * Samples whose sequence number has been acknowledged are thrown away, since they say nothing about reports still waiting.
 *
 * The samples are kept in a ring of fixed size, chosen in the constructor to be big enough to hold one sample a second for
 * the whole of the limit, plus a few more. That means a long outage uses no more memory than a short one. The ring can only
 * fill up when the oldest sample is already older than the limit, which means the alarm has already been raised. When it is
 * full, the newest sample is not added as a new entry. Instead, the newest entry already in the ring has its sequence number
 * moved forward to the newest execution report, and keeps its old time. This can make the reports it now covers look older
 * than they are, but only after the alarm has been raised, and only until the recorder has acknowledged them.
 *
 * Which publisher measures
 * ------------------------
 * Only the leading publisher has subscribers, so only the leading publisher measures, between start_watching() and
 * stop_watching(). When a publisher starts to lead, it does not know how long the execution reports not yet acknowledged have
 * already been waiting, so it counts them all as having been written at the moment it started to lead.
 */
class RecorderBacklogAlarm {
  public:
    using Clock = std::chrono::steady_clock;

    enum class Change : uint8_t {
        None,   ///< Nothing has changed: tell nobody anything.
        Raised, ///< The recorder has just been found to be behind. Tell a person, giving the age from waiting_age().
        Cleared ///< The recorder has just caught up after being behind. Tell a person.
    };

    /**
     * @param[in] limit          How old the oldest execution report that has not been acknowledged may become before a person is
     *                           told.
     * @param[in] check_interval How often the publisher calls check(). It decides how many samples the ring must hold to
     *                           cover the whole of the limit.
     */
    RecorderBacklogAlarm(Clock::duration limit, Clock::duration check_interval)
        : limit_(limit), samples_(static_cast<size_t>(limit / check_interval) + places_beyond_the_limit) {}

    /**
     * @brief An execution report has been written to the publisher's WAL.
     *
     * @param[in] seq_no Its sequence number.
     */
    void report_written(int64_t seq_no) {
        newest_written_ = std::max(newest_written_, seq_no);
    }

    /**
     * @brief A recorder has told the publisher that the external messaging system holds the event for every execution report
     *        up to and including @p seq_no.
     *
     * The recorder says this in two ways: by acknowledging an execution report, and by subscribing to be sent the execution
     * reports after @p seq_no, which it does only after finding that the external messaging system already holds everything
     * up to that point.
     *
     * Both instances of the recorder publish to the same place, so an acknowledgement from either one counts. A smaller
     * sequence number than one already acknowledged changes nothing.
     *
     * @param[in] seq_no The sequence number.
     */
    void acknowledged(int64_t seq_no) {
        acknowledged_through_ = std::max(acknowledged_through_, seq_no);
    }

    /**
     * @brief This publisher has begun to lead, so from now on it is the one that measures the recorder's backlog and tells a
     *        person about it.
     *
     * Any execution reports not yet acknowledged are counted as having been written at @p now, because this publisher cannot
     * tell how long they have already been waiting.
     *
     * @param[in] now The time.
     */
    void start_watching(Clock::time_point now) {
        forget_samples();
        watching_ = true;
        raised_ = false;
        take_sample(now);
    }

    /**
     * @brief This publisher no longer leads. The publisher that now leads takes over measuring the backlog.
     *
     * @return Whether the alarm was raised at the moment this publisher stopped leading. If it was, the publisher tells a
     *         person that it no longer reports on the backlog, so that they do not wait for it to say the recorder has caught up.
     */
    [[nodiscard]] bool stop_watching() {
        const bool was_raised = raised_;
        forget_samples();
        watching_ = false;
        raised_ = false;
        return was_raised;
    }

    /**
     * @brief Takes a sample, throws away the samples that have been acknowledged, and decides whether to tell a person
     *        anything. The publisher calls it once a check interval.
     *
     * @param[in] now The time.
     * @return Raised or Cleared if a person needs to be told something they have not yet been told; otherwise None.
     */
    [[nodiscard]] Change check(Clock::time_point now) {
        if (!watching_) {
            return Change::None;
        }
        take_sample(now);
        while (count_ > 0 && samples_[first_].newest_written <= acknowledged_through_) {
            first_ = (first_ + 1) % samples_.size();
            --count_;
        }
        const Clock::duration age = waiting_age(now);
        if (!raised_ && age >= limit_) {
            raised_ = true;
            return Change::Raised;
        }
        // The recorder has caught up when no sample is left except, at most, the one taken during this call. That means every
        // execution report written before the previous check has been acknowledged. A report written in the last second may
        // still be waiting, which is normal when the venue is busy.
        if (raised_ && (count_ == 0 || (count_ == 1 && samples_[first_].taken == now))) {
            raised_ = false;
            return Change::Cleared;
        }
        return Change::None;
    }

    /**
     * @param[in] now The time.
     * @return How long the oldest execution report that has not been acknowledged has been waiting, measured from the oldest
     *         sample that still covers it. This may be up to one check interval less than the true time. It is zero when no
     *         report is waiting, or when every report waiting was written since the last sample was taken.
     */
    [[nodiscard]] Clock::duration waiting_age(Clock::time_point now) const {
        return count_ == 0 ? Clock::duration::zero() : now - samples_[first_].taken;
    }

    /// The sequence number of the last execution report that either instance of the recorder has acknowledged.
    [[nodiscard]] int64_t acknowledged_through() const {
        return acknowledged_through_;
    }

    /// The sequence number of the newest execution report written to the publisher's WAL.
    [[nodiscard]] int64_t newest_written() const {
        return newest_written_;
    }

    /// Whether a person has been told that the recorder is behind, and has not yet been told that it has caught up.
    [[nodiscard]] bool raised() const {
        return raised_;
    }

    /// Whether this publisher measures the backlog: only while it leads, because the recorder acknowledges only the leader.
    [[nodiscard]] bool watching() const {
        return watching_;
    }

  private:
    // How many more places the ring has than one a second for the whole of the limit. One is for the sample that has just
    // become older than the limit, which is the one that raises the alarm. The others allow for timer events that arrive a
    // little early, so that more checks than expected fall within the limit.
    static constexpr size_t places_beyond_the_limit = 4;

    // What was true at one check: the newest execution report written by then, and the time of the check.
    struct Sample {
        int64_t newest_written{0};
        Clock::time_point taken;
    };

    // Adds a sample for this check, unless nothing has been written since the last sample, or everything written has already
    // been acknowledged. When the ring is full, moves the newest sample forward instead, as the class description explains.
    void take_sample(Clock::time_point now) {
        const int64_t newest_sampled = count_ == 0 ? 0 : samples_[(first_ + count_ - 1) % samples_.size()].newest_written;
        if (newest_written_ <= std::max(newest_sampled, acknowledged_through_)) {
            return;
        }
        if (count_ == samples_.size()) {
            samples_[(first_ + count_ - 1) % samples_.size()].newest_written = newest_written_;
            return;
        }
        samples_[(first_ + count_) % samples_.size()] = Sample{newest_written_, now};
        ++count_;
    }

    // Empties the ring.
    void forget_samples() {
        first_ = 0;
        count_ = 0;
    }

    Clock::duration limit_;
    // The samples, held as a ring: the oldest is at index first_, and there are count_ of them, each following the one before
    // and wrapping round from the end of the vector to its start. The vector's size is set once, in the constructor.
    std::vector<Sample> samples_;
    size_t first_{0};
    size_t count_{0};
    int64_t newest_written_{0};
    int64_t acknowledged_through_{0};
    // Whether this publisher leads, and so measures the backlog.
    bool watching_{false};
    // Whether a person has been told that the recorder is behind, and not yet told that it has caught up.
    bool raised_{false};
};

} // namespaces

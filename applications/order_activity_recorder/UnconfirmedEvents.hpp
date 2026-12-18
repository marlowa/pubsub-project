#pragma once

// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <chrono>
#include <cstdint>
#include <deque>
#include <optional>

namespace order_activity_recorder {

/**
 * @brief The events handed to the external messaging system and not yet confirmed, in order, and how far the recorder may say it
 *        has finished when some of them are.
 *
 * A record that gives no event is finished with as soon as every event before it is confirmed. It is kept with the event before
 * it, so that the two are finished with together.
 */
class UnconfirmedEvents {
  public:
    using Clock = std::chrono::steady_clock;

    /**
     * @param[in] seq_no The record whose event has been handed over. It is later than every one given before.
     * @param[in] now    The time.
     */
    void add(int64_t seq_no, Clock::time_point now) {
        events_.push_back({seq_no, seq_no, now});
    }

    /**
     * @brief Passes over a record that gives no event.
     *
     * @param[in] seq_no The record. It is later than every one given before.
     * @return Whether it is finished with already, because no event before it is unconfirmed.
     */
    [[nodiscard]] bool pass_over(int64_t seq_no) {
        if (events_.empty()) {
            return true;
        }
        events_.back().finishes_through = seq_no;
        return false;
    }

    /**
     * @brief Takes a confirmation of an event and every event before it.
     *
     * @param[in] seq_no The event's record.
     * @return The last record now finished with, or nothing if the confirmation is of no event that is held.
     */
    [[nodiscard]] std::optional<int64_t> confirm_through(int64_t seq_no) {
        return confirm_through(seq_no, [](Clock::time_point) {});
    }

    /**
     * @brief As confirm_through above, telling each_confirmed when each event it confirms was handed over, oldest first, so that
     *        the caller can measure how long each waited to be confirmed.
     *
     * @param[in] seq_no         The event's record.
     * @param[in] each_confirmed Called with the time each confirmed event was handed over.
     * @return The last record now finished with, or nothing if the confirmation is of no event that is held.
     */
    template <typename EachConfirmed> [[nodiscard]] std::optional<int64_t> confirm_through(int64_t seq_no, EachConfirmed&& each_confirmed) {
        std::optional<int64_t> finished;
        while (!events_.empty() && events_.front().seq_no <= seq_no) {
            each_confirmed(events_.front().handed_over);
            finished = events_.front().finishes_through;
            events_.pop_front();
        }
        return finished;
    }

    void clear() {
        events_.clear();
    }

    [[nodiscard]] int64_t count() const {
        return static_cast<int64_t>(events_.size());
    }

    /// When the event that has waited longest was handed over, or nothing if none is waiting.
    [[nodiscard]] std::optional<Clock::time_point> oldest_handed_over() const {
        return events_.empty() ? std::nullopt : std::optional<Clock::time_point>(events_.front().handed_over);
    }

  private:
    struct Event {
        int64_t seq_no;
        // The last record before the next event's, which is finished with when this event is confirmed.
        int64_t finishes_through;
        Clock::time_point handed_over;
    };

    std::deque<Event> events_;
};

} // namespaces

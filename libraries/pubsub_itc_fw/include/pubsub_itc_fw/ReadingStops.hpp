#pragma once

// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <chrono>
#include <cstdint>
#include <optional>

namespace pubsub_itc_fw {

/** @ingroup reactor_subsystem */

/**
 * @brief Counts how often the reactor has stopped reading one connection because its buffer was filling, and tells when it
 *        has stayed stopped for so long that its application must be stuck.
 *
 * Stopping, and starting again once the application has used enough of the buffer, is how a fast sender is slowed. It can
 * happen thousands of times a second, so the stops are counted here and reported together at each housekeeping tick. A
 * connection that stays stopped is another matter: its application is not using what it was sent, and an operator has to
 * know. Used only on the reactor thread, and never uses the heap.
 */
class ReadingStops {
  public:
    using TimePoint = std::chrono::steady_clock::time_point;
    using Duration = std::chrono::steady_clock::duration;

    /// Records that reading has stopped, at @p now.
    void stopped(TimePoint now) {
        ++stops_to_report_;
        stopped_since_ = now;
        long_stop_reported_ = false;
    }

    /**
     * @brief Records that reading has started again, at @p now.
     * @return How long it had been stopped, if long_stop() had reported that stop; otherwise no value.
     */
    [[nodiscard]] std::optional<Duration> started_again(TimePoint now) {
        std::optional<Duration> reported_stop_lasted;
        if (long_stop_reported_ && stopped_since_.has_value()) {
            reported_stop_lasted = now - *stopped_since_;
        }
        stopped_since_.reset();
        long_stop_reported_ = false;
        return reported_stop_lasted;
    }

    /// The number of stops since the last call.
    [[nodiscard]] int64_t take_stops_to_report() {
        const int64_t stops = stops_to_report_;
        stops_to_report_ = 0;
        return stops;
    }

    /**
     * @brief How long reading has been stopped at @p now, if that is @p limit or longer and has not been reported by an
     *        earlier call; otherwise no value. So each long stop is reported once.
     */
    [[nodiscard]] std::optional<Duration> long_stop(TimePoint now, Duration limit) {
        if (!stopped_since_.has_value() || long_stop_reported_ || now - *stopped_since_ < limit) {
            return std::nullopt;
        }
        long_stop_reported_ = true;
        return now - *stopped_since_;
    }

  private:
    int64_t stops_to_report_{0};
    std::optional<TimePoint> stopped_since_;
    bool long_stop_reported_{false};
};

} // namespaces

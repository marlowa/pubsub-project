#pragma once

// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <cstdint>

namespace binary_order_gateway {

/**
 * @brief Decides when to send a member a Heartbeat, and when a member has been silent for so long that its session must end.
 *
 * When a machine or a network is lost, nothing closes the connections to it, and only silence shows that the member has gone. So a member
 * sends something at least once in each heartbeat interval, which it chooses in its Logon, and so does the gateway. A member from which
 * nothing has arrived for more than twice the interval is taken to have gone. Twice, because a member that sends its Heartbeats exactly
 * an interval apart is already late by the time each takes to arrive.
 *
 * The gateway calls on_second() once a second for each logged-on member. Seconds are counted, not read from a clock, so that a gateway
 * that was itself held up does not take its members to have been silent meanwhile.
 */
class MemberLiveness {
  public:
    enum class Action : uint8_t {
        None,
        SendHeartbeat, ///< Nothing has been sent to the member for the interval.
        EndSession     ///< Nothing has arrived from the member for more than twice the interval.
    };

    /// The member is logged on, and asked for this interval, which is greater than zero.
    void logged_on(int32_t interval_seconds) {
        interval_seconds_ = interval_seconds;
        seconds_since_sent_ = 0;
        seconds_since_received_ = 0;
    }

    /// Something was sent to the member, so it needs no Heartbeat for another interval.
    void sent() {
        seconds_since_sent_ = 0;
    }

    /// Something arrived from the member. Also called each second while the gateway is not reading from its members, whose silence
    /// then says nothing about them.
    void received() {
        seconds_since_received_ = 0;
    }

    /// A second has passed.
    [[nodiscard]] Action on_second() {
        ++seconds_since_sent_;
        ++seconds_since_received_;
        // Subtracted rather than doubled, so that no interval a member may ask for is too large to work with.
        if (seconds_since_received_ - interval_seconds_ > interval_seconds_) {
            return Action::EndSession;
        }
        if (seconds_since_sent_ >= interval_seconds_) {
            seconds_since_sent_ = 0;
            return Action::SendHeartbeat;
        }
        return Action::None;
    }

    [[nodiscard]] int32_t seconds_since_received() const {
        return seconds_since_received_;
    }

  private:
    int32_t interval_seconds_{0};
    int32_t seconds_since_sent_{0};
    int32_t seconds_since_received_{0};
};

} // namespaces

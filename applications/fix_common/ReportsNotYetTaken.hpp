#pragma once

// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <cstddef>
#include <cstdint>

namespace fix_common {

/**
 * @brief How many execution reports an order gateway has sent to one member that the member's connection may not have
 *        taken yet, so that a member that falls behind is noticed before its connection's queue is full
 *        (docs/availability/pacing_each_members_reports.md, section 7).
 *
 * The queue belongs to the reactor's thread, and the gateway cannot look at it. What the gateway can do is ask to be told when
 * everything waiting for the connection has been written (ApplicationThread::request_writable_notification). It asks once in
 * every ask_every reports, so that a member that keeps up costs almost nothing, and what had been sent when it asked is known to
 * have been taken when it is told. The figure is therefore never too low, and for a member that keeps up it stays small.
 */
class ReportsNotYetTaken {
  public:
    static constexpr int64_t ask_every = 1024;

    /// The most that may be waiting. Past either, the member has fallen behind.
    struct Limits {
        int64_t reports{0};
        int64_t bytes{0};
    };

    /// What the gateway does once it has sent a report.
    enum class Next : int8_t {
        Nothing,
        AskWhenTaken, ///< Ask to be told when the connection has taken everything, and call asked().
        FellBehind,   ///< Send the member nothing more until its connection has taken everything.
    };

    /// A report of @p bytes bytes has been sent to the member.
    [[nodiscard]] Next sent(size_t bytes, const Limits& limits) {
        ++reports_;
        bytes_ += static_cast<int64_t>(bytes);
        if (reports_ > limits.reports || bytes_ > limits.bytes) {
            return Next::FellBehind;
        }
        // A few large reports can reach the limit on bytes before there are ask_every of them.
        const bool enough_to_ask = reports_ >= ask_every || bytes_ >= limits.bytes / 8;
        return enough_to_ask && !asked_ ? Next::AskWhenTaken : Next::Nothing;
    }

    /// The gateway is asking to be told when the connection has taken everything. It may ask while an earlier question is
    /// unanswered: the answer then counts for what had been sent at the earlier one.
    void asked() {
        if (!asked_) {
            asked_ = true;
            reports_when_asked_ = reports_;
            bytes_when_asked_ = bytes_;
        }
    }

    /// The connection has taken everything that had been sent when the gateway asked.
    void taken() {
        if (asked_) {
            asked_ = false;
            reports_ -= reports_when_asked_;
            bytes_ -= bytes_when_asked_;
        }
    }

    /// The reports that may still be waiting.
    [[nodiscard]] int64_t reports() const {
        return reports_;
    }

  private:
    int64_t reports_{0};
    int64_t bytes_{0};
    bool asked_{false};
    int64_t reports_when_asked_{0};
    int64_t bytes_when_asked_{0};
};

} // namespaces

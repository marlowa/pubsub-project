#pragma once

// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <chrono>
#include <cstdint>
#include <initializer_list>
#include <optional>
#include <string>
#include <utility>

namespace order_activity_recorder {

/**
 * @brief Decides when a person is told that the recorder cannot store events in the external messaging system
 *        (docs/pubsub/oar_external_stream.md, section 13.7).
 *
 * The recorder cannot store events while it has no connection, while it does not know where to resume, or while events are waiting
 * and none is being stored. When any one of these has lasted for the time given, a person is told, once, and is told again when
 * all of them are over. This object only decides; the recorder writes the log records.
 *
 * An instance that does not lead has nothing to store and nowhere to resume, so only its connection matters.
 */
class CannotStoreAlarm {
  public:
    using Clock = std::chrono::steady_clock;

    enum class Change : uint8_t {
        None,
        Raised, ///< Tell a person that events cannot be stored, and why().
        Cleared ///< Tell a person that they can be stored again.
    };

    /**
     * @param[in] limit How long the recorder may be unable to store events before a person is told.
     */
    explicit CannotStoreAlarm(Clock::duration limit) : limit_(limit) {}

    /**
     * @param[in] now    The time.
     * @param[in] reason What went wrong.
     */
    void disconnected(Clock::time_point now, const std::string& reason) {
        begin(disconnected_, now, reason);
    }

    void connected() {
        disconnected_.since.reset();
    }

    /**
     * @param[in] now    The time.
     * @param[in] reason Why the recorder does not know where to resume.
     */
    void position_unknown(Clock::time_point now, const std::string& reason) {
        begin(position_unknown_, now, reason);
    }

    void position_known() {
        position_unknown_.since.reset();
    }

    /**
     * @brief An event is waiting to be stored.
     *
     * @param[in] now The time.
     */
    void event_waiting(Clock::time_point now) {
        if (!nothing_stored_.since.has_value()) {
            begin(nothing_stored_, now, "events are waiting and none has been confirmed");
            some_stored_ = false;
        }
    }

    /**
     * @brief An event has been stored, and others may still be waiting.
     *
     * @param[in] now The time.
     */
    void event_stored(Clock::time_point now) {
        if (nothing_stored_.since.has_value()) {
            nothing_stored_.since = now;
            some_stored_ = true;
        }
    }

    void no_event_waiting() {
        nothing_stored_.since.reset();
    }

    /**
     * @brief This instance has begun to lead, or has stopped. Nothing is now known of a position or of events waiting.
     *
     * A person who had been told of a problem is told again of one that is still there, because what it means depends on whether
     * this instance leads.
     */
    void role_changed() {
        position_unknown_.since.reset();
        nothing_stored_.since.reset();
        tell_again_ = raised_;
    }

    /**
     * @param[in] now The time.
     * @return Whether there is something to tell a person since the last call.
     */
    [[nodiscard]] Change check(Clock::time_point now) {
        // Events that are waiting while others are stored do not stop the alarm being over, or it never would be while the venue
        // is busy.
        const bool able = !disconnected_.since.has_value() && !position_unknown_.since.has_value() && (!nothing_stored_.since.has_value() || some_stored_);
        const Cause* overdue = nullptr;
        for (const Cause* cause : {&disconnected_, &position_unknown_, &nothing_stored_}) {
            if (overdue == nullptr && cause->since.has_value() && now - *cause->since >= limit_) {
                overdue = cause;
            }
        }
        if ((!raised_ || tell_again_) && overdue != nullptr) {
            raised_ = true;
            tell_again_ = false;
            why_ = overdue->reason;
            return Change::Raised;
        }
        if (raised_ && able) {
            raised_ = false;
            tell_again_ = false;
            return Change::Cleared;
        }
        return Change::None;
    }

    /**
     * @return When the recorder lost its connection to the external messaging system, or, for an instance that has just started or
     *         changed role, when it began waiting for its first connection; nothing while it has a connection. The leading
     *         instance uses it to decide whether to give way to the other (docs/pubsub/oar_external_stream.md, section 12).
     */
    [[nodiscard]] std::optional<Clock::time_point> disconnected_since() const {
        return disconnected_.since;
    }

    /// The reason for the last alarm raised.
    [[nodiscard]] const std::string& why() const {
        return why_;
    }

  private:
    struct Cause {
        std::optional<Clock::time_point> since;
        std::string reason;
    };

    // A cause that is there already keeps the time it began.
    static void begin(Cause& cause, Clock::time_point now, const std::string& reason) {
        if (!cause.since.has_value()) {
            cause.since = now;
        }
        cause.reason = reason;
    }

    Clock::duration limit_;
    Cause disconnected_;
    Cause position_unknown_;
    Cause nothing_stored_;
    // Whether an event has been stored since events began to wait.
    bool some_stored_{false};
    bool raised_{false};
    // Whether the role has changed since a person was told of a problem.
    bool tell_again_{false};
    std::string why_;
};

} // namespaces

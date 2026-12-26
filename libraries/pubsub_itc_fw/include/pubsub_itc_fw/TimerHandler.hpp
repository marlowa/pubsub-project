#pragma once

// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <chrono>
#include <cstdint>

#include <sys/epoll.h>
#include <sys/timerfd.h>

#include <pubsub_itc_fw/EventHandler.hpp>
#include <pubsub_itc_fw/QuillLogger.hpp>
#include <pubsub_itc_fw/ThreadID.hpp>
#include <pubsub_itc_fw/Timer.hpp>
#include <pubsub_itc_fw/TimerArmingNumber.hpp>

namespace pubsub_itc_fw {

class Reactor;
class ApplicationThread;

/**
 * @brief The reactor's side of one timer: its timer descriptor, and the event handler that turns each ring into a
 *        message for the thread that owns the timer.
 *
 * Made once, when the owning thread creates the timer, with its descriptor unarmed, and destroyed only when the thread
 * shuts down. Starting the timer arms the descriptor (arm()), stopping it disarms it (disarm()), and neither makes a new
 * descriptor or frees anything. Every ring carries the arming number it was armed with (TimerArmingNumber), so that the owning thread can
 * recognise and drop a ring left over from an earlier start (ApplicationThread::start_timer).
 */
class TimerHandler : public EventHandler {
  public:
    ~TimerHandler() override;

    /**
     * @brief Makes the timer's descriptor, unarmed.
     * @param [in] timer   The timer: whose it is, its number, and whether it is one-off or recurring.
     * @param [in] reactor The reactor that waits for the descriptor.
     * @param [in,out] waiting_ring_arming_number Where the owning thread keeps the arming number of a ring of this timer
     *                 waiting in its queue. Written here when a ring is sent, and read to send nothing while a ring of
     *                 the current start waits. Null only for the reactor's own housekeeping timer.
     *
     * Throws PubSubItcException if the descriptor cannot be made, or if the owning thread is not registered with the
     * reactor, and PreconditionAssertion if @p waiting_ring_arming_number is null for a timer that belongs to a thread.
     */
    TimerHandler(const Timer& timer, Reactor& reactor, WaitingRingArmingNumber* waiting_ring_arming_number);

    TimerHandler(const TimerHandler& other) = delete;
    TimerHandler& operator=(const TimerHandler& other) = delete;

    /**
     * @brief Arms the descriptor to ring after @p interval, and for a recurring timer every @p interval after that,
     *        replacing whatever it was armed for.
     * @param [in] interval    How long until the timer rings. A one-off timer of no interval rings at once.
     * @param [in] arming_number The number the owning thread gave this start, put on every ring from now on.
     *
     * One system call, timerfd_settime. A ring of the earlier arming that the reactor has not yet read is lost, and one
     * already sent to the thread carries the earlier count. Throws PubSubItcException if the system call fails.
     */
    void arm(std::chrono::microseconds interval, TimerArmingNumber arming_number);

    /**
     * @brief Disarms the descriptor, so that it does not ring until it is armed again.
     *
     * One system call, timerfd_settime. Throws PubSubItcException if it fails.
     */
    void disarm();

    /**
     * @brief Reads the descriptor's rings, and sends the owning thread one timer event for them, unless a ring of the
     *        current start is already waiting in its queue (docs/framework/one_timer_ring_waiting.md).
     * @param [in] events The event types that occurred (e.g., EPOLLIN).
     * @return True if the handler successfully processed the event, false otherwise.
     */
    [[nodiscard]] bool handle_event(uint32_t events) override;

    [[nodiscard]] int get_fd() const override {
        return fd_;
    }

    [[nodiscard]] const Timer& get_timer() const {
        return timer_;
    }

  private:
    // Sets the descriptor's timerfd settings, throwing PubSubItcException if the system call fails.
    void set_time(const itimerspec& spec);

    int fd_{-1};
    Timer timer_;
    Reactor& reactor_;
    ApplicationThread* owner_thread_{nullptr}; // lock-free pointer to owner thread
    // The arming number the descriptor was last armed with, put on each ring.
    TimerArmingNumber arming_number_{};
    // Owned by the owning thread, which outlives this handler; null for the reactor's housekeeping timer.
    WaitingRingArmingNumber* waiting_ring_arming_number_{nullptr};
};

} // namespaces

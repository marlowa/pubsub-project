// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <cstdint>
#include <ctime>

#include <unistd.h> // for close

#ifdef CLANG_TIDY
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#endif

#include <sys/timerfd.h>

#include <chrono>
#include <utility>

#include <pubsub_itc_fw/EventMessage.hpp>
#include <pubsub_itc_fw/LoggingMacros.hpp>
#include <pubsub_itc_fw/PubSubItcException.hpp>
#include <pubsub_itc_fw/Reactor.hpp>
#include <pubsub_itc_fw/ReactorControlCommand.hpp>
#include <pubsub_itc_fw/ThreadID.hpp>
#include <pubsub_itc_fw/ThreadLifecycleState.hpp>
#include <pubsub_itc_fw/Timer.hpp>
#include <pubsub_itc_fw/TimerHandler.hpp>
#include <pubsub_itc_fw/TimerType.hpp>

namespace pubsub_itc_fw {

TimerHandler::~TimerHandler() {
    if (fd_ != -1) {
        ::close(fd_);
    }
}

TimerHandler::TimerHandler(const Timer& timer, Reactor& reactor) : timer_(timer), reactor_(reactor), owner_thread_(nullptr) {
    // NOLINTNEXTLINE(cppcoreguidelines-prefer-member-initializer)
    fd_ = ::timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK | TFD_CLOEXEC);
    if (fd_ == -1) {
        PUBSUB_LOG_STR(reactor_.get_logger(), FwLogLevel::Error, "TimerHandler ctor: timerfd_create failed");
        throw PubSubItcException("timerfd_create failed");
    }

    // Resolve the owner ApplicationThread* from the reactor's fast-path map
    const ThreadID owner_id = timer_.get_owner_thread_id();

    // Special case: reactor backstop timer (owner thread ID == 0)
    if (owner_id.get_value() == 0) {
        PUBSUB_LOG(reactor_.get_logger(), FwLogLevel::Info, "TimerHandler ctor: created backstop timerfd {} for timer id {}", fd_,
                   timer_.get_timer_id().get_value());
    } else {
        owner_thread_ = reactor_.get_fast_path_thread(owner_id);
        if (owner_thread_ == nullptr) {
            PUBSUB_LOG(reactor_.get_logger(), FwLogLevel::Error,
                       "TimerHandler ctor: owner thread {} not found in fast-path map "
                       "for timer id {}",
                       owner_id.get_value(), timer_.get_timer_id().get_value());
            // This should never happen unless construction order is wrong
            throw PubSubItcException("TimerHandler: owner thread not found");
        }
    }

    // Convert microseconds -> nanoseconds for timerfd
    auto ns = std::chrono::duration_cast<std::chrono::nanoseconds>(timer.get_interval());

    itimerspec spec{};
    spec.it_value.tv_sec = ns.count() / 1'000'000'000;
    spec.it_value.tv_nsec = ns.count() % 1'000'000'000;
    // A timerfd given a time of zero is disarmed, and never fires. A one-off timer asked for with no interval, or with
    // one shorter than a nanosecond, is a timer that is already due, so it fires at once instead.
    if (spec.it_value.tv_sec == 0 && spec.it_value.tv_nsec == 0 && timer.get_type() != TimerType(TimerType::Recurring)) {
        spec.it_value.tv_nsec = 1;
    }

    if (timer.get_type() == TimerType(TimerType::Recurring)) {
        spec.it_interval = spec.it_value;
    }

    if (::timerfd_settime(fd_, 0, &spec, nullptr) == -1) {
        ::close(fd_);
        fd_ = -1;
        throw PubSubItcException("timerfd_settime failed");
    }
}

bool TimerHandler::handle_event(uint32_t events) {
    // 1. Must be a read event
    if ((events & EPOLLIN) == 0) {
        PUBSUB_LOG_STR(reactor_.get_logger(), FwLogLevel::Error, "handle_event not a read event");
        return false;
    }

    // 2. Drain the timerfd once (non-blocking)
    uint64_t expirations = 0;
    const ssize_t s = ::read(fd_, &expirations, sizeof(expirations));

    if (s != sizeof(expirations)) {
        // Nothing to read (EAGAIN) or interrupted -- treat as consumed
        PUBSUB_LOG(reactor_.get_logger(), FwLogLevel::Info, "handle_event nothing to read (s={}, errno={})", s, errno);
        return true;
    }

    // A single-shot timer is spent the moment it fires. timerfd_settime left
    // it_interval zero, so the descriptor is now disarmed and can never become
    // readable again -- but nothing was releasing it, and it stayed in the epoll
    // set, in handlers_, and in both timer registries for the life of the process.
    // An application that re-arms a single-shot from its own callback therefore
    // leaked one descriptor per arming until it hit RLIMIT_NOFILE and died.
    //
    // Reap it through the ordinary control-command path rather than here. The
    // commands are drained by this same reactor thread later in the loop, so the
    // cancel cannot run until handle_event has returned; cancelling inline would
    // destroy the handler whose method is still on the stack. A cancel the
    // application has already issued for this id is harmless: cancel_timer_fd
    // returns early for an id it no longer holds.
    if (timer_.get_type() == TimerType(TimerType::SingleShot)) {
        ReactorControlCommand reap_command(ReactorControlCommand::CommandTag::CancelTimer);
        reap_command.owner_thread_id_ = timer_.get_owner_thread_id();
        reap_command.timer_id_ = timer_.get_timer_id();
        reactor_.enqueue_control_command(reap_command);
    }

    // 3. Reactor-owned housekeeping timer (owner thread ID == 0)
    if (timer_.get_owner_thread_id().get_value() == 0) {
        reactor_.on_housekeeping_tick();
        return true;
    }

    if (!reactor_.is_running()) {
        PUBSUB_LOG(reactor_.get_logger(), FwLogLevel::Info,
                   "TimerHandler::handle_event: reactor is no longer running; dropping {} pending expirations for timer id {}", expirations,
                   timer_.get_timer_id().get_value());
        return true;
    }

    // 4. Application-owned timer
    const ThreadID owner = timer_.get_owner_thread_id();
    auto state = reactor_.get_thread_state(owner);

    // ---- RACE-AVOIDANCE GUARD ----
    // If the owner thread is shutting down or not operational,
    // we drop all pending expirations at once.
    if (state != ThreadLifecycleState::Operational) {
        PUBSUB_LOG(reactor_.get_logger(), FwLogLevel::Warning,
                   "TimerHandler: dropping {} pending expirations for timer id {} "
                   "because owner thread {} is in state {}",
                   expirations, timer_.get_timer_id().get_value(), owner.get_value(), ThreadLifecycleState::to_string(state));
        return true;
    }
    // ---- END RACE-AVOIDANCE GUARD ----

    // 5. Deliver one event, coalescing multiple expirations (only when Operational)
    if (expirations == 1) {
        PUBSUB_LOG(reactor_.get_logger(), FwLogLevel::Debug, "handle_event single expiration event, sending single timer event for timer id {}",
                   timer_.get_timer_id().get_value());
    } else {
        PUBSUB_LOG(reactor_.get_logger(), FwLogLevel::Debug, "handle_event coalescing {} expiration events into single timer event for timer id {}",
                   expirations, timer_.get_timer_id().get_value());
    }

    auto message = EventMessage::create_timer_event(timer_.get_timer_id());
    reactor_.route_message(owner, std::move(message));

    return true;
}

} // namespaces

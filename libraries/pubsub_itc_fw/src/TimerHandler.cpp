// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <cerrno>
#include <cstdint>
#include <ctime>

#include <time.h> // NOLINT(hicpp-deprecated-headers,modernize-deprecated-headers) -- for POSIX's CLOCK_MONOTONIC and itimerspec, which <ctime> does not declare
#include <unistd.h> // for close

#ifdef CLANG_TIDY
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#endif

#include <sys/timerfd.h>

#include <atomic>
#include <chrono>
#include <utility>

#include <fmt/format.h>

#include <pubsub_itc_fw/EventMessage.hpp>
#include <pubsub_itc_fw/FwLogLevel.hpp>
#include <pubsub_itc_fw/LoggingMacros.hpp>
#include <pubsub_itc_fw/PreconditionAssertion.hpp>
#include <pubsub_itc_fw/PubSubItcException.hpp>
#include <pubsub_itc_fw/Reactor.hpp>
#include <pubsub_itc_fw/ThreadID.hpp>
#include <pubsub_itc_fw/ThreadLifecycleState.hpp>
#include <pubsub_itc_fw/Timer.hpp>
#include <pubsub_itc_fw/TimerArmingNumber.hpp>
#include <pubsub_itc_fw/TimerHandler.hpp>
#include <pubsub_itc_fw/TimerType.hpp>

namespace pubsub_itc_fw {

TimerHandler::~TimerHandler() {
    if (fd_ != -1) {
        ::close(fd_);
    }
}

TimerHandler::TimerHandler(const Timer& timer, Reactor& reactor, WaitingRingArmingNumber* waiting_ring_arming_number)
    : timer_(timer), reactor_(reactor), waiting_ring_arming_number_(waiting_ring_arming_number) {
    if (waiting_ring_arming_number_ == nullptr && timer_.get_owner_thread_id().get_value() != 0) {
        throw PreconditionAssertion(fmt::format("TimerHandler: timer id {} of thread {} was given nowhere to note a waiting ring",
                                                timer_.get_timer_id().get_value(), timer_.get_owner_thread_id().get_value()),
                                    __FILE__, __LINE__);
    }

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
            // This should never happen unless construction order is wrong. The destructor does not run for an object
            // whose constructor throws, so the descriptor is closed here.
            ::close(fd_);
            fd_ = -1;
            throw PubSubItcException("TimerHandler: owner thread not found");
        }
    }
}

void TimerHandler::arm(std::chrono::microseconds interval, TimerArmingNumber arming_number) {
    const auto ns = std::chrono::duration_cast<std::chrono::nanoseconds>(interval);

    itimerspec spec{};
    spec.it_value.tv_sec = ns.count() / 1'000'000'000;
    spec.it_value.tv_nsec = ns.count() % 1'000'000'000;
    // A timerfd given a time of zero is disarmed, and never fires. A one-off timer asked for with no interval, or with
    // one shorter than a nanosecond, is a timer that is already due, so it fires at once instead.
    if (spec.it_value.tv_sec == 0 && spec.it_value.tv_nsec == 0 && timer_.get_type() != TimerType(TimerType::Recurring)) {
        spec.it_value.tv_nsec = 1;
    }
    if (timer_.get_type() == TimerType(TimerType::Recurring)) {
        spec.it_interval = spec.it_value;
    }
    arming_number_ = arming_number;
    set_time(spec);
}

void TimerHandler::disarm() {
    const itimerspec spec{};
    set_time(spec);
}

void TimerHandler::set_time(const itimerspec& spec) {
    if (::timerfd_settime(fd_, 0, &spec, nullptr) == -1) {
        throw PubSubItcException(fmt::format("timerfd_settime failed for timer id {}, errno {}", timer_.get_timer_id().get_value(), errno));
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
        // Nothing to read. Expected when the timer was started again or stopped after epoll reported it ready and before
        // it was read here: arming or disarming the descriptor clears the rings it had counted.
        PUBSUB_LOG(reactor_.get_logger(), FwLogLevel::Debug, "handle_event nothing to read (s={}, errno={})", s, errno);
        return true;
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

    // 5. Send nothing while a ring of this start is waiting in the thread's queue: the handler that ring leads to has not
    // started, so it runs after these expirations too. Only the owning thread changes the number between this read and
    // the store below, and only to zero, when it takes the waiting ring.
    if (waiting_ring_arming_number_->load(std::memory_order_acquire) == arming_number_.get_value()) {
        PUBSUB_LOG(reactor_.get_logger(), FwLogLevel::Debug, "handle_event: a ring of timer id {} is waiting already, so {} expirations go with it",
                   timer_.get_timer_id().get_value(), expirations);
        return true;
    }

    // 6. Send one event for all the expirations read. The number is written before the event is queued: written after,
    // the thread could take the event first, find nothing to clear, and every later ring of this start would be held back.
    PUBSUB_LOG(reactor_.get_logger(), FwLogLevel::Debug, "handle_event sending one timer event for {} expirations of timer id {}", expirations,
               timer_.get_timer_id().get_value());
    waiting_ring_arming_number_->store(arming_number_.get_value(), std::memory_order_release);

    auto message = EventMessage::create_timer_event(timer_.get_timer_id(), arming_number_);
    reactor_.route_message(owner, std::move(message));

    return true;
}

} // namespaces

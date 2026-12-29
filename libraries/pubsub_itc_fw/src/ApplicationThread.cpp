// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <exception>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <pthread.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <unistd.h>

#include <fmt/format.h>

#include <pubsub_itc_fw/FwLogLevel.hpp>
#include <pubsub_itc_fw/MessagesWaitingLimit.hpp>
#include <pubsub_itc_fw/PduHeader.hpp>
#include <pubsub_itc_fw/SendLatencyClass.hpp>
#include <pubsub_itc_fw/ServiceID.hpp>
#include <pubsub_itc_fw/SlabHandle.hpp>
#include <pubsub_itc_fw/TimerArmingNumber.hpp>

#include <pubsub_itc_fw/AllocatorConfiguration.hpp>
#include <pubsub_itc_fw/ApplicationThread.hpp>
#include <pubsub_itc_fw/ApplicationThreadConfiguration.hpp>
#include <pubsub_itc_fw/BackoffWithYield.hpp>
#include <pubsub_itc_fw/ConnectionID.hpp>
#include <pubsub_itc_fw/EventMessage.hpp>
#include <pubsub_itc_fw/EventType.hpp>
#include <pubsub_itc_fw/HighResolutionClock.hpp>
#include <pubsub_itc_fw/LockFreeMessageQueue.hpp>
#include <pubsub_itc_fw/LoggingMacros.hpp>
#include <pubsub_itc_fw/PreconditionAssertion.hpp>
#include <pubsub_itc_fw/PubSubItcException.hpp>
#include <pubsub_itc_fw/QueueConfiguration.hpp>
#include <pubsub_itc_fw/QuillLogger.hpp>
#include <pubsub_itc_fw/Reactor.hpp>
#include <pubsub_itc_fw/ReactorControlCommand.hpp>
#include <pubsub_itc_fw/ThreadID.hpp>
#include <pubsub_itc_fw/ThreadLifecycleState.hpp>
#include <pubsub_itc_fw/TimerID.hpp>
#include <pubsub_itc_fw/TimerType.hpp>

namespace pubsub_itc_fw {

ApplicationThread::~ApplicationThread() {
    // The Reactor's finalize_threads_after_shutdown() is responsible for joining
    // all threads before their shared_ptrs are released. If this destructor is
    // reached with a joinable thread, it means either:
    //   (a) finalize_threads_after_shutdown() was not called -- a programming error, or
    //   (b) the thread refused to join within the shutdown timeout -- an unrecoverable
    //       condition. Detaching is not safe because the thread is still running and
    //       still holds a reference to this object. std::terminate() is the only
    //       honest response.
    // In case (b) the Reactor has already logged that the thread did not stop. The
    // message here goes to standard error, not to the logger: a destructor must not use
    // the logger, which may already have been destroyed, but the standard streams are
    // never destroyed while the program runs. A program started by devenv.py has its
    // standard error written to its output file in the run directory.
    if (thread_ != nullptr && thread_->joinable()) {
        fmt::print(stderr,
                   "ApplicationThread {} destroyed while its thread is still joinable. "
                   "This indicates finalize_threads_after_shutdown() was not called "
                   "or the thread refused to stop. Terminating.\n",
                   thread_name_);
        std::terminate();
    }

    // Note: We do not tell the reactor to deregister the thread.
    // The reactor owns the threads.
    if (notify_fd_ != -1) {
        ::close(notify_fd_);
        notify_fd_ = -1;
    }
}

ApplicationThread::ApplicationThread(ConstructorToken /*token*/, QuillLogger& logger, Reactor& reactor, std::string thread_name, ThreadID thread_id,
                                     const QueueConfiguration& queue_config, const AllocatorConfiguration& allocator_config,
                                     const ApplicationThreadConfiguration& thread_config)
    : logger_(logger)
    , reactor_(reactor)
    , outbound_allocator_(thread_config.outbound_slab_size)
    , spin_before_block_ns_(std::chrono::duration_cast<std::chrono::nanoseconds>(thread_config.spin_before_block).count())
    , stays_on_background_cores_(thread_config.stays_on_background_cores)
    , decode_arena_buffer_()
    , thread_name_(std::move(thread_name))
    , thread_id_(thread_id)
    , thread_(nullptr) {
    if (spin_before_block_ns_ < 0) {
        throw PreconditionAssertion(fmt::format("ApplicationThread {}: spin_before_block must not be negative", thread_name_), __FILE__, __LINE__);
    }
    if (thread_id.get_value() == 0) {
        throw PreconditionAssertion("ThreadID of zero is reserved for the reactor", __FILE__, __LINE__);
    }

    // Each buffer a message passes through must hold the largest message, or the first such message would stop the
    // process or fail to decode in the middle of the day. Refused here, when the process starts, rather than found then.
    largest_message_bytes_ = reactor_.largest_message_bytes();
    if (thread_config.outbound_slab_size < sizeof(PduHeader) + largest_message_bytes_) {
        throw PreconditionAssertion(fmt::format("ApplicationThread {}: outbound_slab_size of {} bytes cannot hold a frame of the PDU header and a "
                                                "message of largest_message_bytes, {} bytes",
                                                thread_name_, thread_config.outbound_slab_size, largest_message_bytes_),
                                    __FILE__, __LINE__);
    }
    if (thread_config.inbound_decode_arena_size < largest_message_bytes_) {
        throw PreconditionAssertion(fmt::format("ApplicationThread {}: inbound_decode_arena_size of {} bytes is smaller than largest_message_bytes, {} bytes",
                                                thread_name_, thread_config.inbound_decode_arena_size, largest_message_bytes_),
                                    __FILE__, __LINE__);
    }

    // Registered here rather than in the initialiser list because the handle is a value: it
    // default-constructs unbound, so there is nothing to initialise until the scope is known
    // to be non-empty. An unnamed thread records nothing, which is what keeps two threads in
    // one process from composing the same key. The application and component tokens are not
    // supplied here at all -- the endpoint takes them from configuration, so framework code
    // cannot name the wrong component.
    if (!thread_config.metrics_scope.empty()) {
        framework_pdu_counter_ = reactor_.metrics().register_counter(thread_config.metrics_scope.c_str(), "framework_pdu_messages_total",
                                                                     "Framework PDU messages delivered to an application thread");

        // Bounds are set here rather than in each component's TOML because this measures the
        // framework's own hand-off, which costs the same order of magnitude whatever the
        // application above it does. They span from a hundred nanoseconds -- below any
        // plausible queue push -- to five seconds, so a thread that is merely busy and a
        // thread that has stalled for most of a second both land somewhere readable rather
        // than both landing in the overflow bucket.
        const std::vector<double> itc_queue_latency_buckets = {
            100.0,     250.0,     500.0,     1000.0,     2500.0,     5000.0,      10000.0,     25000.0,     50000.0,      100000.0,     250000.0,     500000.0,
            1000000.0, 2500000.0, 5000000.0, 10000000.0, 50000000.0, 100000000.0, 250000000.0, 500000000.0, 1000000000.0, 2500000000.0, 5000000000.0,
        };
        itc_queue_latency_histogram_ =
            reactor_.metrics().register_histogram(thread_config.metrics_scope.c_str(), "itc_queue_latency_nanoseconds",
                                                  "Nanoseconds a message spent between being enqueued and being dispatched", itc_queue_latency_buckets);
        itc_queue_latency_unstamped_counter_ =
            reactor_.metrics().register_counter(thread_config.metrics_scope.c_str(), "itc_queue_latency_unstamped_total",
                                                "Messages dispatched with no enqueue stamp, so excluded from itc_queue_latency_nanoseconds");

        // How deep the queue was, recorded for the same messages the latency histogram
        // records, so that the pair answers a question neither answers alone: a message that
        // waited a long time behind nothing was waiting for this thread to be scheduled,
        // and one that waited a long time behind a hundred others was waiting its turn.
        // Those two call for opposite remedies and are indistinguishable from the latency
        // alone.
        //
        // Counts rather than durations, so the bounds are small integers and are set here
        // for the same reason the latency bounds are: this is the framework's own hand-off,
        // and its shape does not depend on the application above it. The top bound is above
        // the default high watermark of 64, so a queue past the point where the watermark
        // handler fires still lands somewhere readable rather than in the overflow bucket.
        const std::vector<double> itc_queue_depth_buckets = {
            0.0, 1.0, 2.0, 4.0, 8.0, 16.0, 32.0, 64.0, 128.0, 256.0, 1024.0,
        };
        itc_queue_depth_histogram_ =
            reactor_.metrics().register_histogram(thread_config.metrics_scope.c_str(), "itc_queue_depth",
                                                  "Messages still waiting on the queue when one was taken off for dispatch", itc_queue_depth_buckets);
        itc_queue_pools_added_gauge_ = reactor_.metrics().register_gauge(
            thread_config.metrics_scope.c_str(), "itc_queue_pools_added",
            "Pools added to the thread's queue since start, beyond those it started with; above zero means the queue was sized too small");
    }

    // resize(), not reserve(): the buffer is a fixed scratch arena addressed via
    // data()+size(), so size() must report the usable length. With reserve() the
    // capacity is set but size() stays 0, and a BumpAllocator built from
    // data()+size() lands in measuring mode -- it can allocate nothing, so decoding
    // any message that populates a list<>/optional field fails. (The integration
    // tests happened to build their arenas from capacity() and so never caught this.)
    decode_arena_buffer_.resize(thread_config.inbound_decode_arena_size);
    message_queue_ = std::make_unique<LockFreeMessageQueue<EventMessage>>(queue_config, allocator_config);

    notify_fd_ = ::eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    if (notify_fd_ == -1) {
        throw PubSubItcException(fmt::format("ApplicationThread {}: eventfd creation failed", thread_name_));
    }

    set_lifecycle_state(ThreadLifecycleState::Created);
}

const std::string& ApplicationThread::get_thread_name() const {
    return thread_name_;
}

void ApplicationThread::start() {
    if (thread_ != nullptr) {
        throw PreconditionAssertion(fmt::format("Thread {} has already been started.", thread_name_), __FILE__, __LINE__);
    }

    thread_ = std::make_unique<ThreadWithJoinTimeout>();
    thread_->start([this]() { run(); });

    // Wait for the thread to enter its run loop, for a bounded time. Normally it takes microseconds. The
    // bound is a time, not a number of waits: how long a wait lasts depends on the build and on how busy
    // the machine is, so a count of them gave a different limit in each, and ran out on a slow build.
    BackoffWithYield backoff;
    const auto deadline = std::chrono::steady_clock::now() + thread_start_timeout;
    while (get_lifecycle_state().as_tag() < ThreadLifecycleState::Started) {
        if (std::chrono::steady_clock::now() > deadline) {
            throw PubSubItcException(fmt::format("Thread {} failed to reach Started state within {} seconds (startup timeout)", thread_name_,
                                                 std::chrono::duration_cast<std::chrono::seconds>(thread_start_timeout).count()));
        }
        backoff.pause();
    }
}

[[nodiscard]] bool ApplicationThread::join_with_timeout(std::chrono::milliseconds timeout) const {
    if (thread_ == nullptr) {
        return false;
    }
    return thread_->join_with_timeout(timeout);
}

pthread_t ApplicationThread::get_pthread_id() const {
    if (thread_ == nullptr) {
        throw PreconditionAssertion("ApplicationThread::get_pthread_id called before start()", __FILE__, __LINE__);
    }
    return thread_->get_pthread_id();
}

void ApplicationThread::register_extra_thread(pthread_t id, std::string name) {
    extra_threads_.push_back({id, std::move(name)});
}

void ApplicationThread::pause() {
    is_paused_.store(true, std::memory_order_relaxed);
}

void ApplicationThread::resume() {
    is_paused_.store(false, std::memory_order_relaxed);
}

void ApplicationThread::enqueue(EventMessage message) {
    // Stamped as late as possible, so what the histogram measures is the hand-off rather
    // than the caller's work building the message. Reactor::route_message funnels every
    // cross-thread post through here, which is what makes one stamp site sufficient.
    message.set_enqueued_ns(HighResolutionClock::now().time_since_epoch().count());
    message_queue_->enqueue(std::move(message));
    constexpr uint64_t one = 1;
    if (::write(notify_fd_, &one, sizeof(one)) == -1 && errno != EAGAIN) {
        PUBSUB_LOG(logger_, FwLogLevel::Warning, "Thread {}: notify_fd_ write failed errno {}", thread_name_, errno);
    }
}

void ApplicationThread::post_message(ThreadID target_thread_id, EventMessage message) const {
    if (target_thread_id == thread_id_) {
        // The one path that does not go through enqueue() above, so it stamps for itself.
        // Missing this is how two thirds of a distribution ends up in the overflow bucket.
        message.set_enqueued_ns(HighResolutionClock::now().time_since_epoch().count());
        message_queue_->enqueue(std::move(message));
        constexpr uint64_t one = 1;
        if (::write(notify_fd_, &one, sizeof(one)) == -1 && errno != EAGAIN) {
            PUBSUB_LOG(logger_, FwLogLevel::Warning, "Thread {}: notify_fd_ write failed errno {}", thread_name_, errno);
        }
        return;
    }

    reactor_.route_message(target_thread_id, std::move(message));
}

TimerID ApplicationThread::create_timer(TimerType type) {
    return create_timer_that_runs(type, WhenATimerRuns::WhenItsRingIsTaken);
}

TimerID ApplicationThread::create_recurring_timer_checked_between_messages() {
    return create_timer_that_runs(TimerType(TimerType::Recurring), WhenATimerRuns::AlsoCheckedBetweenMessages);
}

TimerID ApplicationThread::create_timer_that_runs(TimerType type, WhenATimerRuns when) {
    assert_called_from_owner();
    if (get_lifecycle_state().as_tag() >= ThreadLifecycleState::Operational) {
        throw PreconditionAssertion(fmt::format("ApplicationThread {}: a timer is created while the thread initialises, in on_initial_event or "
                                                "on_app_ready_event, not once it is operational: creating one takes the reactor's time with "
                                                "system calls and allocation on the path every order takes",
                                                thread_name_),
                                    __FILE__, __LINE__);
    }
    const int thread = thread_id_.get_value();
    if (thread < 0 || thread > highest_thread_id_with_timers) {
        throw PreconditionAssertion(fmt::format("ApplicationThread {}: thread id {} has no block of timer numbers; the highest that has is {}", thread_name_,
                                                thread, highest_thread_id_with_timers),
                                    __FILE__, __LINE__);
    }
    if (created_timers_.size() >= static_cast<size_t>(timers_in_a_block - 1)) {
        throw PreconditionAssertion(fmt::format("ApplicationThread {}: has created {} timers, the most one thread may", thread_name_, created_timers_.size()),
                                    __FILE__, __LINE__);
    }
    const TimerID id(thread * timers_in_a_block + 1 + static_cast<int>(created_timers_.size()));
    CreatedTimer timer;
    timer.type = type;
    timer.when = when;
    WaitingRingArmingNumber* const waiting_ring_arming_number = timer.waiting_ring_arming_number.get();
    created_timers_.push_back(std::move(timer));
    if (when == WhenATimerRuns::AlsoCheckedBetweenMessages) {
        timers_checked_between_messages_.push_back(created_timers_.size() - 1);
    }

    ReactorControlCommand command(ReactorControlCommand::CommandTag::CreateTimer);
    command.owner_thread_id_ = thread_id_;
    command.timer_id_ = id;
    command.timer_type_ = type;
    command.waiting_ring_arming_number_ = waiting_ring_arming_number;
    reactor_.enqueue_control_command(command);
    return id;
}

ApplicationThread::CreatedTimer& ApplicationThread::created_timer(TimerID id, const char* asked_by) {
    const int64_t index = static_cast<int64_t>(id.get_value()) - static_cast<int64_t>(thread_id_.get_value()) * timers_in_a_block - 1;
    if (index < 0 || index >= static_cast<int64_t>(created_timers_.size())) {
        throw PreconditionAssertion(
            fmt::format("ApplicationThread {}: {} was given timer id {}, which this thread did not create", thread_name_, asked_by, id.get_value()), __FILE__,
            __LINE__);
    }
    return created_timers_[static_cast<size_t>(index)];
}

void ApplicationThread::start_timer(TimerID id, std::chrono::microseconds interval) {
    assert_called_from_owner();
    CreatedTimer& timer = created_timer(id, "start_timer");
    if (timer.type == TimerType(TimerType::Recurring) && interval <= std::chrono::microseconds::zero()) {
        throw PreconditionAssertion(
            fmt::format("ApplicationThread {}: a recurring timer needs an interval greater than zero, or it would never fire", thread_name_), __FILE__,
            __LINE__);
    }
    timer.arming_number = next_arming_number(timer.arming_number);
    timer.running = true;
    if (timer.when == WhenATimerRuns::AlsoCheckedBetweenMessages) {
        timer.interval_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(interval).count();
        timer.last_ran_ns = HighResolutionClock::now().time_since_epoch().count();
    }

    ReactorControlCommand command(ReactorControlCommand::CommandTag::StartTimer);
    command.owner_thread_id_ = thread_id_;
    command.timer_id_ = id;
    command.interval_ = interval;
    command.timer_arming_number_ = timer.arming_number;
    reactor_.enqueue_control_command(command);
}

void ApplicationThread::stop_timer(TimerID id) {
    assert_called_from_owner();
    CreatedTimer& timer = created_timer(id, "stop_timer");
    if (!timer.running) {
        return;
    }
    // A ring already in the queue is dropped when it is reached, because the timer is no longer running; the next
    // start moves the arming number on, so that ring is not taken for the new start's.
    timer.running = false;

    ReactorControlCommand command(ReactorControlCommand::CommandTag::StopTimer);
    command.owner_thread_id_ = thread_id_;
    command.timer_id_ = id;
    reactor_.enqueue_control_command(command);
}

bool ApplicationThread::timer_is_running(TimerID id) {
    assert_called_from_owner();
    return created_timer(id, "timer_is_running").running;
}

bool ApplicationThread::run_timers_due_between_messages(int64_t now_ns) {
    bool any_ran = false;
    // created_timers_ does not change once the thread is operational, so a handler that starts or stops a timer leaves
    // these references good.
    for (const size_t index : timers_checked_between_messages_) {
        CreatedTimer& timer = created_timers_[index];
        if (!timer.running || now_ns - timer.last_ran_ns < timer.interval_ns) {
            continue;
        }
        timer.last_ran_ns = now_ns;
        on_timer_id_event(TimerID(thread_id_.get_value() * timers_in_a_block + 1 + static_cast<int>(index)));
        any_ran = true;
    }
    return any_ran;
}

void ApplicationThread::run_queued_timer(TimerID id, TimerArmingNumber arming_number) {
    CreatedTimer& timer = created_timer(id, "a timer's ring");
    // Cleared before anything else, so that it is cleared whether the ring is run or dropped, and before the handler
    // starts, so that a ring the reactor holds back from now on is followed by a run of the handler. Left alone when it
    // holds a later start's number, whose ring is waiting behind this one.
    uint32_t expected = arming_number.get_value();
    timer.waiting_ring_arming_number->compare_exchange_strong(expected, 0U, std::memory_order_acq_rel);
    if (arming_number != timer.arming_number || !timer.running) {
        PUBSUB_LOG(logger_, FwLogLevel::Debug, "Thread {}: dropped a ring of timer id {} from an earlier start", thread_name_, id.get_value());
        return;
    }
    if (timer.type == TimerType(TimerType::SingleShot)) {
        timer.running = false;
    }
    if (timer.when == WhenATimerRuns::AlsoCheckedBetweenMessages) {
        const int64_t now_ns = HighResolutionClock::now().time_since_epoch().count();
        if (now_ns - timer.last_ran_ns < timer.interval_ns / 2) {
            return;
        }
        timer.last_ran_ns = now_ns;
    }
    on_timer_id_event(id);
}

void ApplicationThread::connect_to_service(const std::string& service_name) const {
    assert_called_from_owner();

    // Resolve the name to a ServiceID here so no std::string rides the control
    // queue. An unknown service is a configuration/programming error -- fail fast
    // rather than defer an asynchronous ConnectionFailed for a name that can never
    // resolve.
    const ServiceID service_id = reactor_.resolve_service(service_name);
    if (!service_id.is_valid()) {
        throw PreconditionAssertion("ApplicationThread::connect_to_service: unknown service '" + service_name + "'", __FILE__, __LINE__);
    }

    ReactorControlCommand command(ReactorControlCommand::CommandTag::Connect);
    command.requesting_thread_id_ = thread_id_;
    command.service_id_ = service_id;
    reactor_.enqueue_control_command(command);
}

void ApplicationThread::connect_now(const std::string& service_name) const {
    assert_called_from_owner();

    const ServiceID service_id = reactor_.resolve_service(service_name);
    if (!service_id.is_valid()) {
        throw PreconditionAssertion("ApplicationThread::connect_now: unknown service '" + service_name + "'", __FILE__, __LINE__);
    }

    ReactorControlCommand command(ReactorControlCommand::CommandTag::ConnectNow);
    command.service_id_ = service_id;
    reactor_.enqueue_control_command(command);
}

void ApplicationThread::close_and_reconnect(const ConnectionID& connection_id) const {
    assert_called_from_owner();

    ReactorControlCommand command(ReactorControlCommand::CommandTag::CloseAndReconnect);
    command.connection_id_ = connection_id;
    reactor_.enqueue_control_command(command);
}

void ApplicationThread::commit_raw_bytes(const ConnectionID& connection_id, int64_t bytes_consumed) {
    if (active_connection_ids_.find(connection_id) == active_connection_ids_.end()) {
        throw PreconditionAssertion(fmt::format("ApplicationThread::commit_raw_bytes: ConnectionID {} "
                                                "does not belong to this thread",
                                                connection_id.get_value()),
                                    __FILE__, __LINE__);
    }
    ReactorControlCommand command(ReactorControlCommand::CommandTag::CommitRawBytes);
    command.connection_id_ = connection_id;
    command.bytes_consumed_ = bytes_consumed;
    reactor_.enqueue_control_command(command);
}

void ApplicationThread::deliver_raw_bytes_again(const ConnectionID& connection_id) {
    if (active_connection_ids_.find(connection_id) == active_connection_ids_.end()) {
        throw PreconditionAssertion(
            fmt::format("ApplicationThread::deliver_raw_bytes_again: ConnectionID {} does not belong to this thread", connection_id.get_value()), __FILE__,
            __LINE__);
    }
    ReactorControlCommand command(ReactorControlCommand::CommandTag::DeliverRawBytesAgain);
    command.connection_id_ = connection_id;
    reactor_.enqueue_control_command(command);
}

void ApplicationThread::pause_reading(const ConnectionID& connection_id) {
    if (active_connection_ids_.find(connection_id) == active_connection_ids_.end()) {
        throw PreconditionAssertion(fmt::format("ApplicationThread::pause_reading: ConnectionID {} does not belong to this thread", connection_id.get_value()),
                                    __FILE__, __LINE__);
    }
    ReactorControlCommand command(ReactorControlCommand::CommandTag::PauseReading);
    command.connection_id_ = connection_id;
    reactor_.enqueue_control_command(command);
}

void ApplicationThread::resume_reading(const ConnectionID& connection_id) {
    if (active_connection_ids_.find(connection_id) == active_connection_ids_.end()) {
        throw PreconditionAssertion(fmt::format("ApplicationThread::resume_reading: ConnectionID {} does not belong to this thread", connection_id.get_value()),
                                    __FILE__, __LINE__);
    }
    ReactorControlCommand command(ReactorControlCommand::CommandTag::ResumeReading);
    command.connection_id_ = connection_id;
    reactor_.enqueue_control_command(command);
}

void ApplicationThread::limit_messages_waiting(const ConnectionID& connection_id, int64_t limit) {
    if (active_connection_ids_.find(connection_id) == active_connection_ids_.end()) {
        throw PreconditionAssertion(
            fmt::format("ApplicationThread::limit_messages_waiting: ConnectionID {} does not belong to this thread", connection_id.get_value()), __FILE__,
            __LINE__);
    }
    for (const auto& entry : messages_waiting_limits_) {
        if (entry.first == connection_id) {
            throw PreconditionAssertion(fmt::format("ApplicationThread::limit_messages_waiting: ConnectionID {} is already limited", connection_id.get_value()),
                                        __FILE__, __LINE__);
        }
    }
    auto shared = std::make_shared<MessagesWaitingLimit>(limit);
    messages_waiting_limits_.emplace_back(connection_id, shared);
    ReactorControlCommand command(ReactorControlCommand::CommandTag::LimitMessagesWaiting);
    command.connection_id_ = connection_id;
    command.messages_waiting_limit_ = std::move(shared);
    reactor_.enqueue_control_command(command);
}

int64_t ApplicationThread::messages_waiting(const ConnectionID& connection_id) const {
    for (const auto& entry : messages_waiting_limits_) {
        if (entry.first == connection_id) {
            return entry.second->waiting();
        }
    }
    return -1;
}

void ApplicationThread::message_taken_from(const ConnectionID& connection_id) {
    for (auto& entry : messages_waiting_limits_) {
        if (entry.first == connection_id) {
            if (entry.second->message_taken()) {
                ReactorControlCommand command(ReactorControlCommand::CommandTag::ReadAgainAfterMessagesTaken);
                command.connection_id_ = connection_id;
                reactor_.enqueue_control_command(command);
            }
            return;
        }
    }
}

void ApplicationThread::request_writable_notification(const ConnectionID& connection_id) {
    if (active_connection_ids_.find(connection_id) == active_connection_ids_.end()) {
        throw PreconditionAssertion(fmt::format("ApplicationThread::request_writable_notification: ConnectionID {} "
                                                "does not belong to this thread",
                                                connection_id.get_value()),
                                    __FILE__, __LINE__);
    }
    ReactorControlCommand command(ReactorControlCommand::CommandTag::RequestWritableNotification);
    command.connection_id_ = connection_id;
    reactor_.enqueue_control_command(command);
}

void ApplicationThread::request_writable_notification_for_connection_owned_elsewhere(const ConnectionID& connection_id) {
    ReactorControlCommand command(ReactorControlCommand::CommandTag::RequestWritableNotification);
    command.connection_id_ = connection_id;
    // Names this thread, so that the notification comes here rather than to the connection's owner.
    command.requesting_thread_id_ = thread_id_;
    reactor_.enqueue_control_command(command);
}

bool ApplicationThread::refuse_if_too_large(const char* function_name, std::optional<int16_t> pdu_id, size_t payload_bytes) {
    if (payload_bytes <= largest_message_bytes_) {
        return false;
    }
    ++sends_refused_as_too_large_;
    if (pdu_id.has_value()) {
        PUBSUB_LOG(logger_, FwLogLevel::Error, "ApplicationThread {}: {} refused a message of pdu_id {} of {} bytes, larger than largest_message_bytes, {}",
                   thread_name_, function_name, *pdu_id, payload_bytes, largest_message_bytes_);
    } else {
        PUBSUB_LOG(logger_, FwLogLevel::Error, "ApplicationThread {}: {} refused {} bytes, more than largest_message_bytes, {}", thread_name_, function_name,
                   payload_bytes, largest_message_bytes_);
    }
    return true;
}

bool ApplicationThread::send_raw(const ConnectionID& connection_id, const void* data, uint32_t size) {
    if (active_connection_ids_.find(connection_id) == active_connection_ids_.end()) {
        throw PreconditionAssertion(fmt::format("ApplicationThread::send_raw: ConnectionID {} "
                                                "does not belong to this thread",
                                                connection_id.get_value()),
                                    __FILE__, __LINE__);
    }

    if (data == nullptr) {
        throw PreconditionAssertion("ApplicationThread::send_raw: data must not be nullptr", __FILE__, __LINE__);
    }
    if (size == 0) {
        throw PreconditionAssertion("ApplicationThread::send_raw: size must be greater than zero", __FILE__, __LINE__);
    }
    if (refuse_if_too_large("send_raw", std::nullopt, size)) {
        return false;
    }

    auto [slab_id, chunk] = outbound_allocator_.allocate(size);
    std::memcpy(chunk, data, size);

    ReactorControlCommand command(ReactorControlCommand::CommandTag::SendRaw);
    command.connection_id_ = connection_id;
    command.allocator_ = &outbound_allocator_;
    command.slab_id_ = slab_id;
    command.raw_chunk_ptr_ = chunk;
    command.raw_byte_count_ = size;
    reactor_.enqueue_control_command(command);
    return true;
}

// Note: reason is used in the logging macros, but we have to neutralise those macros for clang-tidy
void ApplicationThread::shutdown([[maybe_unused]] const std::string& reason) {
    auto state = get_lifecycle_state().as_tag();
    if (state >= ThreadLifecycleState::ShuttingDown) {
        // Already shutting down or terminated; ensure queue is shut down and return.
        if (message_queue_ != nullptr) {
            message_queue_->shutdown();
        }
        return;
    }

    set_lifecycle_state(ThreadLifecycleState::ShuttingDown);

    if (message_queue_ != nullptr) {
        message_queue_->shutdown();
    }

    // Wake the thread so it exits epoll_wait promptly instead of waiting for
    // the 1-second safety timeout.
    constexpr uint64_t one = 1;
    if (::write(notify_fd_, &one, sizeof(one)) == -1 && errno != EAGAIN) {
        PUBSUB_LOG(logger_, FwLogLevel::Warning, "Thread {}: notify_fd_ write on shutdown failed errno {}", thread_name_, errno);
    }

    PUBSUB_LOG(logger_, FwLogLevel::Info, "Thread {} received shutdown signal: {}", thread_name_, reason);

    // Joining is the sole responsibility of Reactor::finalize_threads_after_shutdown().
    // ApplicationThread::shutdown() only requests shutdown and makes the queue stop accepting messages.
}

void ApplicationThread::publish_queue_pools_added() {
    if (message_queue_ != nullptr) {
        itc_queue_pools_added_gauge_.set(static_cast<double>(message_queue_->pools_added()));
    }
}

void ApplicationThread::run() {
    try {
        run_internal();
    } catch (const std::exception& ex) {
        PUBSUB_LOG(logger_, FwLogLevel::Error, "{} [{}] terminating due to exception: {}", thread_name_, thread_id_.get_value(), ex.what());
        set_lifecycle_state(ThreadLifecycleState::ShuttingDown);
        // A failure, not a stop that was asked for: run() then returns Reactor::stopped_for_a_failure_status, so that whatever
        // started the component can tell (BUG-0278).
        reactor_.shutdown_for_a_failure(fmt::format("Thread {} [{}] terminated due to exception: {}", thread_name_, thread_id_.get_value(), ex.what()));
        set_lifecycle_state(ThreadLifecycleState::Terminated);
    } catch (...) {
        PUBSUB_LOG(logger_, FwLogLevel::Error, "{} [{}] terminating due to unknown exception", thread_name_, thread_id_.get_value());
        set_lifecycle_state(ThreadLifecycleState::ShuttingDown);
        reactor_.shutdown_for_a_failure(fmt::format("Thread {} [{}] terminated due to unknown exception", thread_name_, thread_id_.get_value()));
        set_lifecycle_state(ThreadLifecycleState::Terminated);
    }
    // Last thing, on every path including both catches, which do not rethrow. Anybody asking
    // whether this thread is still executing is asking about exactly this.
    thread_exited_.store(true, std::memory_order_release);
}

void ApplicationThread::run_internal() {
    const std::string os_name = thread_name_.substr(0, 15);
    pthread_setname_np(pthread_self(), os_name.c_str());

    set_lifecycle_state(ThreadLifecycleState::Started);

    PUBSUB_LOG(logger_, FwLogLevel::Info, "Starting thread {}", thread_name_);

    const int ep = ::epoll_create1(EPOLL_CLOEXEC);
    if (ep == -1) {
        PUBSUB_LOG(logger_, FwLogLevel::Error, "Thread {}: epoll_create1 failed errno {}", thread_name_, errno);
        set_lifecycle_state(ThreadLifecycleState::ShuttingDown);
        return;
    }
    struct epoll_event watch {};
    watch.events = EPOLLIN;
    watch.data.fd = notify_fd_;
    ::epoll_ctl(ep, EPOLL_CTL_ADD, notify_fd_, &watch);

    const bool prioritise = prioritise_data_over_timers();
    // Given its room here and never more, so that setting a timer event aside does not use the heap (principle F5).
    constexpr size_t most_deferred_timers = 64;
    std::vector<EventMessage> deferred_timers;
    deferred_timers.reserve(most_deferred_timers);

    bool keep_running = true;
    const auto process_deferred_timers = [this, &deferred_timers, &keep_running] {
        for (auto& timer_message : deferred_timers) {
            if (!keep_running) {
                break;
            }
            process_message(timer_message);
            if (get_lifecycle_state().as_tag() == ThreadLifecycleState::Terminated) {
                keep_running = false;
            }
        }
        deferred_timers.clear();
    };
    while (keep_running) {
        if (is_paused_.load(std::memory_order_relaxed)) {
            std::this_thread::yield();
            continue;
        }

        if (!is_running()) {
            break;
        }

        if (!reactor_.is_running()) {
            PUBSUB_LOG(logger_, FwLogLevel::Warning, "Thread {} detected Reactor shutdown, exiting", thread_name_);
            break;
        }

        if (message_queue_ == nullptr) {
            PUBSUB_LOG(logger_, FwLogLevel::Error, "Thread {} no longer has message queue, shutting down.", thread_name_);
            break;
        }

        // Drain all available messages before potentially blocking.
        // When prioritise_data_over_timers() is true, Timer events are buffered
        // and processed after all data events in this drain cycle have been handled.
        bool any_processed = false;
        while (keep_running) {
            auto maybe_message = message_queue_->dequeue();
            if (!maybe_message.has_value()) {
                break;
            }
            any_processed = true;
            EventMessage message = std::move(*maybe_message);

            // Read here rather than where the latency is recorded, because here is the moment
            // the number describes: this message has just been taken off, so the count is how
            // many are still waiting behind it. A Timer event that prioritise_data_over_timers()
            // defers is dispatched later in this same drain, by which time the queue has moved
            // on and a reading taken then would describe a different moment.
            //
            // Guarded on the enqueue stamp so this histogram and itc_queue_latency_nanoseconds
            // observe exactly the same messages. Two histograms over two different populations
            // cannot be read against each other, which is the only reason to have this one.
            if (message.enqueued_ns() != 0) {
                itc_queue_depth_histogram_.observe(static_cast<double>(message_queue_->size()));
            }
            if (prioritise && message.type().as_tag() == EventType::Timer) {
                if (deferred_timers.size() == most_deferred_timers) {
                    // No room for another: those set aside are handled now, so that timer events keep their order.
                    process_deferred_timers();
                }
                deferred_timers.push_back(std::move(message));
            } else {
                process_message(message);
                if (get_lifecycle_state().as_tag() == ThreadLifecycleState::Terminated) {
                    keep_running = false;
                }
            }
        }

        // Process deferred Timer events now that the data queue is exhausted.
        process_deferred_timers();

        // Poll the queue briefly before blocking, when configured to. Work arriving inside
        // the window is taken with no system call, no scheduler involvement and no core to
        // wake; work arriving after it costs exactly what it cost before. Nothing is consumed
        // here -- finding the queue non-empty just restarts the outer loop so the ordinary
        // drain path handles the message, including the timer prioritisation above.
        //
        // The producer has already signalled notify_fd_, so the counter is non-zero and a
        // later epoll_wait returns at once. That costs one spurious wakeup and no messages.
#ifndef VALGRIND_BUILD
        if (keep_running && !any_processed && spin_before_block_ns_ > 0 && message_queue_ != nullptr) {
            spins_entered_.fetch_add(1, std::memory_order_relaxed);
            const int64_t spin_deadline_ns = HighResolutionClock::now().time_since_epoch().count() + spin_before_block_ns_;
            // cpu_relax rather than BackoffWithYield, which was tried first and measured no
            // better than blocking. That class yields once its first tier is exhausted, and
            // on a fast core that happens well inside this window; a yield is itself a
            // voluntary context switch, so it simply traded one context switch per message
            // for several. BackoffWithYield remains right for an unbounded wait, where
            // standing aside eventually matters more. This wait is bounded by the deadline.
            while (message_queue_->empty()) {
                if (HighResolutionClock::now().time_since_epoch().count() >= spin_deadline_ns) {
                    break;
                }
                cpu_relax();
            }
            if (!message_queue_->empty()) {
                spins_caught_.fetch_add(1, std::memory_order_relaxed);
                // Consume the producer's notification. It was written when the message was
                // enqueued, and the spin found the message without going near epoll_wait, so
                // without this the counter stays raised and the next wait returns at once on
                // a signal for work already done -- a wasted system call per message, which
                // is most of what the spin was meant to save. Anything enqueued after this
                // read raises the counter again, so no wakeup is lost.
                uint64_t drained = 0;
                if (::read(notify_fd_, &drained, sizeof(drained)) == -1 && errno != EAGAIN) {
                    PUBSUB_LOG(logger_, FwLogLevel::Warning, "Thread {}: notify_fd_ read failed after spin, errno {}", thread_name_, errno);
                }
                continue;
            }
        }
#endif

        if (keep_running && !any_processed) {
            waits_blocked_.fetch_add(1, std::memory_order_relaxed);
            // Queue empty: block until a producer signals notify_fd_.  The 1-second
            // timeout is a safety net for shutdown races; normal wakeup is immediate.
            struct epoll_event fired {};
            const int nfds = ::epoll_wait(ep, &fired, 1, 1000);
            if (nfds > 0) {
                uint64_t count = 0;
                if (::read(notify_fd_, &count, sizeof(count)) == -1 && errno != EAGAIN) {
                    PUBSUB_LOG(logger_, FwLogLevel::Warning, "Thread {}: notify_fd_ read failed errno {}", thread_name_, errno);
                }
            }
        }
    }

    ::close(ep);
    PUBSUB_LOG(logger_, FwLogLevel::Info, "Thread {} is shutting down.", thread_name_);
    set_lifecycle_state(ThreadLifecycleState::ShuttingDown);
}

void ApplicationThread::process_message(EventMessage& message) {
    // First act, before any dispatch work, so the reading is the queue wait and the wakeup
    // and nothing of ours. A message with no stamp is counted, not recorded: treating a zero
    // stamp as a real one would record the time since the monotonic epoch and put the whole
    // family into the overflow bucket.
    if (message.enqueued_ns() != 0) {
        const int64_t queued_ns = HighResolutionClock::now().time_since_epoch().count() - message.enqueued_ns();
        if (queued_ns >= 0) {
            itc_queue_latency_histogram_.observe(static_cast<double>(queued_ns));
        }
    } else {
        itc_queue_latency_unstamped_counter_.increment();
    }

    const EventType type = message.type();
    auto tag = static_cast<EventType::EventTypeTag>(type.as_tag());

    auto state = get_lifecycle_state().as_tag();

    const bool is_reactor_event = (tag == EventType::Initial || tag == EventType::AppReady || tag == EventType::Timer || tag == EventType::Termination);
    const bool is_operational = state == ThreadLifecycleState::Operational;
    const bool is_shutting_down = state == ThreadLifecycleState::ShuttingDown;

    if (!is_operational && !is_reactor_event) {
        if (is_shutting_down) {
            // Connection teardown and other application events can legitimately
            // arrive while the thread is winding down. Drop them silently --
            // the thread is about to exit and the callbacks are not meaningful.
            // A message that carries a heap object (carry()) frees it as it is dropped (BUG-0390).
            PUBSUB_LOG(logger_, FwLogLevel::Debug, "Thread {}: dropping {} event during shutdown (expected during connection teardown)", thread_name_,
                       type.as_string());
            message.free_carried_object();
            return;
        }
        message.free_carried_object();
        throw PreconditionAssertion("Non-reactor event received before thread is fully operational", __FILE__, __LINE__);
    }

    HighResolutionClock::time_point started = HighResolutionClock::now();
    // A timer checked between messages runs here, before the message, once its interval has passed, however many
    // messages are still waiting. Not for a timer's own event, which run_queued_timer deals with.
    if (is_operational && tag != EventType::Timer && !timers_checked_between_messages_.empty() &&
        run_timers_due_between_messages(started.time_since_epoch().count())) {
        // The time the message's own handler starts, so that the timer's handler is not counted as the message's.
        started = HighResolutionClock::now();
    }
    set_time_event_started(started);

    switch (tag) {
        case EventType::Initial: {
            on_initial_event();
            set_lifecycle_state(ThreadLifecycleState::InitialProcessed);
            PUBSUB_LOG(logger_, FwLogLevel::Info, "Thread {}: Initialisation complete", thread_name_);
            break;
        }

        case EventType::AppReady: {
            if (get_lifecycle_state().as_tag() < ThreadLifecycleState::InitialProcessed) {
                throw PreconditionAssertion("Received AppReady event before Initial event was processed", __FILE__, __LINE__);
            }

            on_app_ready_event();

            PUBSUB_LOG(logger_, FwLogLevel::Info, "Thread {}: Received AppReady. Moving to operational state.", thread_name_);
            set_lifecycle_state(ThreadLifecycleState::Operational);
            break;
        }

        case EventType::Termination: {
            on_termination_event(message.reason());
            PUBSUB_LOG(logger_, FwLogLevel::Info, "ApplicationThread {} has received Termination event", thread_name_);
            set_lifecycle_state(ThreadLifecycleState::Terminated);
            break;
        }

        case EventType::InterthreadCommunication: {
            PUBSUB_LOG(logger_, FwLogLevel::Debug, "Thread {}: Received ITC message", thread_name_);
            on_itc_message(message);
            break;
        }

        case EventType::Timer: {
            PUBSUB_LOG(logger_, FwLogLevel::Debug, "Thread {}: Received timer message", thread_name_);
            run_queued_timer(message.timer_id(), message.timer_arming_number());
            break;
        }

        case EventType::RawSocketCommunication: {
            PUBSUB_LOG(logger_, FwLogLevel::Debug, "Thread {}: Received raw socket message", thread_name_);
            on_raw_socket_message(message);
            break;
        }

        case EventType::FrameworkPdu: {
            // The inbound slab chunk that carries the raw PDU payload is owned
            // by the reactor's inbound slab allocator. Ownership is passed to
            // the subclass via on_framework_pdu_message(). The subclass MUST
            // call release_pdu_payload(message) on every code path before the
            // event is dispatched out of scope. This is the manual-release
            // contract.
            //
            // The framework deliberately does NOT auto-release here.
            // Auto-release combined with the subclass's own explicit release would
            // produce a double-free of the slab chunk, which manifests later
            // as a "slab has already been destroyed" exception when the slab's
            // outstanding-allocations counter races into a false zero and the
            // reactor reclaims the slab while live allocations still reference it.
            PUBSUB_LOG(logger_, FwLogLevel::Debug, "Thread {}: Received PDU message", thread_name_);
            framework_pdu_counter_.increment();
            if (message.counted_for_messages_waiting()) {
                message_taken_from(message.connection_id());
            }
            on_framework_pdu_message(message);
            break;
        }

        case EventType::ConnectionEstablished: {
            PUBSUB_LOG(logger_, FwLogLevel::Info, "Thread {}: Received connection established message", thread_name_);
            active_connection_ids_.insert(message.connection_id());
            on_connection_established(message.connection_id());
            break;
        }

        case EventType::ConnectionFailed: {
            PUBSUB_LOG(logger_, FwLogLevel::Info, "Thread {}: Received connected failed message", thread_name_);
            on_connection_failed(message.reason());
            break;
        }

        case EventType::ConnectionLost: {
            PUBSUB_LOG(logger_, FwLogLevel::Info, "Thread {}: Received connection lost message", thread_name_);
            active_connection_ids_.erase(message.connection_id());
            // Every message from the connection came before its loss, so the count is no longer needed here.
            messages_waiting_limits_.erase(std::remove_if(messages_waiting_limits_.begin(), messages_waiting_limits_.end(),
                                                          [&message](const auto& entry) { return entry.first == message.connection_id(); }),
                                           messages_waiting_limits_.end());
            on_connection_lost(message.connection_id(), message.reason());
            break;
        }

        case EventType::ConnectionWritable: {
            on_connection_writable(message.connection_id());
            break;
        }

        case EventType::None:
        default: {
            PUBSUB_LOG(logger_, FwLogLevel::Warning, "Thread {}: Received unknown or None event type: {}", thread_name_, type.as_string());
            break;
        }
    }
    // A stop for the end of day asked for while handling this message goes to the reactor now, after everything the
    // handler asked to be sent has been queued.
    if (end_of_day_stop_reason_.has_value() && !end_of_day_stop_passed_) {
        end_of_day_stop_passed_ = true;
        reactor_.shutdown_for_end_of_day(*end_of_day_stop_reason_);
    }
    set_time_event_finished(HighResolutionClock::now());
}

void ApplicationThread::note_the_day_has_ended() {
    if (!day_has_ended_) {
        day_has_ended_ = true;
        reactor_.note_the_day_has_ended();
    }
}

void ApplicationThread::stop_for_end_of_day(const std::string& reason) {
    note_the_day_has_ended();
    if (!end_of_day_stop_reason_.has_value()) {
        end_of_day_stop_reason_ = reason;
    }
}

void ApplicationThread::on_timer_id_event(TimerID id) {
    // The framework does not track timer identities beyond the id; the id is
    // handed straight to the user-overridable handler, which recognises it by
    // comparing against the ids it retained when scheduling.
    on_timer_event(id);
}

void ApplicationThread::on_connection_established(ConnectionID /*id*/) {}

void ApplicationThread::set_lifecycle_state(ThreadLifecycleState::Tag new_tag) {
    auto old_tag = lifecycle_state_.load(std::memory_order_acquire);

    if (old_tag == new_tag) {
        return;
    }

    PUBSUB_LOG(logger_, FwLogLevel::Info, "Thread {} lifecycle transition {} to {}", thread_name_, ThreadLifecycleState::to_string(old_tag),
               ThreadLifecycleState::to_string(new_tag));

    lifecycle_state_.store(new_tag, std::memory_order_release);
}

void ApplicationThread::enqueue_send_pdu_command(const ConnectionID& connection_id, SlabHandle slab_id, void* chunk, uint32_t payload_bytes,
                                                 SendLatencyClass latency_class) {
    ReactorControlCommand command(ReactorControlCommand::CommandTag::SendPdu);
    command.latency_class_ = latency_class.value();
    command.connection_id_ = connection_id;
    command.allocator_ = &outbound_allocator_;
    command.slab_id_ = slab_id;
    command.pdu_chunk_ptr_ = chunk;
    command.pdu_byte_count_ = payload_bytes;
    reactor_.enqueue_control_command(command);
}

void ApplicationThread::release_pdu_payload(const EventMessage& message) const {
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-const-cast) -- the message only reads its payload; the allocator that owns the memory takes it back
    reactor_.inbound_slab_allocator().deallocate(message.slab_id(), const_cast<uint8_t*>(message.payload()));
}

void ApplicationThread::release_pdu_payload(SlabHandle slab_id, const uint8_t* payload) const {
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-const-cast) -- the message only reads its payload; the allocator that owns the memory takes it back
    reactor_.inbound_slab_allocator().deallocate(slab_id, const_cast<uint8_t*>(payload));
}

} // namespaces

// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <array>
#include <atomic>
#include <chrono>
#include <exception>
#include <functional>
#include <memory>
#include <mutex>
#include <pthread.h>
#include <sched.h>
#include <tuple>
#include <utility>
#include <vector>

#include <cerrno>
#include <cstdint>

#include <asm-generic/socket.h>
#include <csignal>
#include <cstdlib>
// NOLINTNEXTLINE(hicpp-deprecated-headers,modernize-deprecated-headers) -- for POSIX's pthread_sigmask and signal sets, which <csignal> does not declare
#include <signal.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/signalfd.h>
#include <sys/socket.h>
#include <sys/types.h> // IWYU pragma: keep
#include <unistd.h>

#include <fmt/format.h>

#include <pubsub_itc_fw/ConnectionID.hpp>
#include <pubsub_itc_fw/FwLogLevel.hpp>
#include <pubsub_itc_fw/IdleTimeoutFlag.hpp>
#include <pubsub_itc_fw/InboundConnection.hpp>
#include <pubsub_itc_fw/InboundListener.hpp>
#include <pubsub_itc_fw/OutboundConnection.hpp>
#include <pubsub_itc_fw/SendLatencyClass.hpp>
#include <pubsub_itc_fw/ServiceID.hpp>
#include <pubsub_itc_fw/TimerArmingNumber.hpp>
#include <pubsub_itc_fw/TimerID.hpp>
#include <pubsub_itc_fw/WaitingSendQueue.hpp>

#include <pubsub_itc_fw/BackoffWithYield.hpp>
#include <pubsub_itc_fw/CpuLayout.hpp>
#include <pubsub_itc_fw/CpuPinning.hpp>
#include <pubsub_itc_fw/CpuRegistry.hpp>
#include <pubsub_itc_fw/DeliverLostEventFlag.hpp>
#include <pubsub_itc_fw/EventHandler.hpp>
#include <pubsub_itc_fw/EventMessage.hpp>
#include <pubsub_itc_fw/HighResolutionClock.hpp>
#include <pubsub_itc_fw/LoggingMacros.hpp>
#include <pubsub_itc_fw/MillisecondClock.hpp>
#include <pubsub_itc_fw/NetworkEndpointConfiguration.hpp>
#include <pubsub_itc_fw/PreconditionAssertion.hpp>
#include <pubsub_itc_fw/ProtocolType.hpp>
#include <pubsub_itc_fw/PubSubItcException.hpp>
#include <pubsub_itc_fw/QuillLogger.hpp>
#include <pubsub_itc_fw/Reactor.hpp>
#include <pubsub_itc_fw/ReactorConfiguration.hpp>
#include <pubsub_itc_fw/ReactorControlCommand.hpp>
#include <pubsub_itc_fw/ReactorLifecycleState.hpp>
#include <pubsub_itc_fw/ServiceRegistry.hpp>
#include <pubsub_itc_fw/StringUtils.hpp>
#include <pubsub_itc_fw/ThreadID.hpp>
#include <pubsub_itc_fw/Timer.hpp>
#include <pubsub_itc_fw/TimerHandler.hpp>
#include <pubsub_itc_fw/TimerType.hpp>
#include <pubsub_itc_fw/TlsListenerConfiguration.hpp>

namespace pubsub_itc_fw {

namespace {

// The most commands taken from the command queue before the reactor looks at its sockets and timers
// again. The same as the number of epoll events taken in one go, so that the queue gets no more
// attention in one pass than the sockets do. See Reactor::process_control_commands.
constexpr size_t commands_per_pass = 64;

} // un-named namespace

Reactor::~Reactor() {
    if (epoll_fd_ != -1) {
        ::close(epoll_fd_);
        epoll_fd_ = -1;
    }
    if (wake_fd_ != -1) {
        ::close(wake_fd_);
        wake_fd_ = -1;
    }
    if (signal_fd_ != -1) {
        ::close(signal_fd_);
        signal_fd_ = -1;
    }
}

int Reactor::create_epoll_fd() {
    const int fd = ::epoll_create1(EPOLL_CLOEXEC);
    if (fd == -1) {
        throw PubSubItcException("epoll_create1 failed in Reactor constructor");
    }
    return fd;
}

int Reactor::create_signal_fd() {
    // Block SIGTERM and SIGINT on the calling thread. Because this is called from the
    // Reactor constructor on the main thread before any ApplicationThreads
    // are spawned, all subsequently created threads inherit the blocked mask.
    // SIGTERM/SIGINT will therefore never be delivered to any thread directly --
    // it is consumed exclusively via the signalfd registered with epoll.
    sigset_t mask;
    ::sigemptyset(&mask);
    ::sigaddset(&mask, SIGTERM);
    ::sigaddset(&mask, SIGINT);
    if (::pthread_sigmask(SIG_BLOCK, &mask, nullptr) != 0) {
        throw PubSubItcException("pthread_sigmask failed in Reactor constructor");
    }

    const int fd = ::signalfd(-1, &mask, SFD_NONBLOCK | SFD_CLOEXEC);
    if (fd == -1) {
        throw PubSubItcException("signalfd failed in Reactor constructor");
    }
    return fd;
}

Reactor::Reactor(const ReactorConfiguration& reactor_configuration, const ServiceRegistry& service_registry, QuillLogger& logger)
    : handlers_{}
    , threads_{}
    , threads_by_thread_id_{}
    , command_queue_(reactor_configuration.command_queue_configuration_, reactor_configuration.command_allocator_configuration_)
    , config_(reactor_configuration)
    , service_registry_(service_registry)
    , logger_(logger)
    , epoll_fd_(create_epoll_fd())
    , signal_fd_(create_signal_fd())
    , inbound_slab_allocator_(reactor_configuration.inbound_slab_size)
    , inbound_manager_(epoll_fd_, config_, inbound_slab_allocator_, *this, logger_)
    , outbound_manager_(epoll_fd_, config_, inbound_slab_allocator_, service_registry_, *this, logger_)
    , metrics_endpoint_(reactor_configuration.metrics_configuration) {
    // A payload is received whole into one chunk of the inbound slab, so a slab smaller than the largest message would
    // close the connection of every peer that sent one. Refused here, when the process starts, rather than found then.
    if (config_.largest_message_bytes == 0 || config_.inbound_slab_size < config_.largest_message_bytes) {
        throw PreconditionAssertion(fmt::format("Reactor: inbound_slab_size of {} bytes cannot hold a message of largest_message_bytes, {} bytes",
                                                config_.inbound_slab_size, config_.largest_message_bytes),
                                    __FILE__, __LINE__);
    }
    outbound_manager_.watch_whether_the_day_has_ended(day_has_ended_);
    spin_before_block_ns_.store(std::chrono::duration_cast<std::chrono::nanoseconds>(config_.spin_before_block).count(), std::memory_order_relaxed);
    sends_started_this_pass_.reserve(commands_per_pass);
    wake_fd_ = ::eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    if (wake_fd_ == -1) {
        throw PubSubItcException("eventfd for wake_fd failed in Reactor constructor");
    }

    epoll_event event{};
    event.events = EPOLLIN;
    event.data.fd = wake_fd_;

    if (::epoll_ctl(epoll_fd_, EPOLL_CTL_ADD, wake_fd_, &event) == -1) {
        throw PubSubItcException("epoll_ctl ADD failed for wake_fd in Reactor constructor");
    }

    epoll_event sev{};
    sev.events = EPOLLIN;
    sev.data.fd = signal_fd_;
    if (::epoll_ctl(epoll_fd_, EPOLL_CTL_ADD, signal_fd_, &sev) == -1) {
        throw PubSubItcException("epoll_ctl ADD failed for signal_fd in Reactor constructor");
    }

    // The reactor's housekeeping timer is the first of thread 0's block of timer numbers.
    const TimerID housekeeping_timer_id(system_thread_id_value * timers_in_a_block + 1);
    // The reactor handles this timer's rings itself, on its own thread, so no ring of it ever waits in a thread's queue.
    WaitingRingArmingNumber* const no_queue_for_its_rings = nullptr;
    create_timer_fd(housekeeping_timer_id, ThreadID(system_thread_id_value), TimerType(TimerType::Recurring), no_queue_for_its_rings);
    // The reactor handles this timer's rings itself, and no thread compares their arming number; it is given the first
    // one, as any timer's first start is.
    start_timer_fd(ThreadID(system_thread_id_value), housekeeping_timer_id, config_.inactivity_check_interval_, next_arming_number(TimerArmingNumber{}));
    PUBSUB_LOG_STR(logger_, FwLogLevel::Info, "backstop timer created");
}

ApplicationThread* Reactor::get_fast_path_thread(ThreadID id) const {
    auto it = fast_path_threads_.find(id);
    return (it != fast_path_threads_.end()) ? it->second : nullptr;
}

void Reactor::route_message(ThreadID target_id, EventMessage message) {
    // A message this does not hand to the target's queue is dropped. One that carries a heap object (carry()) frees the
    // object first, here, on the sender's thread, so that nothing is lost however the message ends (BUG-0390).
    const auto tag = message.type().as_tag();
    const bool is_reactor_event = (tag == EventType::Initial || tag == EventType::AppReady || tag == EventType::Timer || tag == EventType::Termination);

    if (!initialization_complete_.load(std::memory_order_acquire) && !is_reactor_event) {
        message.free_carried_object();
        throw PreconditionAssertion(fmt::format("Standard message posted before Reactor initialization completed, event type {}", message.type().as_string()),
                                    __FILE__, __LINE__);
    }

    ApplicationThread* target = nullptr;
    {
        auto it = fast_path_threads_.find(target_id);
        if (it == fast_path_threads_.end()) {
            message.free_carried_object();
            return;
        }
        target = it->second;
    }

    if (target == nullptr) {
        message.free_carried_object();
        return;
    }

    if (!target->is_running()) {
        message.free_carried_object();
        return;
    }

    const auto lifecycle_state = target->get_lifecycle_state().as_tag();
    if (!is_reactor_event) {
        if (lifecycle_state == ThreadLifecycleState::ShuttingDown || lifecycle_state == ThreadLifecycleState::Terminated) {
            message.free_carried_object();
            return;
        }

        if (lifecycle_state != ThreadLifecycleState::Operational) {
            message.free_carried_object();
            throw PubSubItcException(fmt::format("Attempted to route non-reactor event {} to non-operational thread {} state {}", message.type().as_string(),
                                                 target->get_thread_name(), target->get_lifecycle_state().as_string()));
        }
    }

    if (message.originating_thread_id().get_value() != system_thread_id_value) {
        // No lock: fast_path_threads_ changes only before the reactor runs and after its threads have
        // been joined, as the lookup of the target above relies on too (BUG-0129).
        ApplicationThread* origin = nullptr;
        auto origin_it = fast_path_threads_.find(message.originating_thread_id());
        if (origin_it != fast_path_threads_.end()) {
            origin = origin_it->second;
        }

        if (origin == nullptr || !origin->is_running()) {
            message.free_carried_object();
            return;
        }
    }

    target->enqueue(std::move(message));
}

void Reactor::register_inbound_listener(NetworkEndpointConfiguration address, ThreadID target_thread_id, ProtocolType protocol_type,
                                        int64_t raw_buffer_capacity, IdleTimeoutFlag idle_timeout) {
    if (is_running()) {
        throw PreconditionAssertion("Reactor::register_inbound_listener: must be called before run()", __FILE__, __LINE__);
    }
    inbound_manager_.register_inbound_listener(std::move(address), target_thread_id, protocol_type, raw_buffer_capacity, idle_timeout);
}

void Reactor::register_inbound_tls_listener(NetworkEndpointConfiguration address, ThreadID target_thread_id, int64_t raw_buffer_capacity,
                                            TlsListenerConfiguration tls_config) {
    if (is_running()) {
        throw PreconditionAssertion("Reactor::register_inbound_tls_listener: must be called before run()", __FILE__, __LINE__);
    }
    inbound_manager_.register_inbound_tls_listener(std::move(address), target_thread_id, raw_buffer_capacity, std::move(tls_config));
}

int Reactor::run() {
    // Named here, on the thread that runs the reactor. That is usually the program's main thread, whose name Linux
    // also shows as the process's name. Linux keeps at most 15 characters of a thread's name.
    pthread_setname_np(pthread_self(), config_.thread_name.substr(0, 15).c_str());
#ifdef PUBSUB_ITC_FW_THREAD_CHECKS
    // The tables below were filled by the thread that built this reactor; from here on they belong
    // to the thread running it.
    handlers_owner_.hand_over();
#endif
    inbound_manager_.hand_over_ownership();
    outbound_manager_.hand_over_ownership();
    // From not started to running, unless a shutdown was requested before this thread got here, in
    // which case the request stands: the event loop then finishes at once. The reason is not touched
    // here, because only the caller that claims the shutdown writes it (see shutdown()).
    ReactorLifecycleState::Tag not_started = ReactorLifecycleState::NotStarted;
    static_cast<void>(lifecycle_.compare_exchange_strong(not_started, ReactorLifecycleState::Running, std::memory_order_acq_rel));

    if (!initialize_threads()) {
        // Threads that did not start, a thread that threw while starting among them, are a failure to start
        // (BUG-0278).
        lifecycle_.store(ReactorLifecycleState::FinalizingThreads, std::memory_order_release);
        finalize_threads_after_shutdown();
        lifecycle_.store(ReactorLifecycleState::Finished, std::memory_order_release);
        return stopped_for_a_failure_status;
    }

    bool exception_caught = false;

    try {
        event_loop();
    } catch (const std::exception& ex) {
        // "escaped", not "unhandled": it is caught right here, logged, and followed by an
        // orderly shutdown. Calling it unhandled says std::terminate ran, which sends a
        // reader looking for a crash that did not happen.
        PUBSUB_LOG(logger_, FwLogLevel::Error, "Reactor::run: exception escaped the event loop; shutting down: {}", ex.what());
        shutdown_for_a_failure(fmt::format("reactor event loop terminated due to exception: {}", ex.what()));
        exception_caught = true;
    } catch (...) {
        PUBSUB_LOG_STR(logger_, FwLogLevel::Error, "Reactor::run: exception not derived from std::exception escaped the event loop; shutting down");
        shutdown_for_a_failure("reactor event loop terminated due to unknown exception");
        exception_caught = true;
    }

    cancel_all_timer_fds_for_thread(ThreadID(system_thread_id_value));
    lifecycle_.store(ReactorLifecycleState::FinalizingThreads, std::memory_order_release);
    finalize_threads_after_shutdown();
    lifecycle_.store(ReactorLifecycleState::Finished, std::memory_order_release);

    PUBSUB_LOG_STR(logger_, FwLogLevel::Info, "Reactor::run has finished. Returning.");
    if (exception_caught) {
        return stopped_for_a_failure_status;
    }
    if (stopped_for_a_failure_.load(std::memory_order_acquire)) {
        return stopped_for_a_failure_status;
    }
    return stopped_for_the_end_of_day_.load(std::memory_order_acquire) ? stopped_for_the_end_of_day_status : 0;
}

void Reactor::shutdown(const std::string& reason) {
    request_shutdown(reason, ShutdownKind::ordinary);
}

void Reactor::shutdown_for_a_failure(const std::string& reason) {
    request_shutdown(reason, ShutdownKind::failure);
}

void Reactor::note_the_day_has_ended() {
    day_has_ended_.store(true, std::memory_order_release);
}

void Reactor::shutdown_for_end_of_day(const std::string& reason) {
    note_the_day_has_ended();
    if (end_of_day_stop_claimed_.exchange(true, std::memory_order_acq_rel)) {
        return;
    }
    end_of_day_stop_reason_ = reason;
    end_of_day_stop_asked_at_ = std::chrono::steady_clock::now();
    end_of_day_stop_asked_.store(true, std::memory_order_release);
    PUBSUB_LOG(logger_, FwLogLevel::Info, "Reactor: stopping for the end of day once everything asked to be sent is written -- {}", reason);
    wake_reactor_thread("a stop for the end of day");
}

void Reactor::stop_for_end_of_day_when_written() {
    if (!day_has_ended_passed_on_ && day_has_ended_.load(std::memory_order_acquire)) {
        day_has_ended_passed_on_ = true;
        PUBSUB_LOG_STR(logger_, FwLogLevel::Info,
                       "Reactor: the trading day has ended -- from now on other components leaving are expected, and logged at Info");
    }
    if (!end_of_day_stop_asked_.load(std::memory_order_acquire)) {
        return;
    }
    const bool written = command_queue_.empty() && !outbound_manager_.has_sends_to_write() && !inbound_manager_.has_sends_to_write();
    if (written) {
        request_shutdown(end_of_day_stop_reason_, ShutdownKind::end_of_day);
        return;
    }
    if (std::chrono::steady_clock::now() - end_of_day_stop_asked_at_ >= end_of_day_stop_limit) {
        PUBSUB_LOG(logger_, FwLogLevel::Warning,
                   "Reactor: stopping for the end of day with something still unwritten after {} ms -- commands waiting: {}; outbound connections "
                   "with sends left: {}; inbound connections with sends left: {}",
                   end_of_day_stop_limit.count(), command_queue_.empty() ? "no" : "yes", outbound_manager_.has_sends_to_write() ? "yes" : "no",
                   inbound_manager_.has_sends_to_write() ? "yes" : "no");
        request_shutdown(end_of_day_stop_reason_, ShutdownKind::end_of_day);
    }
}

void Reactor::request_shutdown(const std::string& reason, ShutdownKind kind) {
    // Any thread may call this, and the reactor's thread reads the reason once it sees the request.
    // So the one caller that claims the shutdown writes the reason first and only then publishes the
    // request, with a release store: a thread that sees the request with an acquire load also sees the
    // whole reason. The claim is separate from the lifecycle state so that the state is published
    // only once the reason is complete.
    if (shutdown_claimed_.exchange(true, std::memory_order_acq_rel)) {
        return;
    }
    shutdown_reason_ = reason;
    // Published with the request below, by the same release store, so that run() sees it once it sees the request. A stop
    // asked for while one for the end of day waits still ends the day.
    stopped_for_the_end_of_day_.store(kind == ShutdownKind::end_of_day || end_of_day_stop_asked_.load(std::memory_order_acquire), std::memory_order_relaxed);
    stopped_for_a_failure_.store(kind == ShutdownKind::failure, std::memory_order_relaxed);

    // Only from not started or running: a reactor already finalizing or finished stays so.
    ReactorLifecycleState::Tag current = lifecycle_.load(std::memory_order_acquire);
    while (current == ReactorLifecycleState::NotStarted || current == ReactorLifecycleState::Running) {
        if (lifecycle_.compare_exchange_weak(current, ReactorLifecycleState::ShutdownRequested, std::memory_order_release, std::memory_order_acquire)) {
            break;
        }
    }
    if (current == ReactorLifecycleState::FinalizingThreads || current == ReactorLifecycleState::Finished) {
        return;
    }

    PUBSUB_LOG(logger_, FwLogLevel::Info, "Reactor::shutdown entered. Reason: {}", reason);
    PUBSUB_LOG_STR(logger_, FwLogLevel::Info, "Reactor::shutdown is requested, event_loop will finish");

    wake_reactor_thread("a shutdown");
}

void Reactor::wake_reactor_thread(const char* why) {
    if (wake_fd_ == -1) {
        PUBSUB_LOG(logger_, FwLogLevel::Info, "Reactor: cannot wake the reactor's thread for {}: wake_fd == -1", why);
        return;
    }
    uint64_t one = 1;
    const ssize_t n = write(wake_fd_, &one, sizeof(one));
    if (n != sizeof(one)) {
        [[maybe_unused]] auto error = errno;
        PUBSUB_LOG(logger_, FwLogLevel::Error, "Reactor: failed to wake the reactor's thread for {}, errno {} [{}]", why, error,
                   StringUtils::get_error_string(error));
    }
}

void Reactor::finalize_threads_after_shutdown() {
    PUBSUB_LOG(logger_, FwLogLevel::Info, "finalize_threads_after_shutdown entered: threads_.size()={}, shutdown_timeout_={}ms", threads_.size(),
               config_.shutdown_timeout_.count());

    std::vector<std::shared_ptr<ApplicationThread>> snapshot;
    {
        const std::lock_guard<std::mutex> lock(thread_registry_mutex_);
        snapshot.reserve(threads_.size());
        for (const auto& [name, thread] : threads_) {
            if (thread) {
                snapshot.push_back(thread);
            }
        }
    }

    PUBSUB_LOG_STR(logger_, FwLogLevel::Info, "finalize_threads_after_shutdown canceling timers");
    for (auto& thread : snapshot) {
        cancel_all_timer_fds_for_thread(thread->get_thread_id());
    }

    for (auto& thread : snapshot) {
        thread->shutdown(shutdown_reason_);
    }

    PUBSUB_LOG_STR(logger_, FwLogLevel::Info, "finalize_threads_after_shutdown step 2");
    for (auto& thread : snapshot) {
        BackoffWithYield backoff;
        auto start = MillisecondClock::now();
        while (thread->is_running()) {
            if (MillisecondClock::now() - start > config_.shutdown_timeout_) {
                PUBSUB_LOG(logger_, FwLogLevel::Error, "Thread {} did not stop within shutdown_timeout", thread->get_thread_name());
                break;
            }
            backoff.pause();
        }
    }

    PUBSUB_LOG_STR(logger_, FwLogLevel::Info, "finalize_threads_after_shutdown step 3");
    for (auto& thread : snapshot) {
        if (!thread->join_with_timeout(config_.shutdown_timeout_)) {
            PUBSUB_LOG(logger_, FwLogLevel::Error,
                       "Thread {} failed to join within shutdown_timeout. "
                       "The thread is still running and cannot be safely destroyed. "
                       "This is a fatal condition in production -- the process should be terminated.",
                       thread->get_thread_name());
            // Recorded rather than only logged. That message has said "the process should be
            // terminated" since it was written, and nothing terminated it -- the process returned
            // from main, ran the exit handlers, and the abandoned thread died on the first
            // static-lifetime object it touched. abort_if_thread_abandoned() is what acts on it.
            if (abandoned_thread_ == nullptr) {
                abandoned_thread_ = thread;
            }
        }
    }

    PUBSUB_LOG_STR(logger_, FwLogLevel::Info, "finalize_threads_after_shutdown step 4");
    {
        const std::lock_guard<std::mutex> lock(thread_registry_mutex_);
        for (auto it = threads_.begin(); it != threads_.end();) {
            auto& thread = it->second;
            if (!thread) {
                it = threads_.erase(it);
                continue;
            }

            auto state = thread->get_lifecycle_state().as_tag();
            if (state == ThreadLifecycleState::ShuttingDown && !thread->is_running()) {
                thread->set_lifecycle_state(ThreadLifecycleState::Terminated);
                state = ThreadLifecycleState::Terminated;
                PUBSUB_LOG(logger_, day_has_ended_.load(std::memory_order_acquire) ? FwLogLevel::Info : FwLogLevel::Warning,
                           "Thread {} is shutting down state, will promote to Terminated", thread->get_thread_name());
            }

            if (state == ThreadLifecycleState::Terminated) {
                const ThreadID id = thread->get_thread_id();
                threads_by_thread_id_.erase(id);
                fast_path_threads_.erase(id);
                it = threads_.erase(it);
            } else {
                ++it;
            }
        }
    }
    PUBSUB_LOG_STR(logger_, FwLogLevel::Info, "finalize_threads_after_shutdown finished");
}

void Reactor::abort_if_thread_abandoned() const {
    if (abandoned_thread_ == nullptr) {
        return;
    }

    // The timeout said how long the thread was given, not whether it is still running now. Under a
    // profiler a healthy thread can miss the deadline and finish moments later, and aborting on
    // the earlier timeout alone would kill a sound venue at the end of a profiling run. Only a
    // thread STILL running makes returning unsafe, because only then is there something to be
    // destroyed underneath. has_exited(), not is_running(): shutdown sets every thread's lifecycle state to Terminated
    // whether or not it stopped, so is_running() is false here even for a thread still executing.
    if (abandoned_thread_->has_exited()) {
        PUBSUB_LOG(logger_, FwLogLevel::Warning, "Thread {} missed shutdown_timeout but has since finished -- exiting normally",
                   abandoned_thread_->get_thread_name());
        return;
    }

    // write() rather than the logger: Quill's backend is asynchronous and may not have drained,
    // and rather than std::cerr, which can itself be torn down. This has to reach the terminal.
    const std::string message = "\n*** FATAL: shutdown abandoned thread '" + abandoned_thread_->get_thread_name() +
                                "', which is still running.\n"
                                "*** The process is aborting rather than returning, because returning would run the exit\n"
                                "*** handlers and destroy state that thread is still using. See docs/bug_list.md BUG-0057.\n"
                                "*** The core contains that thread's stack, which is what says where it was stuck:\n"
                                "***     coredumpctl info <pid>\n";
    const ssize_t written = ::write(STDERR_FILENO, message.data(), message.size());
    static_cast<void>(written); // nothing useful to do if even this fails

    std::abort();
}

void Reactor::register_thread(const std::shared_ptr<ApplicationThread>& thread) {
    if (lifecycle_.load(std::memory_order_acquire) != ReactorLifecycleState::NotStarted) {
        throw PreconditionAssertion("register_thread() called after Reactor has started running", __FILE__, __LINE__);
    }

    if (thread == nullptr) {
        throw PreconditionAssertion("Cannot register a null thread", __FILE__, __LINE__);
    }

    const std::string& name = thread->get_thread_name();
    const ThreadID id = thread->get_thread_id();

    const std::lock_guard<std::mutex> lock(thread_registry_mutex_);

    auto name_it = threads_.find(name);
    if (name_it != threads_.end()) {
        throw PreconditionAssertion(fmt::format("Thread name '{}' is already registered and active.", name), __FILE__, __LINE__);
    }

    auto id_it = threads_by_thread_id_.find(id);
    if (id_it != threads_by_thread_id_.end()) {
        throw PreconditionAssertion(fmt::format("Thread ID '{}' is already registered and active.", id.get_value()), __FILE__, __LINE__);
    }

    threads_[name] = thread;
    threads_by_thread_id_[id] = thread;
    fast_path_threads_[id] = thread.get();

    PUBSUB_LOG(logger_, FwLogLevel::Info, "Registered application thread: {} (ID: {})", name, id.get_value());
}

void Reactor::cancel_all_timer_fds_for_thread(ThreadID owner_thread_id) {
    PUBSUB_LOG(logger_, FwLogLevel::Info, "Reactor::run event loop has finished, will cancel all timers for thread {}", owner_thread_id.get_value());

    for (auto timer = timers_by_id_.begin(); timer != timers_by_id_.end();) {
        if (timer->second->get_timer().get_owner_thread_id() != owner_thread_id) {
            ++timer;
            continue;
        }
        const int fd = timer->second->get_fd();
        timer = timers_by_id_.erase(timer);
        deregister_handler(fd);
    }
}

bool Reactor::wait_for_all_threads(const std::function<bool(const ApplicationThread&)>& predicate, const std::string& phase_name) {
    std::vector<std::shared_ptr<ApplicationThread>> thread_snapshots;
    {
        const std::lock_guard<std::mutex> lock(thread_registry_mutex_);
        for (const auto& [name, thread] : threads_) {
            thread_snapshots.push_back(thread);
        }
    }

    for (auto& thread : thread_snapshots) {
        BackoffWithYield backoff;
        auto start = MillisecondClock::now();

        while (true) {
            if (!thread) {
                break;
            }

            auto state = thread->get_lifecycle_state().as_tag();

            if (state == ThreadLifecycleState::ShuttingDown || state == ThreadLifecycleState::Terminated) {
                shutdown(fmt::format("Thread {} failed during {}, state = {}", thread->get_thread_name(), phase_name, ThreadLifecycleState::to_string(state)));
                return false;
            }

            if (predicate(*thread)) {
                break;
            }

            if (MillisecondClock::now() - start > config_.init_phase_timeout_) {
                shutdown(fmt::format("Thread {} timed out during {} within init_phase_timeout", thread->get_thread_name(), phase_name));
                return false;
            }

            backoff.pause();
        }
    }
    return true;
}

void Reactor::broadcast_reactor_event(EventType::EventTypeTag tag) {
    const std::lock_guard<std::mutex> lock(thread_registry_mutex_);
    for (auto& [name, thread] : threads_) {
        if (thread != nullptr) {
            EventMessage message = EventMessage::create_reactor_event(EventType(tag));
            route_message(thread->get_thread_id(), std::move(message));
        }
    }
}

bool Reactor::initialize_threads() {
    {
        const std::lock_guard<std::mutex> lock(thread_registry_mutex_);

        if (threads_.empty()) {
            PUBSUB_LOG_STR(logger_, FwLogLevel::Error, "Reactor has no registered threads to run");
            return false;
        }

        for (auto it = threads_.begin(); it != threads_.end();) {
            if (it->second == nullptr) {
                it = threads_.erase(it);
            } else {
                ++it;
            }
        }

        for (auto it = threads_by_thread_id_.begin(); it != threads_by_thread_id_.end();) {
            if (it->second == nullptr) {
                it = threads_by_thread_id_.erase(it);
            } else {
                ++it;
            }
        }
    }

    {
        const std::lock_guard<std::mutex> lock(thread_registry_mutex_);
        for (auto& [name, thread] : threads_) {
            if (thread != nullptr) {
                // A thread that does not start is a failed start-up, reported and followed by the
                // orderly shutdown every other start-up failure gets, rather than an exception that
                // escapes run() and ends the process.
                try {
                    thread->start();
                } catch (const std::exception& ex) {
                    PUBSUB_LOG(logger_, FwLogLevel::Error, "Reactor: could not start thread {}: {}", name, ex.what());
                    return false;
                }
            }
        }
    }

    if (!wait_for_all_threads([](const ApplicationThread& t) { return t.is_running(); }, "Startup")) {
        return false;
    }

    if (config_.cpu_pinning_enabled) {
        if (!pin_registered_threads()) {
            return false;
        }
    } else {
        PUBSUB_LOG_STR(logger_, FwLogLevel::Info, "CPU pinning disabled -- threads will run on any available core");
    }

    // After the CPU layout, because start_metrics_endpoint() needs the background core list
    // that pinning computes. It does NOT rely on inheritance to place the scrape threads --
    // see the comment there for why that does not work.
    if (!start_metrics_endpoint()) {
        return false;
    }

    broadcast_reactor_event(EventType::Initial);

    if (!wait_for_all_threads([](const ApplicationThread& t) { return t.get_lifecycle_state().as_tag() == ThreadLifecycleState::InitialProcessed; },
                              "Initial Processing")) {
        return false;
    }

    if (lifecycle_.load(std::memory_order_acquire) != ReactorLifecycleState::Running) {
        return false;
    }

    broadcast_reactor_event(EventType::AppReady);

    if (!wait_for_all_threads([](const ApplicationThread& t) { return t.get_lifecycle_state().as_tag() >= ThreadLifecycleState::Operational; },
                              "Operational Transition")) {
        return false;
    }

    if (!inbound_manager_.initialize_listeners()) {
        return false;
    }

    initialization_complete_.store(true, std::memory_order_release);
    PUBSUB_LOG_STR(logger_, FwLogLevel::Info, "Registered application threads are now Operational. Reactor initialization complete.");

    return true;
}

size_t Reactor::hot_path_threads_needed() const {
    // The reactor thread plus one core per registered ApplicationThread that does not stay on the
    // background cores. Threads registered through register_extra_thread() are excluded on purpose:
    // they are background by default, and counting them would make a component's core demand vary
    // with configuration -- FixOrderGatewayThread registers FixCaptureWriter only when
    // fix_capture_enabled is set.
    size_t needed = 1;
    for (const auto& [name, thread] : threads_) {
        if (thread != nullptr && !thread->stays_on_background_cores()) {
            ++needed;
        }
    }
    return needed;
}

std::tuple<bool, std::string> Reactor::verify_hot_path_thread_count(size_t allocated_core_count) const {
    const size_t registered_demand = hot_path_threads_needed();

    if (allocated_core_count < registered_demand) {
        return {false, fmt::format("this component registered {} hot-path thread(s) (reactor thread + {} ApplicationThread(s)) but the CPU layout allocated "
                                   "only {} core(s). The layout was sized from the count reported by --hot-path-thread-count, so that declared constant no "
                                   "longer matches the registrations. Update it and re-run deploy.py",
                                   registered_demand, registered_demand - 1, allocated_core_count)};
    }
    return {true, ""};
}

bool Reactor::start_metrics_endpoint() {
    if (!metrics_endpoint_.enabled()) {
        PUBSUB_LOG_STR(logger_, FwLogLevel::Info, "Metrics disabled -- no scrape endpoint, and every registered metric is a no-op");
        return true;
    }

    // The scrape listener's threads inherit the affinity of the thread that creates them,
    // and this one has just been pinned to a hot-path core by pin_registered_threads(). So
    // creating the listener here without further action puts civetweb's threads on a core
    // reserved for latency-sensitive work -- measured, not assumed: before this masking was
    // added, all three civetweb threads of fix_order_gateway_a shared core 3 with its
    // reactor thread.
    //
    // Ordering alone cannot fix it. The process mask is set to the background cores early
    // in pinning, but the calling thread is then pinned to its own hot core, and it is the
    // calling thread's mask that is inherited. So the mask is widened to the background
    // cores for exactly as long as it takes to create the listener, then restored.
    cpu_set_t previous_affinity;
    CPU_ZERO(&previous_affinity);
    const bool saved_affinity = !background_cores_.empty() && sched_getaffinity(0, sizeof(previous_affinity), &previous_affinity) == 0;
    if (saved_affinity) {
        cpu_set_t background_mask;
        CPU_ZERO(&background_mask);
        for (const CpuId core : background_cores_) {
            CPU_SET(static_cast<int>(core.get_value()), &background_mask);
        }
        if (sched_setaffinity(0, sizeof(background_mask), &background_mask) != 0) {
            PUBSUB_LOG_STR(logger_, FwLogLevel::Warning,
                           "Reactor: could not widen this thread's affinity before starting the metrics listener; "
                           "its threads may run on hot-path cores");
        }
    }

    try {
        metrics_endpoint_.start();
    } catch (const std::exception& exception) {
        PUBSUB_LOG(logger_, FwLogLevel::Error, "Reactor: could not start the metrics endpoint: {}", exception.what());
        if (saved_affinity) {
            (void)sched_setaffinity(0, sizeof(previous_affinity), &previous_affinity);
        }
        return false;
    }

    // Back to this thread's own core. Restored even though the listener threads already
    // exist, because this thread is a hot-path thread and must not be left free to roam.
    if (saved_affinity && sched_setaffinity(0, sizeof(previous_affinity), &previous_affinity) != 0) {
        PUBSUB_LOG_STR(logger_, FwLogLevel::Error, "Reactor: could not restore this thread's CPU affinity after starting the metrics listener");
        return false;
    }

    // The configured port may be 0, meaning the operating system chose one, so the bound
    // port is logged rather than the configured value. With a scrape endpoint per process
    // this is the quickest way for an operator to find the right one.
    PUBSUB_LOG(logger_, FwLogLevel::Info, "Metrics endpoint listening on {}:{}", config_.metrics_configuration.listen_endpoint.host,
               metrics_endpoint_.listening_port());
    return true;
}

bool Reactor::pin_registered_threads() {
    // Silently carrying on unpinned was how a whole test harness ran for weeks
    // without anyone noticing pinning had stopped being configured.
    if (config_.cpu_layout_file.empty() || config_.cpu_layout_component.empty()) {
        PUBSUB_LOG_STR(logger_, FwLogLevel::Error,
                       "CPU pinning is enabled but cpu_layout_file and cpu_layout_component are not both configured -- both are mandatory when "
                       "cpu_pinning_enabled is true");
        return false;
    }

    CpuLayout layout;
    const auto [loaded, load_error] = layout.load(config_.cpu_layout_file, config_.cpu_layout_component);
    // Kept for start_metrics_endpoint(), which has to put the scrape threads somewhere and
    // cannot re-derive this without reloading the layout file.
    background_cores_ = layout.background_cores();
    if (!loaded) {
        PUBSUB_LOG(logger_, FwLogLevel::Error, "CPU pinning: {}", load_error);
        return false;
    }

    // A layout computed for hardware that is no longer present must stop
    // start-up rather than degrade quietly: pinning to an offline core returns
    // EINVAL, and the remedy is to re-run deploy.py.
    const auto [cores_present, missing_error] = layout.verify_cores_present();
    if (!cores_present) {
        PUBSUB_LOG(logger_, FwLogLevel::Error, "CPU pinning: {}", missing_error);
        return false;
    }

    if (!layout.is_admitted()) {
        // Not an error. The layout deliberately left this component in the
        // shared tier, and it runs correctly there -- that is what disabling
        // pinning altogether gives. Report it at Info with the reason so it is
        // diagnosable rather than showing up only as latency.
        PUBSUB_LOG(logger_, FwLogLevel::Info, "CPU pinning: component '{}' runs in the background tier on cores {} -- {}", config_.cpu_layout_component,
                   format_cpu_list(layout.background_cores()), layout.demotion_reason());
        return true;
    }

    const std::vector<CpuId>& hot_path_cores = layout.hot_path_cores();
    const auto [count_matches, count_error] = verify_hot_path_thread_count(hot_path_cores.size());
    if (!count_matches) {
        PUBSUB_LOG(logger_, FwLogLevel::Error, "CPU pinning: {}", count_error);
        return false;
    }

    PUBSUB_LOG(logger_, FwLogLevel::Info, "CPU pinning: component '{}' on machine '{}' -- hot-path cores {}, background cores {}", config_.cpu_layout_component,
               layout.machine_name(), format_cpu_list(hot_path_cores), format_cpu_list(layout.background_cores()));

    // The reactor thread takes the first core and each registered
    // ApplicationThread one of the rest. Extra threads are not promoted: they
    // keep the inherited background mask, which is where a file writer such as
    // FixCaptureWriter belongs and where it never had any business consuming a
    // dedicated core.
    size_t next_core = 0;

    if (pin_thread_to_core(pthread_self(), hot_path_cores[next_core])) {
        PUBSUB_LOG(logger_, FwLogLevel::Info, "CPU pinning: reactor thread pinned to CPU {}", hot_path_cores[next_core].get_value());
    } else {
        PUBSUB_LOG(logger_, FwLogLevel::Error, "CPU pinning: failed to pin reactor thread to CPU {}: {}", hot_path_cores[next_core].get_value(),
                   StringUtils::get_errno_string());
        return false;
    }
    ++next_core;

    for (auto& [name, thread] : threads_) {
        if (thread->stays_on_background_cores()) {
            // Not a hot-path thread: given the background cores, and no core of its own.
            if (background_cores_.empty()) {
                PUBSUB_LOG(logger_, FwLogLevel::Warning,
                           "CPU pinning: thread '{}' stays off the hot path, but the layout names no background cores -- left unpinned", name);
                continue;
            }
            if (!apply_affinity_mask(thread->get_pthread_id(), background_cores_)) {
                PUBSUB_LOG(logger_, FwLogLevel::Error, "CPU pinning: failed to put thread '{}' on the background cores {}: {}", name,
                           format_cpu_list(background_cores_), StringUtils::get_errno_string());
                return false;
            }
            PUBSUB_LOG(logger_, FwLogLevel::Info, "CPU pinning: thread '{}' stays on the background cores {}", name, format_cpu_list(background_cores_));
            continue;
        }
        const CpuId core_id = hot_path_cores[next_core];
        if (pin_thread_to_core(thread->get_pthread_id(), core_id)) {
            PUBSUB_LOG(logger_, FwLogLevel::Info, "CPU pinning: thread '{}' pinned to CPU {}", name, core_id.get_value());
        } else {
            PUBSUB_LOG(logger_, FwLogLevel::Error, "CPU pinning: failed to pin thread '{}' to CPU {}: {}", name, core_id.get_value(),
                       StringUtils::get_errno_string());
            return false;
        }
        ++next_core;

        for (const auto& extra : thread->get_extra_threads()) {
            PUBSUB_LOG(logger_, FwLogLevel::Info, "CPU pinning: extra thread '{}' (registered by '{}') stays in the background tier", extra.name, name);
        }
    }

    // The Quill backend is not dealt with here. It is placed by
    // apply_background_affinity() in main(), which runs for admitted and demoted
    // components alike -- doing it here would leave the backend of a demoted
    // component unmasked, since this function returns early for those.

    // Record what was pinned. The registry no longer allocates -- the layout file
    // did that -- but it is the only thing that can see across two installations
    // on one machine, each with its own layout file, each correct alone, both
    // handing out the same core.
    if (!config_.cpu_registry_shm_path.empty() && !config_.cpu_registry_lock_file.empty()) {
        try {
            cpu_registry_ = std::make_unique<CpuRegistry>(config_.cpu_registry_shm_path, config_.cpu_registry_lock_file);
            const auto [no_collision, collision_error] = cpu_registry_->record_assignment(hot_path_cores);
            if (!no_collision) {
                // Not fatal: this process is correctly pinned to what it was
                // allocated, and stopping it would not free the other holder.
                // Loud, because the symptom otherwise is two latency-critical
                // threads quietly sharing a core.
                PUBSUB_LOG(logger_, FwLogLevel::Error, "CPU pinning: {}", collision_error);
            }
        } catch (const std::exception& ex) {
            PUBSUB_LOG(logger_, FwLogLevel::Warning, "CPU pinning: could not record the core assignment: {} -- pinning itself is unaffected", ex.what());
            cpu_registry_.reset();
        }
    }

    return true;
}

void Reactor::enqueue_control_command(ReactorControlCommand command) {
    // Stamped here rather than by the caller so that every command carries one, whichever of
    // the several enqueue sites it came from, and so that the stamp is taken as late as
    // possible: what the reading is meant to show is the wait, not the caller's own work.
    command.enqueued_ns_ = HighResolutionClock::now().time_since_epoch().count();
    command_queue_.enqueue(std::move(command));

    // The command is on the queue. If the reactor is going round its polling loop it will find
    // it without being told, and telling it would cost a system call here and another one there
    // to drain the descriptor again.
    //
    // The barrier is not decoration. Without it this processor is allowed to run the read of the
    // flag before the enqueue above has become visible, which is exactly the case that loses a
    // command: the read would see a reactor that was still polling when in truth it had stopped
    // looking before the command arrived. See the note on Reactor::polling_for_work_ for the
    // whole handshake and why both sides need one.
#if defined(__SANITIZE_THREAD__)
    // ThreadSanitizer does not model a free-standing fence, and GCC refuses to compile one with
    // it. A sequentially consistent read-modify-write is the same full barrier on this processor
    // (a locked instruction), and ThreadSanitizer understands it. The barrier orders only the
    // decision whether to wake the reactor; the command itself reaches the reactor through the
    // queue's own release and acquire, which is what ThreadSanitizer checks.
    static_cast<void>(fence_stand_in_for_thread_sanitizer_.fetch_add(0, std::memory_order_seq_cst));
#else
    std::atomic_thread_fence(std::memory_order_seq_cst);
#endif
    if (polling_for_work_.load(std::memory_order_relaxed)) {
        return;
    }

    uint64_t one = 1;
    ssize_t n{0};

    do {
        n = ::write(wake_fd_, &one, sizeof(one));
    } while (n == -1 && errno == EINTR);

    if (n == -1) {
        if (errno == EAGAIN) {
            return;
        }
        throw PubSubItcException(fmt::format("Reactor wakeup write() failed: {}", StringUtils::get_errno_string()));
    }
}

ServiceID Reactor::resolve_service(const std::string& name) const {
    return service_registry_.resolve(name);
}

void Reactor::create_timer_fd(TimerID timer_id, ThreadID owner_thread_id, TimerType type, WaitingRingArmingNumber* waiting_ring_arming_number) {
    if (timers_by_id_.find(timer_id) != timers_by_id_.end()) {
        throw PreconditionAssertion(fmt::format("Thread {} asked for a timer with id {}, which exists", owner_thread_id.get_value(), timer_id.get_value()),
                                    __FILE__, __LINE__);
    }

    PUBSUB_LOG(logger_, FwLogLevel::Debug, "Reactor created timer id {}", timer_id.get_value());
    auto timer_handler = std::make_unique<TimerHandler>(Timer(owner_thread_id, timer_id, type), *this, waiting_ring_arming_number);
    timers_by_id_[timer_id] = timer_handler.get();
    register_handler(std::move(timer_handler));
}

TimerHandler* Reactor::find_timer_of(ThreadID owner_thread_id, TimerID timer_id) {
    const auto found = timers_by_id_.find(timer_id);
    if (found == timers_by_id_.end()) {
        // Its thread has finished, and the reactor has closed its timers.
        PUBSUB_LOG(logger_, FwLogLevel::Debug, "Reactor: thread {} started or stopped timer id {}, which the reactor no longer holds",
                   owner_thread_id.get_value(), timer_id.get_value());
        return nullptr;
    }
    if (found->second->get_timer().get_owner_thread_id() != owner_thread_id) {
        throw PreconditionAssertion(fmt::format("Thread {} started or stopped timer id {}, which belongs to thread {}", owner_thread_id.get_value(),
                                                timer_id.get_value(), found->second->get_timer().get_owner_thread_id().get_value()),
                                    __FILE__, __LINE__);
    }
    return found->second;
}

void Reactor::start_timer_fd(ThreadID owner_thread_id, TimerID timer_id, std::chrono::microseconds interval, TimerArmingNumber arming_number) {
    TimerHandler* timer = find_timer_of(owner_thread_id, timer_id);
    if (timer != nullptr) {
        timer->arm(interval, arming_number);
    }
}

void Reactor::stop_timer_fd(ThreadID owner_thread_id, TimerID timer_id) {
    TimerHandler* timer = find_timer_of(owner_thread_id, timer_id);
    if (timer != nullptr) {
        timer->disarm();
    }
}

void Reactor::register_handler(std::unique_ptr<EventHandler> handler) {
    if (handler == nullptr) {
        throw PreconditionAssertion("Cannot register null EventHandler", __FILE__, __LINE__);
    }

    const int fd = handler->get_fd();

    epoll_event event{};
    event.events = EPOLLIN;
    event.data.fd = fd;

    if (::epoll_ctl(epoll_fd_, EPOLL_CTL_ADD, fd, &event) == -1) {
        throw PubSubItcException("epoll_ctl ADD failed in register_handler");
    }

#ifdef PUBSUB_ITC_FW_THREAD_CHECKS
    handlers_owner_.check();
#endif
    handlers_.emplace(fd, std::move(handler));
}

void Reactor::deregister_handler(int fd) {
    ::epoll_ctl(epoll_fd_, EPOLL_CTL_DEL, fd, nullptr);
#ifdef PUBSUB_ITC_FW_THREAD_CHECKS
    handlers_owner_.check();
#endif
    // The handler owns its descriptor and closes it when it is destroyed, here. Closing it again after would close
    // whatever file or socket another thread had been given the same number in between (docs/bug_list.md, BUG-0295).
    handlers_.erase(fd);
}

std::string Reactor::get_shutdown_reason() const {
    // Written once, before the request is published; empty until a shutdown has been requested.
    const ReactorLifecycleState::Tag state = lifecycle_.load(std::memory_order_acquire);
    if (state == ReactorLifecycleState::NotStarted || state == ReactorLifecycleState::Running) {
        return {};
    }
    return shutdown_reason_;
}

ThreadLifecycleState::Tag Reactor::get_thread_state(ThreadID id) const {
    ApplicationThread* t = get_fast_path_thread(id);
    if (t == nullptr) {
        return ThreadLifecycleState::Terminated;
    }
    return t->get_lifecycle_state().as_tag();
}

void Reactor::on_housekeeping_tick() {
    auto state = lifecycle_.load(std::memory_order_acquire);
    if (state == ReactorLifecycleState::ShutdownRequested || state == ReactorLifecycleState::FinalizingThreads || state == ReactorLifecycleState::Finished) {
        return;
    }

    check_for_exited_threads();
    check_for_stuck_threads();
    sends_to_gone_connections_.report_and_forget([this](int connection_id, int64_t sends) {
        PUBSUB_LOG(logger_, FwLogLevel::Warning, "Reactor: {} send(s) dropped since the last housekeeping tick, because connection id {} has gone", sends,
                   connection_id);
    });
    inbound_manager_.report_reading_stops();
    inbound_manager_.check_for_inactive_connections();
    outbound_manager_.check_for_timed_out_connections();

    // How many pools each queue has added since start: any above zero means a queue was sized too small, which each
    // component also logs at Error as it happens (docs/framework/pools_that_grow_without_a_lock.md, section 4). Read here,
    // off the order path, from counts the allocators keep anyway. No lock: threads_ changes only before the reactor runs
    // and after its threads have been joined (BUG-0129).
    command_queue_pools_added_gauge_.set(static_cast<double>(command_queue_.pools_added()));
    for (auto& [name, thread] : threads_) {
        if (thread != nullptr) {
            thread->publish_queue_pools_added();
        }
    }

    // Retry outbound connections that failed on a previous attempt.
    //
    // This addresses the TCP rendezvous problem: when components start at
    // different times, an outbound connect() may fail because the remote
    // process is not yet listening. Rather than delivering ConnectionFailed
    // to the application and requiring it to implement retry logic itself,
    // the reactor retries transparently on each housekeeping tick until the
    // connection succeeds.
    //
    // The retry interval is controlled by
    // ReactorConfiguration::connect_retry_interval_ (default 2s). Each
    // retry re-issues the original Connect command with a freshly allocated
    // ConnectionID, going through the full process_connect_command() path.
    //
    // This mechanism is a temporary workaround pending WAL-based brokerless
    // pub/sub. In the pub/sub design, publishers write to the WAL regardless
    // of subscriber presence and there is no connection to establish, so the
    // rendezvous problem does not exist. The retry logic here should be
    // removed when direct TCP connections are replaced by pub/sub topics.
    outbound_manager_.retry_failed_connections([this]() { return allocate_connection_id(); });
}

void Reactor::check_for_exited_threads() {
    // No lock: threads_ changes only before the reactor runs and after its threads have been joined, and
    // this runs on the reactor thread while it runs (BUG-0129).
    for (auto& [name, thread] : threads_) {
        if (thread != nullptr) {
            auto state = thread->get_lifecycle_state().as_tag();
            if (state == ThreadLifecycleState::ShuttingDown) {
                auto rstate = lifecycle_.load(std::memory_order_acquire);
                if (rstate == ReactorLifecycleState::Running) {
                    shutdown("Thread " + name + " is shutting down, will terminate reactor");
                    return;
                }
            }
        }
    }
}

void Reactor::check_for_stuck_threads() {
    auto rstate = lifecycle_.load(std::memory_order_acquire);
    if (rstate != ReactorLifecycleState::Running) {
        return;
    }

    // No lock, as in check_for_exited_threads (BUG-0129).
    for (auto& [name, thread] : threads_) {
        if (thread != nullptr) {
            auto state = thread->get_lifecycle_state().as_tag();
            if (state == ThreadLifecycleState::Operational) {
                // Each time is loaded once, so that the comparison and the durations below agree with each
                // other however the thread moves on meanwhile.
                const HighResolutionClock::time_point started = thread->get_time_event_started();
                const HighResolutionClock::time_point finished = thread->get_time_event_finished();
                if (started <= finished) {
                    const auto duration = finished - started;
                    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(duration).count();
                    if (duration > config_.itc_maximum_inactivity_interval_) {
                        auto reason = fmt::format("Thread {} callback took too long, {} ms", thread->get_thread_name(), ms);
                        shutdown(reason);
                        return;
                    }
                } else {
                    const auto now = HighResolutionClock::now();
                    const auto duration = now - started;
                    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(duration).count();
                    if (duration > config_.itc_maximum_inactivity_interval_) {
                        auto reason = fmt::format("Thread {} callback appears to be stuck, duration [{} ms]", thread->get_thread_name(), ms);
                        shutdown(reason);
                        return;
                    }
                    PUBSUB_LOG(logger_, FwLogLevel::Debug, "Thread {} callback not finished yet, taken [{}] ms so far", thread->get_thread_name(), ms);
                }
            }
            // No thread is still initialising here: this runs from the housekeeping timer, which starts only once every
            // thread is operational, and a thread slow to get there is dealt with by initialize_threads, which gives up
            // after init_phase_timeout_.
        }
    }
}

ConnectionID Reactor::allocate_connection_id() {
    ConnectionID id = next_connection_id_;
    next_connection_id_ = ConnectionID(next_connection_id_.get_value() + 1);
    return id;
}

void Reactor::on_accept(InboundListener& listener) {
    const ConnectionID id = allocate_connection_id();
    inbound_manager_.on_accept(listener, id);
}

uint16_t Reactor::get_inbound_listener_port(int index) const {
    return inbound_manager_.get_listener_port(index);
}

void Reactor::record_look_for_work() {
    const int64_t now_ns = HighResolutionClock::now().time_since_epoch().count();
    if (last_look_for_work_ns_ != 0) {
        const int64_t since_last_ns = now_ns - last_look_for_work_ns_;
        if (since_last_ns >= 0) {
            reactor_lap_histogram_.observe(static_cast<double>(since_last_ns));
        }
    }
    last_look_for_work_ns_ = now_ns;
}

void Reactor::observe_receive_path(int64_t started_ns) {
    const int64_t elapsed_ns = HighResolutionClock::now().time_since_epoch().count() - started_ns;
    if (elapsed_ns >= 0) {
        reactor_receive_path_histogram_.observe(static_cast<double>(elapsed_ns));
    }
}

void Reactor::observe_send_path(int64_t started_ns, SendLatencyClass::SendLatencyClassTag latency_class) {
    const int64_t elapsed_ns = HighResolutionClock::now().time_since_epoch().count() - started_ns;
    if (elapsed_ns < 0) {
        return;
    }
    if (latency_class == SendLatencyClass::Waited) {
        reactor_waited_send_path_histogram_.observe(static_cast<double>(elapsed_ns));
    } else {
        reactor_routine_send_path_histogram_.observe(static_cast<double>(elapsed_ns));
    }
}

void Reactor::stop_polling_for_work() {
    // A sequentially consistent store, which on this processor carries a full barrier, so that
    // no later look at the queue can be run before other threads can see the flag go false. A
    // sender that saw "polling" a moment ago sent no wakeup; its command is found by the event
    // loop, which looks at the queue after this and before it can next sleep.
    polling_for_work_.store(false, std::memory_order_seq_cst);
}

int Reactor::poll_for_work(std::array<epoll_event, 64>& events, int64_t spin_ns, int32_t quiet_spins) {
    // Asking the kernel is what costs. It is around a microsecond, and it disturbs whatever
    // shares this physical core -- measured, a reactor asking flat out made its own application
    // thread nearly three times slower. Spinning quietly between asks costs about thirty
    // nanoseconds and disturbs nothing, while keeping the core just as awake.
    const int64_t deadline_ns = HighResolutionClock::now().time_since_epoch().count() + spin_ns;

    polling_for_work_.store(true, std::memory_order_seq_cst);

    while (lifecycle_.load(std::memory_order_acquire) == ReactorLifecycleState::Running) {
        // Commands first, and directly rather than through the wakeup descriptor. An application
        // thread's send is on the order path of every message the venue puts on a socket, and
        // while this loop is running there is nothing to wait for: the queue is one load away.
        if (!command_queue_.empty()) {
            // A bounded share, then on to the sockets. This reactor serves sockets, timers,
            // messages between threads and this queue, and the one thing it must not do is
            // spend all of its time on whichever source happens to be busiest. The bound is the
            // same as the number of epoll events taken in one go, so a pass of this loop gives
            // the queue no more attention than it gives the sockets.
            //
            // Whatever is left over is still there on the next pass, which is microseconds away.
            static_cast<void>(process_control_commands(commands_per_pass));
        }

        record_look_for_work();
        const int nfds = ::epoll_wait(epoll_fd_, events.data(), static_cast<int>(events.size()), 0);
        if (nfds != 0) {
            stop_polling_for_work();
            return nfds;
        }
        if (HighResolutionClock::now().time_since_epoch().count() >= deadline_ns) {
            stop_polling_for_work();
            return 0;
        }

        // Quiet spins, but looking at the command queue between each one. The queue is a load of
        // a line this thread already reads, with no system call and no kernel entry, so it costs
        // a fraction of what asking the kernel costs and can be afforded every time round. That
        // is what takes the delay in noticing a send from the interval between two epoll calls
        // down to the length of one spin.
        for (int32_t spin = 0; spin < quiet_spins; ++spin) {
            cpu_relax();
            if (!command_queue_.empty()) {
                break;
            }
        }
    }

    stop_polling_for_work();
    return 0;
}

void Reactor::set_spin_before_block(std::chrono::microseconds spin) {
    if (spin.count() < 0) {
        throw PreconditionAssertion("Reactor::set_spin_before_block: the time must not be negative", __FILE__, __LINE__);
    }
    const int64_t spin_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(spin).count();
    if (spin_before_block_ns_.exchange(spin_ns, std::memory_order_relaxed) == spin_ns) {
        return;
    }
    PUBSUB_LOG(logger_, FwLogLevel::Info, "Reactor: now looking for work for up to {}us before sleeping{}", spin.count(),
               spin_ns > 0 ? " -- this uses a core" : ", so the core is free while there is nothing to do");
}

void Reactor::event_loop() {
    std::array<epoll_event, 64> events{};

    register_command_latency_metrics();

    // Looking for work for a while before sleeping, where the configuration asks for it. What
    // this buys is not that work is noticed sooner but that the core never goes idle: an idle
    // core runs at a fraction of its speed for the first tens of microseconds after something
    // lands on it, and on this venue that was most of what a member waited for at low order
    // rates. See "Waiting for work" in docs/framework/threading.md.
    const int32_t quiet_spins = config_.quiet_spins_between_polls > 0 ? config_.quiet_spins_between_polls : 1;
    if (spin_before_block_ns_.load(std::memory_order_relaxed) > 0) {
        PUBSUB_LOG(logger_, FwLogLevel::Info, "Reactor: looking for work for up to {}us before sleeping, {} quiet spin(s) between looks -- this uses a core",
                   config_.spin_before_block.count(), quiet_spins);
    }

    while (lifecycle_.load(std::memory_order_acquire) == ReactorLifecycleState::Running) {
        stop_for_end_of_day_when_written();
        if (lifecycle_.load(std::memory_order_acquire) != ReactorLifecycleState::Running) {
            break;
        }
        // Read at every look, because set_spin_before_block can change it while the loop runs.
        const int64_t spin_ns = spin_before_block_ns_.load(std::memory_order_relaxed);
        int nfds = 0;
        if (spin_ns > 0) {
            nfds = poll_for_work(events, spin_ns, quiet_spins);
        }
        if (nfds == 0) {
            // Commands left over from a bounded share are work still to do, so the sockets and
            // timers are looked at without waiting, and the next share is taken if they have
            // nothing. Waiting here would leave those commands until something else woke the
            // reactor: the wakeup that announced them has already been read.
            const bool commands_left = !command_queue_.empty();
            record_look_for_work();
            // While a stop for the end of day waits, the loop looks again every few milliseconds, so that it notices
            // everything has been written even when nothing else wakes it.
            int wait_ms = -1;
            if (spin_ns > 0 || commands_left) {
                wait_ms = 0;
            } else if (end_of_day_stop_asked_.load(std::memory_order_acquire)) {
                wait_ms = 10;
            }
            nfds = ::epoll_wait(epoll_fd_, events.data(), static_cast<int>(events.size()), wait_ms);
            if (nfds == 0 && commands_left) {
                static_cast<void>(process_control_commands(commands_per_pass));
                continue;
            }
        }
        if (nfds == 0 && spin_ns > 0) {
            // Nothing after all that looking, and the lifecycle may have changed underneath.
            continue;
        }
        if (nfds == -1) {
            if (errno == EINTR) {
                continue;
            }
            PUBSUB_LOG(logger_, FwLogLevel::Error, "epoll_wait failed in Reactor::event_loop, errno {}", errno);
            break;
        }

        dispatch_events(nfds, events.data());
    }
    PUBSUB_LOG_STR(logger_, FwLogLevel::Info, "Event loop has finished");
}

void Reactor::register_command_latency_metrics() {
    if (command_latency_metrics_registered_) {
        return;
    }
    command_latency_metrics_registered_ = true;

    // The same bounds as itc_queue_latency_nanoseconds, deliberately: the two measure the two
    // halves of one hand-off, and they can only be added together or compared with each other
    // if a given duration falls in the same bucket in both.
    const std::vector<double> waited_buckets = {
        100.0,     250.0,     500.0,     1000.0,     2500.0,     5000.0,      10000.0,     25000.0,     50000.0,      100000.0,     250000.0,     500000.0,
        1000000.0, 2500000.0, 5000000.0, 10000000.0, 50000000.0, 100000000.0, 250000000.0, 500000000.0, 1000000000.0, 2500000000.0, 5000000000.0,
    };
    const char* const command_help =
        "Nanoseconds a command spent between an application thread enqueueing it and the reactor picking it up; scope says whether something waited for it";
    reactor_waited_command_latency_histogram_ =
        metrics_endpoint_.register_histogram("waited", "reactor_command_latency_nanoseconds", command_help, waited_buckets);
    reactor_routine_command_latency_histogram_ =
        metrics_endpoint_.register_histogram("routine", "reactor_command_latency_nanoseconds", command_help, waited_buckets);
    // The two scopes of each family must be given identical help text. Prometheus allows one
    // help string per metric family, and the endpoint refuses a second registration that
    // disagrees -- which is worth knowing because the refusal arrives as an exception out of the
    // event loop and shuts the component down. So the text describes both populations and the
    // scope label says which one a series holds.
    const char* const send_path_help = "Nanoseconds the reactor took to turn a send request into bytes on a socket; scope says whether something waited for it";
    reactor_waited_send_path_histogram_ = metrics_endpoint_.register_histogram("waited", "reactor_send_path_nanoseconds", send_path_help, waited_buckets);
    reactor_routine_send_path_histogram_ = metrics_endpoint_.register_histogram("routine", "reactor_send_path_nanoseconds", send_path_help, waited_buckets);
    reactor_receive_path_histogram_ = metrics_endpoint_.register_histogram(
        "reactor", "reactor_receive_path_nanoseconds", "Nanoseconds the reactor took to turn readable bytes into a message on an application thread's queue",
        waited_buckets);
    reactor_lap_histogram_ = metrics_endpoint_.register_histogram(
        "reactor", "reactor_lap_nanoseconds", "Nanoseconds between one look for work and the next, during which nothing is noticed", waited_buckets);
    reactor_command_latency_unstamped_counter_ = metrics_endpoint_.register_counter(
        "reactor", "reactor_command_latency_unstamped_total", "Commands picked up with no enqueue stamp, so excluded from reactor_command_latency_nanoseconds");
    command_queue_pools_added_gauge_ = metrics_endpoint_.register_gauge(
        "reactor", "reactor_command_queue_pools_added",
        "Pools added to the command queue since start, beyond those it started with; above zero means the queue was sized too small");
}

size_t Reactor::process_control_commands(size_t max_commands) {
    // A send for a connection that is still writing an earlier one waits in that connection's own
    // queue (WaitingSendQueue), so nothing here has to stop for it: the commands for every other
    // connection go on being taken.
    size_t dealt_with = 0;
    for (;;) {
        if (max_commands != 0 && dealt_with >= max_commands) {
            break;
        }
        auto maybe_command = command_queue_.dequeue();
        if (!maybe_command.has_value()) {
            break;
        }
        ++dealt_with;

        const ReactorControlCommand& command = maybe_command.value();

        // First act on the command, before anything is done with it, so the reading is the
        // wait and the wakeup and none of the reactor's own work. The same clock reading opens
        // the send path below, because the two meet exactly here: the wait ends and the
        // reactor's own work on the command begins.
        const int64_t picked_up_ns = HighResolutionClock::now().time_since_epoch().count();
        if (command.enqueued_ns_ != 0) {
            const int64_t waited_ns = picked_up_ns - command.enqueued_ns_;
            if (waited_ns >= 0) {
                // Two series, and they hold different populations rather than one holding a
                // subset of the other, so they can be added together and neither describes the
                // mixture.
                if (command.latency_class_ == SendLatencyClass::Waited) {
                    reactor_waited_command_latency_histogram_.observe(static_cast<double>(waited_ns));
                } else {
                    reactor_routine_command_latency_histogram_.observe(static_cast<double>(waited_ns));
                }
            }
        } else {
            reactor_command_latency_unstamped_counter_.increment();
        }

        PUBSUB_LOG(logger_, FwLogLevel::Debug, "Reactor process_control_commands picked up command {}", command.as_string());

        switch (command.as_tag()) {
            case ReactorControlCommand::CreateTimer:
                create_timer_fd(command.timer_id_, command.owner_thread_id_, command.timer_type_, command.waiting_ring_arming_number_);
                break;

            case ReactorControlCommand::StartTimer:
                start_timer_fd(command.owner_thread_id_, command.timer_id_, command.interval_, command.timer_arming_number_);
                break;

            case ReactorControlCommand::StopTimer:
                stop_timer_fd(command.owner_thread_id_, command.timer_id_);
                break;

            case ReactorControlCommand::Connect: {
                const ConnectionID id = allocate_connection_id();
                outbound_manager_.process_connect_command(command, id);
                break;
            }

            case ReactorControlCommand::ConnectNow: {
                static_cast<void>(outbound_manager_.connect_now(command.service_id_, [this]() { return allocate_connection_id(); }));
                break;
            }

            case ReactorControlCommand::Disconnect: {
                // What was asked to be sent before the close is written before it, as when each send was written at
                // once: the sends gathered so far in this pass go first (docs/framework/gathering_sends.md).
                outbound_manager_.write_gathered_sends();
                inbound_manager_.write_gathered_sends();
                const ConnectionID cid = command.connection_id_;
                if (!outbound_manager_.process_disconnect_command(cid)) {
                    if (!inbound_manager_.process_disconnect_command(cid)) {
                        PUBSUB_LOG(logger_, FwLogLevel::Warning, "Reactor::process_control_commands: unknown connection id {} for Disconnect", cid.get_value());
                    }
                }
                break;
            }

            case ReactorControlCommand::CloseAndReconnect: {
                // As for Disconnect: what was asked to be sent before the close is written before it.
                outbound_manager_.write_gathered_sends();
                inbound_manager_.write_gathered_sends();
                const ConnectionID cid = command.connection_id_;
                const std::string reason = "closed by the application thread, which asked for the service to be connected again";
                if (!outbound_manager_.process_close_and_reconnect_command(cid, reason)) {
                    // Already gone, closed by the peer or by an error, and in either case a new attempt is already
                    // scheduled. Nothing is wrong: the application asked for what has already happened.
                    PUBSUB_LOG(logger_, FwLogLevel::Debug, "Reactor::process_control_commands: connection id {} for CloseAndReconnect is already closed",
                               cid.get_value());
                }
                break;
            }

            case ReactorControlCommand::RequestWritableNotification: {
                const ConnectionID cid = command.connection_id_;
                if (!outbound_manager_.process_writable_notification_command(command)) {
                    if (!inbound_manager_.process_writable_notification_command(command)) {
                        PUBSUB_LOG(logger_, FwLogLevel::Warning, "Reactor::process_control_commands: unknown connection id {} for RequestWritableNotification",
                                   cid.get_value());
                    }
                }
                break;
            }

            case ReactorControlCommand::SendPdu: {
                SendDisposition disposition = outbound_manager_.process_send_pdu_command(command);
                if (disposition == SendDisposition::NoSuchConnection) {
                    disposition = inbound_manager_.process_send_pdu_command(command);
                }
                if (disposition == SendDisposition::NoSuchConnection) {
                    sends_to_gone_connections_.count_send(command.connection_id_.get_value());
                    command.allocator_->deallocate(command.slab_id_, command.pdu_chunk_ptr_);
                }
                // Not recorded when the send waits: its bytes go out when the sends before it on the
                // same connection are written, and the time it waits is the peer's, not the reactor's.
                // Recorded once the pass's gathered sends are written, which is when this one's bytes go out.
                if (disposition == SendDisposition::Started) {
                    if (sends_started_this_pass_.size() < sends_started_this_pass_.capacity()) {
                        sends_started_this_pass_.push_back(StartedSend{picked_up_ns, command.latency_class_});
                    } else {
                        observe_send_path(picked_up_ns, command.latency_class_);
                    }
                }
                break;
            }

            case ReactorControlCommand::SendRaw: {
                SendDisposition disposition = outbound_manager_.process_send_raw_command(command);
                if (disposition == SendDisposition::NoSuchConnection) {
                    disposition = inbound_manager_.process_send_raw_command(command);
                }
                if (disposition == SendDisposition::NoSuchConnection) {
                    sends_to_gone_connections_.count_send(command.connection_id_.get_value());
                    command.allocator_->deallocate(command.slab_id_, command.raw_chunk_ptr_);
                }
                if (disposition == SendDisposition::Started) {
                    observe_send_path(picked_up_ns, command.latency_class_);
                }
                break;
            }

            case ReactorControlCommand::CommitRawBytes: {
                const ConnectionID cid = command.connection_id_;
                if (!outbound_manager_.process_commit_raw_bytes(cid, command.bytes_consumed_)) {
                    if (!inbound_manager_.process_commit_raw_bytes(cid, command.bytes_consumed_)) {
                        // Expected whenever a connection closes while its thread is still handling what it read, so not a Warning.
                        PUBSUB_LOG(logger_, FwLogLevel::Debug, "Reactor::process_control_commands: connection {} had closed before its bytes were committed",
                                   cid.get_value());
                    }
                }
                break;
            }

            case ReactorControlCommand::DeliverRawBytesAgain: {
                const ConnectionID cid = command.connection_id_;
                if (!inbound_manager_.deliver_raw_bytes_again(cid) && !outbound_manager_.deliver_raw_bytes_again(cid)) {
                    PUBSUB_LOG(logger_, FwLogLevel::Warning, "Reactor::process_control_commands: unknown connection id {} for DeliverRawBytesAgain",
                               cid.get_value());
                }
                break;
            }

            case ReactorControlCommand::PauseReading: {
                const ConnectionID cid = command.connection_id_;
                if (!inbound_manager_.pause_reading(cid) && !outbound_manager_.pause_reading(cid)) {
                    PUBSUB_LOG(logger_, FwLogLevel::Warning, "Reactor::process_control_commands: unknown connection id {} for PauseReading", cid.get_value());
                }
                break;
            }

            case ReactorControlCommand::ResumeReading: {
                const ConnectionID cid = command.connection_id_;
                if (!inbound_manager_.resume_reading(cid) && !outbound_manager_.resume_reading(cid)) {
                    PUBSUB_LOG(logger_, FwLogLevel::Warning, "Reactor::process_control_commands: unknown connection id {} for ResumeReading", cid.get_value());
                }
                break;
            }

            case ReactorControlCommand::LimitMessagesWaiting: {
                const ConnectionID cid = command.connection_id_;
                if (!inbound_manager_.limit_messages_waiting(cid, command.messages_waiting_limit_) &&
                    !outbound_manager_.limit_messages_waiting(cid, command.messages_waiting_limit_)) {
                    PUBSUB_LOG(logger_, FwLogLevel::Warning, "Reactor::process_control_commands: unknown connection id {} for LimitMessagesWaiting",
                               cid.get_value());
                }
                break;
            }

            case ReactorControlCommand::ReadAgainAfterMessagesTaken: {
                // A connection torn down since its thread asked is not an error: its loss is on the thread's queue.
                const ConnectionID cid = command.connection_id_;
                static_cast<void>(inbound_manager_.read_again(cid) || outbound_manager_.read_again(cid));
                break;
            }
        }
    }

    // The sends asked for on each connection in this pass are written together, with one system call for each
    // connection where it allows (docs/framework/gathering_sends.md).
    outbound_manager_.write_gathered_sends();
    inbound_manager_.write_gathered_sends();
    observe_send_paths_of_this_pass();
    return dealt_with;
}

void Reactor::observe_send_paths_of_this_pass() {
    for (const StartedSend& started : sends_started_this_pass_) {
        observe_send_path(started.picked_up_ns, started.latency_class);
    }
    sends_started_this_pass_.clear();
}

void Reactor::dispatch_events(int nfds, epoll_event* events) {
    for (int i = 0; i < nfds; ++i) {
        const int fd = events[i].data.fd;
        if (fd == wake_fd_) {
            uint64_t dummy{0};
            while (::read(wake_fd_, &dummy, sizeof(dummy)) == sizeof(dummy)) {
                // drain the wake_fd
            }

            // A bounded share; the event loop takes whatever is left without waiting.
            static_cast<void>(process_control_commands(commands_per_pass));
            continue;
        }

        if (fd == signal_fd_) {
            // Drain all pending signals from the signalfd. Multiple SIGTERMs/SIGINTs
            // may have been queued; we handle them all but only act once.
            struct signalfd_siginfo sig_info {};
            while (::read(signal_fd_, &sig_info, sizeof(sig_info)) == static_cast<ssize_t>(sizeof(sig_info))) {
                if (sig_info.ssi_signo == SIGTERM || sig_info.ssi_signo == SIGINT) {
                    handle_sigterm_and_singint();
                }
            }
            continue;
        }

        // Check outbound connections first.
        {
            OutboundConnection* connection = outbound_manager_.find_by_fd(fd);
            if (connection != nullptr) {
                const uint32_t event = events[i].events;

                if (((event & EPOLLERR) != 0U) && connection->is_established()) {
                    // Error on an established connection. The manager tears it down AND schedules
                    // the reconnect: doing the first here and leaving the second to be remembered
                    // is what left a service disconnected for the life of the process (BUG-0078).
                    outbound_manager_.handle_socket_error(*connection);
                } else if (connection->is_connecting() && (((event & EPOLLOUT) != 0U) || ((event & EPOLLERR) != 0U))) {
                    // EPOLLOUT signals connect completion (success or failure).
                    // EPOLLERR on a connecting socket (e.g. ECONNREFUSED) also
                    // surfaces here -- delegate to on_connect_ready which calls
                    // finish_connect() to read the error and attempt the secondary
                    // endpoint if one is configured.
                    outbound_manager_.on_connect_ready(*connection);
                    if (outbound_manager_.find_by_fd(fd) == nullptr) {
                        continue;
                    }
                } else if (!connection->is_connecting() && !connection->is_established()) {
                    // TLS handshake in progress: TCP connect succeeded but the TLS
                    // handshake has not yet completed. Drive the handshake via
                    // on_data_ready (which calls protocol_handler->on_data_ready) for
                    // incoming server records, and via on_write_ready for any pending
                    // outbound ciphertext. EPOLLERR is routed through on_data_ready
                    // so that recv() returns the socket error and on_data_ready tears
                    // down the connection via the normal TLS error path.
                    if (((event & EPOLLOUT) != 0U) && connection->has_pending_send()) {
                        outbound_manager_.on_write_ready(*connection);
                        if (outbound_manager_.find_by_fd(fd) == nullptr) {
                            continue;
                        }
                    }
                    if ((event & (EPOLLIN | EPOLLERR)) != 0U) {
                        const int64_t readable_at_ns = HighResolutionClock::now().time_since_epoch().count();
                        outbound_manager_.on_data_ready(*connection);
                        observe_receive_path(readable_at_ns);
                    }
                } else if (connection->is_established()) {
                    if (((event & EPOLLOUT) != 0U) && connection->has_sends_to_write()) {
                        outbound_manager_.on_write_ready(*connection);
                        // on_write_ready() may have invoked the disconnect handler
                        // synchronously, destroying this connection. Check whether
                        // it still exists before touching it again.
                        //
                        // The taken branch is excluded from coverage: reaching it needs
                        // on_write_ready to fail and tear the connection down inside this
                        // very iteration, which two identical runs of the suite disagreed
                        // about. The guard itself is always evaluated and stays measured;
                        // only the escape is exempt, and it does nothing but leave.
                        if (outbound_manager_.find_by_fd(fd) == nullptr) {
                            continue; // LCOV_EXCL_LINE
                        }
                    }
                    if ((event & EPOLLIN) != 0U) {
                        const int64_t readable_at_ns = HighResolutionClock::now().time_since_epoch().count();
                        outbound_manager_.on_data_ready(*connection);
                        observe_receive_path(readable_at_ns);
                    }
                }
                continue;
            }
        }

        // Check inbound connections.
        {
            InboundConnection* connection = inbound_manager_.find_by_fd(fd);
            if (connection != nullptr) {
                const uint32_t event = events[i].events;

                if ((event & EPOLLERR) != 0U) {
                    int error = 0;
                    socklen_t length = sizeof(error);
                    ::getsockopt(fd, SOL_SOCKET, SO_ERROR, &error, &length);
                    const std::string reason =
                        fmt::format("socket error on inbound connection from '{}': {}", connection->peer_description(), StringUtils::get_error_string(error));
                    inbound_manager_.teardown_connection(connection->id(), reason, DeliverLostEventFlag{DeliverLostEventFlag::DeliverLostEvent});
                } else {
                    if (((event & EPOLLOUT) != 0U) && connection->has_sends_to_write()) {
                        inbound_manager_.on_write_ready(*connection);
                        // on_write_ready() may have invoked the disconnect handler
                        // synchronously, destroying this connection. Check whether
                        // it still exists before touching it again.
                        if (inbound_manager_.find_by_fd(fd) == nullptr) {
                            continue;
                        }
                    }
                    if ((event & EPOLLIN) != 0U) {
                        const int64_t readable_at_ns = HighResolutionClock::now().time_since_epoch().count();
                        inbound_manager_.on_data_ready(*connection);
                        observe_receive_path(readable_at_ns);
                    }
                }
                continue;
            }
        }

        // Check inbound listeners.
        {
            InboundListener* listener = inbound_manager_.find_listener_by_fd(fd);
            if (listener != nullptr) {
                on_accept(*listener);
                continue;
            }
        }

        // Fall through to generic event handlers (timers, etc.).
#ifdef PUBSUB_ITC_FW_THREAD_CHECKS
        handlers_owner_.check();
#endif
        auto handler_it = handlers_.find(fd);
        if (handler_it == handlers_.end()) {
            PUBSUB_LOG_STR(logger_, FwLogLevel::Info, "dispatch_events unknown fd, ignore defensively");
            continue;
        }
        handler_it->second->handle_event(events[i].events);
    }
}

void Reactor::handle_sigterm_and_singint() {
    PUBSUB_LOG_STR(logger_, FwLogLevel::Info, "Reactor::handle_sigterm_and_singint: SIGTERM/SIGINT received -- broadcasting Termination to all threads");

    // Broadcast Termination to all registered threads so each can perform
    // any necessary cleanup before the reactor shuts down.
    {
        const std::lock_guard<std::mutex> lock(thread_registry_mutex_);
        for (auto& [name, thread] : threads_) {
            if (thread != nullptr) {
                thread->enqueue(EventMessage::create_termination_event("SIGTERM received"));
            }
        }
    }

    shutdown("SIGTERM received");
}

} // namespaces

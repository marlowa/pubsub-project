#pragma once

// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

#include <sys/epoll.h>

#include <pubsub_itc_fw/ApplicationThread.hpp>
#include <pubsub_itc_fw/ConnectionID.hpp>
#include <pubsub_itc_fw/CpuPinning.hpp>
#include <pubsub_itc_fw/EventHandler.hpp>
#include <pubsub_itc_fw/EventType.hpp>
#include <pubsub_itc_fw/ExpandableSlabAllocator.hpp>
#include <pubsub_itc_fw/GaugeHandle.hpp>
#include <pubsub_itc_fw/IdleTimeoutFlag.hpp>
#include <pubsub_itc_fw/InboundConnectionManager.hpp>
#include <pubsub_itc_fw/InboundListener.hpp>
#include <pubsub_itc_fw/LockFreeMessageQueue.hpp>
#include <pubsub_itc_fw/NetworkEndpointConfiguration.hpp>
#include <pubsub_itc_fw/OutboundConnectionManager.hpp>
#include <pubsub_itc_fw/PreconditionAssertion.hpp>
#include <pubsub_itc_fw/PrometheusEndpoint.hpp>
#include <pubsub_itc_fw/ProtocolType.hpp>
#include <pubsub_itc_fw/PubSubItcException.hpp>
#include <pubsub_itc_fw/QuillLogger.hpp>
#include <pubsub_itc_fw/ReactorConfiguration.hpp>
#include <pubsub_itc_fw/ReactorControlCommand.hpp>
#include <pubsub_itc_fw/ReactorLifecycleState.hpp>
#include <pubsub_itc_fw/SendLatencyClass.hpp>
#include <pubsub_itc_fw/SendsToGoneConnections.hpp>
#include <pubsub_itc_fw/ServiceRegistry.hpp>
#include <pubsub_itc_fw/ThreadID.hpp>
#include <pubsub_itc_fw/ThreadLifecycleState.hpp>
#include <pubsub_itc_fw/ThreadLookupInterface.hpp>
#include <pubsub_itc_fw/TimerArmingNumber.hpp>
#include <pubsub_itc_fw/TimerHandler.hpp>
#include <pubsub_itc_fw/TimerID.hpp>
#include <pubsub_itc_fw/TlsListenerConfiguration.hpp>
#ifdef PUBSUB_ITC_FW_THREAD_CHECKS
#include <pubsub_itc_fw/ThreadConfinementCheck.hpp>
#endif

namespace pubsub_itc_fw {

// Forward declaration -- full definition in CpuRegistry.hpp, included only by Reactor.cpp.
class CpuRegistry;

/** @ingroup reactor_subsystem */

/**
 * @brief The main class for the reactor framework, orchestrating the event loop,
 * managing handlers, and controlling application threads.
 *
 * The Reactor owns all ApplicationThread instances, manages epoll-registered
 * EventHandlers, drives the timer lifecycle, and processes ReactorControlCommands
 * from application threads. All socket I/O is performed exclusively on the
 * reactor thread.
 *
 * Inbound and outbound connection management is fully delegated to
 * InboundConnectionManager and OutboundConnectionManager respectively. The
 * Reactor inherits ThreadLookupInterface so that both managers can deliver
 * EventMessages to ApplicationThreads without depending on the Reactor class
 * directly.
 *
 * The ServiceRegistry supplied at construction is used by the
 * OutboundConnectionManager to resolve logical service names to their primary
 * and secondary network endpoints when processing Connect commands.
 */
class Reactor : public ThreadLookupInterface {
  public:
    /**
     * @brief Destroys the Reactor instance, closing the epoll file descriptor.
     *
     * Expects all threads to have been joined by shutdown() before it is called.
     */
    ~Reactor() override;

    /**
     * @brief Constructs a Reactor.
     *
     * @param[in] reactor_configuration Configuration controlling event loop behaviour,
     *                                  timeouts, and HA topology.
     * @param[in] service_registry      Registry mapping logical service names to their
     *                                  primary and secondary network endpoints. Used to
     *                                  resolve Connect commands. Must outlive this Reactor.
     * @param[in] logger                Logger instance. Must outlive this Reactor.
     */
    Reactor(const ReactorConfiguration& reactor_configuration, const ServiceRegistry& service_registry, QuillLogger& logger);

    /**
     * @brief Starts the reactor's event loop.
     *
     * @return The status a component's main returns: 0 for a stop that was asked for; stopped_for_the_end_of_day_status for
     *         the end of the trading day; stopped_for_a_failure_status for a failure -- threads that did not start, a thread
     *         that died of an exception, an exception that escaped the event loop, or shutdown_for_a_failure().
     */
    int run();

    /**
     * @brief Changes how long the reactor looks for work before sleeping, while it runs.
     *
     * For a component whose need changes with its role: a matching engine that leads is on the order path and keeps
     * looking, and one that stands by sleeps so as not to hold a core. Takes effect at the reactor's next look for
     * work; a reactor already asleep keeps sleeping until something wakes it. Safe to call from any thread.
     *
     * @param[in] spin How long to look before sleeping; zero means sleep at once. See ReactorConfiguration::spin_before_block.
     */
    void set_spin_before_block(std::chrono::microseconds spin);

    /**
     * @brief How long the reactor now looks for work before sleeping.
     * @return The time last given to set_spin_before_block, or the configured time if it has not been called.
     */
    [[nodiscard]] std::chrono::microseconds spin_before_block() const {
        return std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::nanoseconds{spin_before_block_ns_.load(std::memory_order_relaxed)});
    }

    /**
     * @brief Initiates a graceful shutdown of the reactor and all threads.
     *
     * @param[in] reason The reason for the shutdown.
     */
    void shutdown(const std::string& reason);

    /// The status run() returns once the reactor has stopped for a failure (shutdown_for_a_failure()), and which a
    /// component's `main` returns, as for a refusal to start.
    static constexpr int stopped_for_a_failure_status = 1;

    /**
     * @brief Stops the reactor and all threads because the component cannot go on, as shutdown() does, except that
     *        run() then returns stopped_for_a_failure_status, so that whatever started the component sees it failed.
     *
     * For a fault found while the component runs that it must not run with, such as a table it needs locked into memory
     * that could not be (docs/venue/the_sequencer_holds_its_memory_from_the_start.md). The caller logs the fault first.
     * A shutdown already asked for, for any other reason, stands, and run() returns what it would have. Any thread may
     * call it.
     *
     * @param[in] reason The reason for the shutdown.
     */
    void shutdown_for_a_failure(const std::string& reason);

    /// The status run() returns once the reactor has stopped for the end of the trading day, and which a component's
    /// `main` returns: `scripts/launch.py` then archives the component's files instead of starting it again
    /// (docs/venue/start_and_end_of_day.md, section 4.2, decision 5).
    static constexpr int stopped_for_the_end_of_day_status = 3;

    /// How long a stop for the end of day waits for what is already asked to be sent to be written.
    static constexpr std::chrono::milliseconds end_of_day_stop_limit{2000};

    /**
     * @brief Stops the reactor for the end of the trading day, once it has written what it has already been asked to
     *        send; run() then returns stopped_for_the_end_of_day_status.
     *
     * The reactor goes on until no command is waiting for it and no connection has anything left to write, so that a
     * component's last messages, such as its report that it has stopped or a member's logout, are not lost; or until
     * end_of_day_stop_limit has passed, when it stops with a Warning saying what was left. Any thread may call it.
     *
     * A shutdown already asked for, for any other reason, stands, and run() returns what it would have. One asked for
     * while this one waits stops the reactor at once, and run() still returns stopped_for_the_end_of_day_status: the day
     * has ended either way.
     */
    void shutdown_for_end_of_day(const std::string& reason);

    /**
     * @brief Says that the trading day has ended, so that the other components leaving, and connections to them that
     *        cannot be made again, are expected, and are logged at Info rather than Warning
     *        (docs/venue/start_and_end_of_day.md, section 4.4, item 5). Callable from any thread; applied on the
     *        reactor's thread at its next look for work. shutdown_for_end_of_day() implies it.
     */
    void note_the_day_has_ended();

    /**
     * @brief Handles a SIGTERM signal, broadcasting Termination to all threads
     *        and initiating a graceful reactor shutdown.
     *
     * Called exclusively from the reactor thread when the signalfd registered
     * in the constructor becomes readable. SIGTERM is blocked on all threads
     * via pthread_sigmask in the constructor so it is never delivered directly
     * to any thread -- it arrives only through the signalfd epoll path.
     *
     * May also be called programmatically (e.g. from tests) to simulate a
     * SIGTERM without sending an actual signal.
     */
    void handle_sigterm_and_singint();

    /**
     * @brief Registers an event handler with the reactor's event loop.
     * @param[in] handler A pointer to the handler to register.
     */
    void register_handler(std::unique_ptr<EventHandler> handler);

    /**
     * @brief Deregisters an event handler by its file descriptor, and destroys it.
     *
     * The handler owns the descriptor and closes it when it is destroyed; this does not close it again.
     *
     * @param[in] fd The file descriptor of the handler to deregister.
     */
    void deregister_handler(int fd);

    /**
     * @brief Registers an application thread with the reactor.
     *
     * Must only be called before Reactor::run(). Thread registration is not
     * allowed once the reactor is running.
     *
     * All registry structures (threads_, threads_by_thread_id_, fast_path_threads_)
     * are updated atomically under thread_registry_mutex_.
     *
     * @param[in] thread A shared pointer to the application thread.
     */
    void register_thread(const std::shared_ptr<ApplicationThread>& thread);

    /**
     * @brief Registers a TCP listener that accepts inbound connections.
     *
     * Must be called before Reactor::run(). The reactor binds and listens on the
     * given address during initialisation, and routes all inbound data from
     * accepted connections to the specified ApplicationThread.
     *
     * A listener may accept multiple concurrent peer connections. Each accepted
     * connection has its own ConnectionID, and its events are routed to the
     * specified ApplicationThread. Applications that require a point-to-point
     * link must enforce that limit themselves.
     *
     * Protocol type:
     *   Pass ProtocolType::FrameworkPdu (the default) for connections carrying
     *   framework PDUs. Pass ProtocolType::RawBytes for connections carrying
     *   foreign or alien byte streams; in that case raw_buffer_capacity sets the
     *   minimum size of the MirroredBuffer allocated per accepted connection.
     *
     * @param[in] address             The address and port to listen on.
     * @param[in] target_thread_id    The ThreadID to receive ConnectionEstablished,
     *                                data, and ConnectionLost events.
     * @param[in] protocol_type       Handler strategy for accepted connections.
     *                                Defaults to FrameworkPdu.
     * @param[in] raw_buffer_capacity Minimum MirroredBuffer size in bytes for
     *                                RawBytes listeners. Ignored for FrameworkPdu.
     * @param[in] idle_timeout        IdleTimeoutFlag::UseIdleTimeout (default) or
     *                                IdleTimeoutFlag::BypassIdleTimeout for listeners that
     *                                serve long-lived connections without heartbeats.
     * @pre Must be called before run(). Violating this throws PreconditionAssertion.
     */
    void register_inbound_listener(NetworkEndpointConfiguration address, ThreadID target_thread_id,
                                   ProtocolType protocol_type = ProtocolType{ProtocolType::FrameworkPdu}, int64_t raw_buffer_capacity = 0,
                                   IdleTimeoutFlag idle_timeout = IdleTimeoutFlag{IdleTimeoutFlag::UseIdleTimeout});

    /**
     * @brief Registers a TLS-protected inbound listener.
     *
     * Convenience wrapper over register_inbound_listener for
     * ProtocolType::TlsRawBytes listeners. The TlsListenerConfiguration
     * carries the certificate and key paths that the Reactor loads during
     * initialisation to build a shared TlsContext for accepted connections.
     *
     * Must be called before run().
     *
     * @param[in] address             The address and port to listen on.
     * @param[in] target_thread_id    The ThreadID to receive connection events.
     * @param[in] raw_buffer_capacity Minimum MirroredBuffer size in bytes.
     * @param[in] tls_config          Certificate and key paths.
     * @pre Must be called before run(). Violating this throws PreconditionAssertion.
     */
    void register_inbound_tls_listener(NetworkEndpointConfiguration address, ThreadID target_thread_id, int64_t raw_buffer_capacity,
                                       TlsListenerConfiguration tls_config);

    // Note: finished here means either fully shutdown or shutdown in progress.
    bool is_finished() const {
        auto state = lifecycle_.load(std::memory_order_acquire);
        return state != ReactorLifecycleState::Running && state != ReactorLifecycleState::NotStarted;
    }

    void route_message(ThreadID target_id, EventMessage message);

    /**
     * @brief Called by dispatch_events() when EPOLLIN fires on a listening socket fd.
     *
     * The Reactor's epoll dispatch loop uses InboundConnectionManager::find_listener_by_fd()
     * to identify the listener, then calls this method directly. Allocates a ConnectionID
     * and delegates to InboundConnectionManager::on_accept().
     *
     * @param[in] listener The InboundListener whose listening socket became readable.
     */
    void on_accept(InboundListener& listener);

    bool is_initialized() const {
        return initialization_complete_.load(std::memory_order_acquire);
    }

    bool is_running() const {
        return lifecycle_.load(std::memory_order_acquire) == ReactorLifecycleState::Running;
    }

    /**
     * @brief Makes a timer's descriptor, unarmed, and waits for it from now on.
     * @param[in] timer_id        The timer's number, from the owning thread's block (timers_in_a_block).
     * @param[in] owner_thread_id The thread that created the timer, and is told when it rings.
     * @param[in] type            Whether the timer is one-off or recurring.
     * @param[in] waiting_ring_arming_number Where the owning thread keeps the arming number of a ring of this timer
     *                            waiting in its queue; it must outlive the timer. Null only for the reactor's own
     *                            housekeeping timer, whose rings the reactor handles itself and never queues.
     *
     * Allocates and makes system calls, so it is done while the owning thread initialises
     * (ApplicationThread::create_timer), or when the reactor is made, for its housekeeping timer. Only the reactor thread
     * calls it once the reactor runs. Throws PreconditionAssertion if a timer of that number exists.
     */
    void create_timer_fd(TimerID timer_id, ThreadID owner_thread_id, TimerType type, WaitingRingArmingNumber* waiting_ring_arming_number);

    /**
     * @brief Arms a timer's descriptor: one system call, no lock and no allocation.
     * @param[in] owner_thread_id The thread asking, which must be the timer's owner.
     * @param[in] timer_id        The timer.
     * @param[in] interval        How long until it rings, and for a recurring timer how often after that.
     * @param[in] arming_number   The number the owning thread gave this start, put on each ring.
     *
     * A timer the reactor no longer holds, because its thread has finished, is ignored. Throws PreconditionAssertion if
     * the timer belongs to another thread.
     */
    void start_timer_fd(ThreadID owner_thread_id, TimerID timer_id, std::chrono::microseconds interval, TimerArmingNumber arming_number);

    /**
     * @brief Disarms a timer's descriptor: one system call, no lock and no allocation.
     * @param[in] owner_thread_id The thread asking, which must be the timer's owner.
     * @param[in] timer_id        The timer.
     *
     * A timer the reactor no longer holds is ignored. Throws PreconditionAssertion if the timer belongs to another
     * thread.
     */
    void stop_timer_fd(ThreadID owner_thread_id, TimerID timer_id);

    /// The timer @p timer_id, or nullptr if the reactor no longer holds it. Throws PreconditionAssertion if it is not
    /// @p owner_thread_id's.
    TimerHandler* find_timer_of(ThreadID owner_thread_id, TimerID timer_id);

    /**
     * @brief Closes the descriptors of every timer @p owner_thread_id created, when the thread or the reactor finishes.
     *
     * Called by the reactor thread alone.
     */
    void cancel_all_timer_fds_for_thread(ThreadID owner_thread_id);

    void enqueue_control_command(ReactorControlCommand command);

    void on_housekeeping_tick();

    // Resolve a service name to its ServiceID via the registry (invalid if unknown).
    // Called from application threads by connect_to_service to keep the service
    // name off the control-command queue; the registry is read-only after setup.
    [[nodiscard]] ServiceID resolve_service(const std::string& name) const;

    QuillLogger& get_logger() {
        return logger_;
    }

    /**
     * @brief This process's metrics.
     *
     * Applications register their metrics through this during startup and keep the
     * returned handles. The Reactor owns it because every such handle points into the
     * endpoint's registry and must not outlive it.
     *
     * Usable before run(): registration works whether or not the listener has started, and
     * whether or not metrics are enabled at all. See docs/operations/metrics.md.
     */
    PrometheusEndpoint& metrics() {
        return metrics_endpoint_;
    }

    /**
     * @brief The largest message payload, in bytes, this process sends or receives.
     * @return ReactorConfiguration::largest_message_bytes, as the reactor was configured.
     */
    size_t largest_message_bytes() const {
        return config_.largest_message_bytes;
    }

    /**
     * @brief Returns the inbound slab allocator.
     *
     * ApplicationThreads use this to deallocate inbound PDU payload chunks
     * after processing FrameworkPdu messages.
     */
    ExpandableSlabAllocator& inbound_slab_allocator() {
        return inbound_slab_allocator_;
    }

    ThreadLifecycleState::Tag get_thread_state(ThreadID id) const;

    /**
     * @brief Returns a non-owning pointer to the ApplicationThread with the given
     *        ThreadID, or nullptr if no such thread is registered.
     *
     * Implements ThreadLookupInterface. Safe without locking under the reactor
     * lifecycle model: fast_path_threads_ is written only during initialisation
     * and shutdown, and read only while running.
     *
     * @param[in] id The ThreadID to look up.
     * @return A non-owning pointer to the thread, or nullptr if not found.
     */
    [[nodiscard]] ApplicationThread* get_fast_path_thread(ThreadID id) const override;

    // Made public for unit test purposes only.
    void finalize_threads_after_shutdown();

    /**
     * @brief Whether shutdown had to abandon a thread that would not stop.
     *
     * `finalize_threads_after_shutdown()` gives each thread `shutdown_timeout_` to join and, when
     * one will not, detaches it so that destruction cannot block. That is deliberate -- a rogue
     * thread cannot be joined and the alternative is hanging for ever -- but it leaves a thread
     * running with the process about to tear itself down around it.
     */
    [[nodiscard]] bool abandoned_a_thread() const {
        return abandoned_thread_ != nullptr;
    }

    /** @brief Whether an abandoned thread is STILL running, which is the dangerous case. */
    [[nodiscard]] bool abandoned_thread_still_running() const {
        // has_exited(), not is_running(). The latter reports the lifecycle state, which shutdown
        // sets to Terminated for every thread whether or not it stopped -- so it is false here even
        // for a thread still executing, and using it made this check inert. Found by the test that
        // asserts a stuck rogue is still running after shutdown.
        return abandoned_thread_ != nullptr && !abandoned_thread_->has_exited();
    }

    /**
     * @brief End the process now if shutdown abandoned a thread, rather than returning.
     *
     * Called by each component after `run()` returns. It does not return when a thread was
     * abandoned: it writes to stderr and calls `abort()`.
     *
     * **Why the process must not simply return.** Returning from `main()` runs the exit handlers,
     * which destroy objects with static lifetime -- Quill's logger state among them. An abandoned
     * thread is still executing, and the first such object it touches is gone. On 2026-08-21 a
     * sequencer died exactly this way: the main thread was in `__run_exit_handlers` while a worker
     * was in `process_message` loading a log level from an atomic that no longer existed. See
     * docs/bug_list.md, BUG-0057.
     *
     * **`abort()` rather than `_exit()`, for the diagnostic.** Neither runs static destructors, so
     * both avoid the crash. But an abort core contains the abandoned thread's own stack -- which
     * thread it was, and where it was stuck -- which is what makes the underlying cause findable.
     * `_exit()` would leave the next occurrence as invisible as that one was.
     *
     * **The message goes out with `write()`, not the logger.** Quill's production configuration is
     * asynchronous, so at this point the backend may not have drained and there is nothing
     * reliable to flush.
     *
     * **A timeout is not proof, so the thread is re-checked here.** `shutdown_timeout_` says how
     * long a thread was given, not whether it is still running now. Under a profiler everything is
     * slow -- callgrind by a factor of tens -- so a healthy thread can miss that deadline and then
     * finish moments later. Aborting on the earlier timeout alone would kill a sound venue at the
     * end of a profiling run and blame it for the profiler. This aborts only when the abandoned
     * thread is *still* running at the point the process would otherwise exit, which is exactly
     * when returning would be unsafe.
     *
     * A deliberate shutdown that stops cleanly never reaches any of this: nothing is recorded
     * unless a join actually timed out.
     *
     * Deliberately not called from `run()` itself. `ReactorTest` exercises the abandonment path on
     * purpose -- `RogueThreadBlocksInITCMessageReactorStillShutsDown` asserts that the reactor
     * shuts down despite a thread that ignores Termination -- and that remains true. What changes
     * is only what the *process* does afterwards, which a test never reaches.
     */
    void abort_if_thread_abandoned() const;
    void check_for_exited_threads();
    void check_for_stuck_threads();
    void dispatch_events(int nfds, epoll_event* events);

    /**
     * TEST SEAM: exists solely for unit tests to force lifecycle transitions
     * without running the full event loop. Must not be used by application code.
     */
    void set_lifecycle_state(ReactorLifecycleState::Tag state) {
        lifecycle_.store(state, std::memory_order_release);
    }

    /**
     * TEST SEAM: exists solely for unit tests to force lifecycle transitions
     * without running the full event loop. Must not be used by application code.
     */
    void set_initialization_complete(bool is_complete) {
        initialization_complete_.store(is_complete, std::memory_order_release);
    }

    /**
     * TEST SEAM: exposes the OutboundConnectionManager for unit tests that need
     * to drive its internals directly (e.g. injecting pending-send state and
     * calling teardown_connection without a running event loop). Must not be
     * used by application code.
     */
    OutboundConnectionManager& outbound_manager() {
        return outbound_manager_;
    }

    /**
     * TEST SEAM: exposes the InboundConnectionManager for unit tests that need
     * to drive its internals directly (e.g. accepting a connection, stashing a
     * blocked send and calling teardown_connection without a running event
     * loop). Must not be used by application code.
     */
    InboundConnectionManager& inbound_manager() {
        return inbound_manager_;
    }

    /**
     * TEST SEAM: returns the OS-assigned port number for the inbound listener
     * registered at the given zero-based index. Listeners are indexed in the
     * order they were registered via register_inbound_listener().
     *
     * Valid only after the reactor has been initialized (is_initialized() == true).
     * Returns 0 if the port cannot be determined.
     *
     * @pre index must be in range. Violating this throws PreconditionAssertion.
     */
    [[nodiscard]] uint16_t get_inbound_listener_port(int index) const;

    /**
     * @brief Returns the human-readable reason why the reactor shut down.
     *
     * Meaningful only after the reactor has left ReactorLifecycleState::Running.
     * May be empty if shutdown has not yet been requested.
     *
     * @return A copy of the shutdown reason string.
     */
    std::string get_shutdown_reason() const;

    /**
     * @brief How many hot-path cores this component needs: one for the reactor's thread, and one for each
     *        registered application thread that does not stay on the background cores.
     *
     * Extra threads an application thread starts are not counted: they are background by default.
     */
    [[nodiscard]] size_t hot_path_threads_needed() const;

  private:
    std::atomic<ReactorLifecycleState::Tag> lifecycle_{ReactorLifecycleState::NotStarted};
    [[nodiscard]] bool initialize_threads();

    /**
     * @brief Looks for work for a while without sleeping, and reports what it found.
     *
     * @param[in,out] events      Where any events found are written, as epoll_wait fills them.
     * @param[in] spin_ns         How long to keep looking before giving up, in nanoseconds.
     * @param[in] quiet_spins     Quiet spins between two looks at the sockets.
     * @return The number of events found, or 0 if the time ran out with nothing to do.
     *
     * Only called when the configuration asks for it. See ReactorConfiguration::spin_before_block
     * for what it buys, what it costs, and when it is worth having.
     */
    int poll_for_work(std::array<epoll_event, 64>& events, int64_t spin_ns, int32_t quiet_spins);

    void event_loop();
    bool wait_for_all_threads(const std::function<bool(const ApplicationThread&)>& predicate, const std::string& phase_name);
    void broadcast_reactor_event(EventType::EventTypeTag tag);

    /**
     * @brief Registers the command-latency metrics, once, before the event loop starts.
     *
     * Kept out of the constructor because a component decides whether metrics are enabled at
     * all through its configuration, and registration is cheap but not free.
     */
    void register_command_latency_metrics();

    /**
     * @brief Leaves the polling state.
     *
     * Called on every path out of poll_for_work. Clearing the flag is the first part of the
     * reactor's half of the handshake described on polling_for_work_; the second, looking at the
     * queue, is done by event_loop before it can next sleep.
     */
    void stop_polling_for_work();

    /**
     * @brief Records that the reactor is about to look for work, and how long since it last did.
     *
     * Called immediately before every epoll_wait, in both the polling loop and the sleeping one,
     * so that the interval covers the gap during which nothing could be noticed.
     */
    void record_look_for_work();

    /** @brief Records how long the reactor spent turning readable bytes into a queued message.
     *  @param[in] started_ns When the reactor began dealing with the readable descriptor. */
    void observe_receive_path(int64_t started_ns);

    /** @brief Records how long the reactor spent turning a send request into bytes on a socket.
     *  @param[in] started_ns When the reactor picked the command off the queue.
     *  @param[in] latency_class Whether something waits for this send to arrive. */
    void observe_send_path(int64_t started_ns, SendLatencyClass::SendLatencyClassTag latency_class);
    // Records the send path of each send started in this pass, now that the pass's gathered sends have been written: a
    // send is written at the end of the pass it was asked for in, so its path ends there (docs/framework/gathering_sends.md).
    void observe_send_paths_of_this_pass();
    // When each send started in this pass was picked up, and its kind, at most one for each command of the pass. Reserved
    // when the reactor is made, so that it does not allocate on the order path.
    struct StartedSend {
        int64_t picked_up_ns{0};
        SendLatencyClass::SendLatencyClassTag latency_class{};
    };
    std::vector<StartedSend> sends_started_this_pass_;

    /**
     * @brief Carries out commands an application thread has asked for.
     *
     * @param[in] max_commands The most to deal with before returning, or zero for as many as
     *                         there are.
     *
     * The bound exists for fairness. This reactor is the only thread serving several sources of
     * work at once: bytes arriving on sockets, some of them whole messages and some of them
     * fragments of one; messages between threads; timers; and this queue. An application thread
     * that asks for sends faster than they can be carried out would, with no bound, keep this
     * function running and leave the sockets unread for as long as it kept asking. A bound
     * returns to the caller with commands still queued, and the caller goes back to the other
     * sources before coming here again.
     *
     * Every call in the event loop passes a bound, including the one made when the wakeup
     * descriptor fires. A send to a connection that is still writing an earlier one costs almost
     * nothing, because it only joins that connection's queue of waiting sends, so an application
     * thread sending to a peer that has stopped reading can keep the queue full indefinitely.
     * Unbounded, this function would then never return, and the reactor would neither write to
     * the connections whose sockets have room nor fire its timers. The event loop takes what is
     * left over on its next pass, without waiting.
     *
     * @return How many commands were dealt with. Every command taken is dealt with: a send that
     *         cannot be written at once waits in its connection's own queue.
     */
    size_t process_control_commands(size_t max_commands = 0);

    /**
     * @brief Promote the reactor thread and registered ApplicationThreads onto
     *        this component's dedicated cores.
     *
     * Called from initialize_threads() after all threads have reached the
     * Started state. Cores are not negotiated here: deploy.py allocated them and
     * wrote them to the machine-wide layout file, which this reads.
     *
     * The process is already masked to the background pool by the time this
     * runs, so every thread starts in the background tier and this promotes the
     * few that were allocated cores. Threads registered through
     * register_extra_thread() are deliberately left where they are, and the
     * Quill backend is pinned explicitly to a background core.
     *
     * Only called when ReactorConfiguration::cpu_pinning_enabled is true.
     *
     * @return false when pinning was asked for and cannot be honoured -- the
     *         layout is unconfigured, unreadable, describes hardware that is no
     *         longer present, or allocates fewer cores than this component
     *         actually registered. All of those abort startup, because a
     *         latency-critical component running under a layout that does not
     *         match reality is worse than one that does not run. A component the
     *         layout deliberately demoted is not a failure: it runs entirely in
     *         the background tier and this returns true.
     */
    [[nodiscard]] bool pin_registered_threads();

    // Starts the scrape listener, or logs and does nothing when metrics are disabled.
    // Called from run() after the CPU layout has been applied; see the note there.
    [[nodiscard]] bool start_metrics_endpoint();

    /**
     * @brief Check the component's declared hot-path thread count against reality.
     *
     * deploy.py sized this component's core allocation from the constant the
     * binary reports through --hot-path-thread-count. That constant is declared
     * by hand next to the registrations, so it can drift from them. Here, at
     * startup, both numbers are finally known and can be compared.
     *
     * @param[in] allocated_core_count Cores the layout file gave this component.
     * @return true and an empty string when the allocation covers what was
     *         registered; false and an explanation otherwise.
     */
    [[nodiscard]] std::tuple<bool, std::string> verify_hot_path_thread_count(size_t allocated_core_count) const;

    /**
     * @brief Allocates the next ConnectionID from the shared monotonic counter.
     *
     * Called by on_accept() and process_connect_command() before delegating to
     * the respective manager. Keeping the counter here ensures the ID space is
     * unified across inbound and outbound connections without coupling the
     * managers to each other.
     */
    [[nodiscard]] ConnectionID allocate_connection_id();

    /**
     * @brief Creates an epoll file descriptor and returns it.
     *
     * Called from the constructor initialiser list so that epoll_fd_ holds
     * the real descriptor before InboundConnectionManager and
     * OutboundConnectionManager are constructed. Both managers store epoll_fd_
     * by value, so they must receive the final descriptor, not the -1 sentinel.
     *
     */
    [[nodiscard]] static int create_epoll_fd();

    /**
     * @brief Blocks SIGTERM on the calling thread and creates a signalfd for it.
     *
     * Must be called on the main thread before any ApplicationThreads are
     * spawned so that all threads inherit the blocked signal mask. The returned
     * fd is registered with epoll by the constructor so that SIGTERM is
     * delivered to the reactor thread as a normal readable event, with no C
     * signal handler or global state required.
     */
    [[nodiscard]] static int create_signal_fd();

    std::atomic<bool> initialization_complete_{false};

    // Handler management: maps file descriptors to their EventHandlers.
    std::map<int, std::unique_ptr<EventHandler>> handlers_;
#ifdef PUBSUB_ITC_FW_THREAD_CHECKS
    // handlers_ is filled by the thread that builds the reactor, handed to the thread that runs it
    // when run() starts, and used by that thread alone from then on (principle F1).
    ThreadConfinementCheck handlers_owner_{"Reactor handlers"};
#endif

    // Every timer the reactor holds, by its number. The handler itself is owned by handlers_. Filled while threads
    // initialise, and read when a timer is started or stopped; only the reactor thread uses it once the reactor runs,
    // so no lock guards it (principle F2).
    std::unordered_map<TimerID, TimerHandler*> timers_by_id_;

    /**
     * Thread registry invariants:
     *
     * - threads_ owns the shared_ptr<ApplicationThread>.
     * - threads_by_thread_id_ provides ID-based lookup of the same shared_ptr.
     * - fast_path_threads_ provides a raw-pointer fast-path for routing.
     *
     * All three structures are mutated only during initialisation and shutdown,
     * always under thread_registry_mutex_. During steady-state running they are
     * read-only, which guarantees fast_path_threads_ never contains dangling pointers.
     * So the paths that run during the day read them without the lock: routing a
     * message (route_message) and the reactor's once-a-second checks for exited and
     * stuck threads. The lock is taken only where the structures are changed, at
     * start-up and shutdown, and by the few start-up and shutdown paths that walk
     * them (principle F2 in docs/design_principles.md, BUG-0129).
     */
    mutable std::mutex thread_registry_mutex_;

    std::map<std::string, std::shared_ptr<ApplicationThread>> threads_;
    std::map<ThreadID, std::shared_ptr<ApplicationThread>> threads_by_thread_id_;

    /**
     * Fast-path routing: non-owning raw pointers.
     * Written only during initialisation and shutdown.
     * Read only during steady-state running.
     * Safe without locking under the reactor lifecycle model.
     */
    std::unordered_map<ThreadID, ApplicationThread*> fast_path_threads_;

    /**
     * command_queue_ is backed by ExpandablePoolAllocator and cannot overflow.
     * It grows by allocating new pools as needed. No fixed capacity exists.
     */
    LockFreeMessageQueue<ReactorControlCommand> command_queue_;

    /**
     * @brief Whether this reactor is inside its polling loop and will find a command by itself.
     *
     * An application thread that wants the reactor to send something puts a command on
     * command_queue_ and then has to make sure the reactor looks. When the reactor is asleep in
     * epoll_wait the only way to do that is to write to its wakeup descriptor, which is a system
     * call on the sending thread and a second one on the reactor to drain it. When the reactor is
     * polling it is already going round a loop looking at that queue, so both system calls are
     * pure cost: the reactor would have found the command anyway.
     *
     * This flag is how the sender can tell. It is true only while the reactor is inside
     * poll_for_work, which only happens when the component is configured to poll.
     *
     * THE ORDERING THAT MAKES THIS SAFE. The danger is a command enqueued in the instant the
     * reactor stops polling: the sender sees "polling" and sends no wakeup, the reactor stops
     * looking, and the command sits there until something unrelated wakes the reactor. Both
     * sides therefore do two things in a fixed order with a full barrier between them.
     *
     *   The sender  puts the command on the queue, then reads this flag.
     *   The reactor clears this flag, then looks at the queue before it can next sleep.
     *
     * If the sender reads "polling", its read came before the reactor's clear, so its enqueue
     * came before it too, and the reactor's look afterwards finds the command. That look is made
     * by event_loop. When the polling loop found nothing, the event loop reads the queue before
     * deciding whether epoll_wait may wait, and takes the command without waiting. When the
     * polling loop found events, the next pass looks at the queue first: in the polling loop if
     * the reactor still polls, or in the same way as above if it no longer does. If the sender
     * reads "not polling" it writes the wakeup as it always did. There is no third case. The
     * barriers are what rule out the processor reordering either pair, and a plain acquire and
     * release pair would not: what has to be prevented is a store followed by a load moving past
     * each other, which is the one reordering x86 allows.
     */
    std::atomic<bool> polling_for_work_{false};

#if defined(__SANITIZE_THREAD__)
    /// In ThreadSanitizer builds only, the variable whose read-modify-write stands in for the fence in
    /// enqueue_control_command, which ThreadSanitizer cannot model.
    std::atomic<int> fence_stand_in_for_thread_sanitizer_{0};
#endif

    /**
     * @brief How long a command waited between an application thread enqueueing it and this
     *        reactor picking it up.
     *
     * This is the outward half of a component's inter-thread hand-off. An application thread
     * that wants to send anything does not touch the socket: it puts a command on the queue
     * above and wakes this reactor, and the reactor does the writing. The time in between is
     * on the order path of every message the venue sends and was not measured anywhere until
     * this histogram existed.
     *
     * Read it with itc_queue_latency_nanoseconds, which measures the inward half -- a message
     * arriving at an application thread. A message crossing from one component to the next
     * pays both, plus the socket in between, so neither figure is a whole hand-off.
     *
     * Registered under the scope "reactor" rather than under a thread's scope, because one
     * reactor serves every application thread in the process and the command carries no record
     * of which thread sent it. In the components on the order path one thread sends nearly all
     * of the commands, so the distribution is that thread's; in a process where that is not
     * true, this pools them.
     *
     * For commands something waits for (SendLatencyClass::Waited); scope label `waited`.
     */
    HistogramHandle reactor_waited_command_latency_histogram_;

    /** @brief As reactor_waited_command_latency_histogram_, for routine commands nothing waits
     *  for; scope label `routine`. */
    HistogramHandle reactor_routine_command_latency_histogram_;

    /**
     * @brief How long between one look for work and the next.
     *
     * The reactor notices nothing between two calls to epoll_wait. Bytes that arrive just after
     * one call wait until the following one, so this interval sets the delay before a message
     * from another process is even seen, and on average a message waits half of it. It is the
     * one part of the journey between two components that no other measurement covers: the
     * hand-offs at each end are measured, the socket is a known cost, and this is what is left.
     *
     * It is not a measure of how busy the reactor is, although a busy reactor has a longer one.
     * A lap includes whatever the reactor did with what the previous look returned, so a single
     * long lap may be one slow piece of work rather than a backlog.
     */
    HistogramHandle reactor_lap_histogram_;

    /** @brief When this reactor last looked for work, for the histogram above. Zero until the
     *  first look, whose interval is meaningless and is not recorded. */
    int64_t last_look_for_work_ns_{0};

    /**
     * @brief How long the reactor takes to turn a send request into bytes on a socket.
     *
     * From picking the command off the queue to the write returning. It is the reactor's own
     * work on the outbound path, and it sits between the two figures already measured: the wait
     * before the reactor picked the command up, and the wait at the far end before the receiving
     * application thread was given the message.
     *
     * A send the socket would not accept is not recorded. The bytes have not gone anywhere: the
     * command is stashed until the connection reports itself writable, and timing it as though
     * it had been written would report a fast send that never happened.
     *
     * For sends something waits for (SendLatencyClass::Waited); scope label `waited`.
     */
    HistogramHandle reactor_waited_send_path_histogram_;

    /** @brief As reactor_waited_send_path_histogram_, for routine sends nothing waits for:
     *  replication, subscriber streams, heartbeats and the rest; scope label `routine`. Kept
     *  apart so that neither series is the average of a mixture. */
    HistogramHandle reactor_routine_send_path_histogram_;

    /**
     * @brief How long the reactor takes to turn readable bytes into a queued message.
     *
     * From the socket being reported readable to the read and the framing being finished and the
     * message on an application thread's queue. It is the reactor's own work on the inbound path,
     * and it is the last unmeasured piece of the journey from one component to the next.
     *
     * The kernel's own transfer is not in this and never can be from inside one process. What
     * remains after this, the send path and the two queue waits are subtracted from a leg is the
     * socket, and that remainder is the check on the whole accounting: a loopback message costs
     * about four microseconds one way, so a remainder far from that means a measurement point is
     * in the wrong place.
     */
    HistogramHandle reactor_receive_path_histogram_;

    /**
     * @brief Commands picked up with no enqueue stamp, and so left out of the histogram above.
     *
     * A command built directly rather than through enqueue_control_command has a zero stamp.
     * Recording it would measure the time since the monotonic clock's epoch and put the whole
     * family into the overflow bucket, so it is counted here instead.
     */
    CounterHandle reactor_command_latency_unstamped_counter_;
    // The pools the command queue's allocator has added since start, set at each housekeeping tick (BUG-0127).
    GaugeHandle command_queue_pools_added_gauge_;

    /** @brief Whether the two members above have been registered yet. */
    bool command_latency_metrics_registered_{false};

    // Written once, by the caller that claims the shutdown, before the request is published in
    // lifecycle_; read only by a thread that has seen the request. See shutdown().
    // Reported at each housekeeping tick, one line for each connection, however many sends arrived for it.
    SendsToGoneConnections sends_to_gone_connections_;

    std::string shutdown_reason_;
    // Set by the caller that claims the shutdown, before the request is published, when it is for the end of the day.
    std::atomic<bool> stopped_for_the_end_of_day_{false};
    // Whether the shutdown claimed was one for a failure; published as stopped_for_the_end_of_day_ is.
    std::atomic<bool> stopped_for_a_failure_{false};
    // A stop for the end of day that is waiting for what has been asked to be sent to be written: claimed by the one
    // caller of shutdown_for_end_of_day() that counts, which writes the reason and the time and then publishes the request
    // with a release store; read by the reactor's thread after an acquire load.
    std::atomic<bool> end_of_day_stop_claimed_{false};
    std::atomic<bool> end_of_day_stop_asked_{false};
    // Set by note_the_day_has_ended() from any thread; read by the outbound manager as it logs a departure. Declared
    // before the managers, so that it exists when they are given it.
    std::atomic<bool> day_has_ended_{false};
    bool day_has_ended_passed_on_{false};
    std::string end_of_day_stop_reason_;
    std::chrono::steady_clock::time_point end_of_day_stop_asked_at_{};
    // On the reactor's thread, after each look for work: stops the reactor when a stop for the end of day is waiting and
    // everything asked to be sent is written, or its time has run out.
    void stop_for_end_of_day_when_written();
    // Wakes the reactor's thread if it is waiting for work.
    void wake_reactor_thread(const char* why);
    // Why the reactor is asked to stop: for the end of the trading day, or for anything else.
    enum class ShutdownKind : uint8_t { ordinary, end_of_day, failure };
    // Claims the shutdown, if no one has, and asks the event loop to finish.
    void request_shutdown(const std::string& reason, ShutdownKind kind);
    std::atomic<bool> shutdown_claimed_{false};

    // Set by finalize_threads_after_shutdown() when a join times out and the thread is detached.
    // The thread itself rather than its name, so that abort_if_thread_abandoned() can ask whether
    // it is still running rather than trusting a timeout that may only have measured a profiler.
    // Holding the shared_ptr also keeps the object alive while its detached thread still runs.
    std::shared_ptr<ApplicationThread> abandoned_thread_;

    /**
     * Monotonically increasing counter for ConnectionID assignment.
     * ConnectionID(0) is reserved as invalid; first real ID is 1.
     * Shared between inbound and outbound: the Reactor allocates the ID and
     * passes it into the appropriate manager as a parameter.
     */
    ConnectionID next_connection_id_{1};

    // Configuration and dependencies -- must precede slab allocators and managers
    // in declaration order so the constructor initialiser list is valid.
    ReactorConfiguration config_;

    // How long the event loop looks for work before sleeping, in nanoseconds. Starts as config_.spin_before_block and
    // may be changed by set_spin_before_block from another thread, so the loop reads it at every look.
    std::atomic<int64_t> spin_before_block_ns_{0};
    const ServiceRegistry& service_registry_;
    QuillLogger& logger_;

    // epoll_fd_ is initialised via create_epoll_fd() in the constructor initialiser
    // list. It must be declared after config_ and logger_ (which it does not depend
    // on directly) but -- critically -- before inbound_manager_ and outbound_manager_,
    // which receive it by value at construction time. Declaration order governs
    // initialisation order, so these ints sit here, just above the managers.
    int epoll_fd_{-1};
    int wake_fd_{-1};

    // signal_fd_ receives SIGTERM as a readable epoll event, avoiding any need
    // for a C signal handler or global state. SIGTERM is blocked on all threads
    // via pthread_sigmask in the constructor so it can only be consumed here.
    // Declared after epoll_fd_ (which it is registered with) and before the
    // managers so the initialiser list order is respected.
    int signal_fd_{-1};

    /**
     * Inbound slab allocator: used by PduParser to allocate receive buffers.
     * Payload bytes from the socket are read directly into slab chunks.
     * Slab size is configured via ReactorConfiguration::inbound_slab_size.
     * Declared after config_ so it can be initialised from config_ in the
     * constructor initialiser list.
     */
    ExpandableSlabAllocator inbound_slab_allocator_;

    /**
     * Manages all inbound TCP connections: listener registry, accept, read,
     * write, idle-timeout, and teardown. Declared after epoll_fd_,
     * inbound_slab_allocator_, config_, and logger_ so that all four are
     * fully constructed before this manager's constructor runs.
     */
    InboundConnectionManager inbound_manager_;

    /**
     * Manages all outbound TCP connections: connect, read, write, connect-timeout,
     * and teardown. Declared after epoll_fd_, inbound_slab_allocator_, config_,
     * service_registry_, and logger_ so that all five are fully constructed before
     * this manager's constructor runs.
     */
    OutboundConnectionManager outbound_manager_;

    /**
     * Owns the cross-process CPU registry handle for the lifetime of the Reactor.
     * Populated by pin_registered_threads() when cpu_pinning_enabled is true.
     * Destructor releases this process's registry entries on shutdown.
     */
    std::unique_ptr<CpuRegistry> cpu_registry_;

    /**
     * The background cores from the CPU layout, captured by pin_registered_threads().
     *
     * Needed by start_metrics_endpoint(): the scrape listener's threads inherit the
     * affinity of whichever thread creates them, and by that point this one is pinned to a
     * hot-path core. Empty when CPU pinning is disabled, in which case nothing is masked.
     */
    std::vector<CpuId> background_cores_;

    /**
     * This process's metrics and, once run() starts it, the endpoint Prometheus scrapes.
     *
     * Declared after cpu_registry_ so it is destroyed before it, and constructed from
     * config_ so it exists for the whole life of the Reactor -- application threads
     * register metrics during startup and hold the handles until shutdown.
     */
    PrometheusEndpoint metrics_endpoint_;
};

} // namespaces

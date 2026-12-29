#pragma once

// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <memory>
#include <optional>
#include <string>
#include <unordered_set>
#include <utility>
#include <vector>

#include <arpa/inet.h>
#include <endian.h>
#include <sys/eventfd.h>

#include <pubsub_itc_fw/AllocatorConfiguration.hpp>
#include <pubsub_itc_fw/ApplicationThreadConfiguration.hpp>
#include <pubsub_itc_fw/ConnectionID.hpp>
#include <pubsub_itc_fw/CounterHandle.hpp>
#include <pubsub_itc_fw/EventMessage.hpp>
#include <pubsub_itc_fw/ExpandableSlabAllocator.hpp>
#include <pubsub_itc_fw/GaugeHandle.hpp>
#include <pubsub_itc_fw/HighResolutionClock.hpp>
#include <pubsub_itc_fw/HistogramHandle.hpp>
#include <pubsub_itc_fw/LockFreeMessageQueue.hpp>
#include <pubsub_itc_fw/MessagesWaitingLimit.hpp>
#include <pubsub_itc_fw/PduHeader.hpp>
#include <pubsub_itc_fw/PreconditionAssertion.hpp>
#include <pubsub_itc_fw/PubSubItcException.hpp>
#include <pubsub_itc_fw/QueueConfiguration.hpp>
#include <pubsub_itc_fw/QuillLogger.hpp>
#include <pubsub_itc_fw/SendLatencyClass.hpp>
#include <pubsub_itc_fw/SlabHandle.hpp>
#include <pubsub_itc_fw/ThreadID.hpp>
#include <pubsub_itc_fw/ThreadLifecycleState.hpp>
#include <pubsub_itc_fw/ThreadWithJoinTimeout.hpp>
#include <pubsub_itc_fw/TimerArmingNumber.hpp>
#include <pubsub_itc_fw/TimerID.hpp>
#include <pubsub_itc_fw/TimerType.hpp>

namespace pubsub_itc_fw {

// Forward declarations
class Reactor;

/** @ingroup threading_subsystem */

/**
 * This class abstracts the underlying std::thread and provides a consistent
 * interface for the Reactor to manage the lifecycle of the thread, including starting,
 * joining, and a mechanism for state-checking.
 *
 * An ApplicationThread holds a reference to the Reactor because it is needed
 * when the thread terminates with an exception.
 *
 * WATERMARK SEMANTICS
 * -------------------
 * Each ApplicationThread owns a LockFreeMessageQueue<EventMessage> with an optional
 * low and high watermark. These watermarks allow the Reactor (or the thread itself)
 * to detect overload conditions and recovery conditions.
 *
 * HIGH WATERMARK:
 *   - When the queue size grows to >= high_watermark, the queue fires the
 *     "gone_above_high_watermark" handler exactly once.
 *   - This handler is invoked by the *producer* thread performing the enqueue().
 *   - It fires only on the transition from below -> above the high watermark.
 *
 * LOW WATERMARK:
 *   - When the queue size later drops to < low_watermark, the queue fires the
 *     "gone_below_low_watermark" handler exactly once.
 *   - This handler is invoked by the *consumer* thread performing the dequeue().
 *   - It fires only on the transition from above -> below the low watermark.
 *
 * HYSTERESIS:
 *   - The pair (low_watermark, high_watermark) defines a hysteresis band.
 *   - While the queue remains above the high watermark, the high watermark handler
 *     will NOT fire again.
 *   - While the queue remains below the low watermark, the low watermark handler
 *     will NOT fire again.
 *   - This prevents handler storms when the queue size fluctuates near a boundary.
 *
 * BACKPRESSURE AND MEMORY EXHAUSTION
 * ------------------------------------
 * The message queue is backed by an ExpandablePoolAllocator, which means the
 * queue is never "full" in the traditional sense. When the current fixed-size
 * memory pool is exhausted, the allocator transparently chains in a new pool
 * and allocation continues. There is therefore no producer-side blocking or
 * message dropping due to queue capacity.
 *
 * Two independent notification mechanisms exist:
 *
 * WATERMARK CALLBACKS (queue-depth layer):
 *   The high- and low-watermark callbacks on LockFreeMessageQueue fire based
 *   on the number of messages currently in the queue. They are the intended
 *   backpressure mechanism: the high-watermark callback signals that the
 *   consumer is falling behind and producers should slow down or shed load;
 *   the low-watermark callback signals recovery. See WATERMARK SEMANTICS above.
 *
 * POOL EXHAUSTION HANDLER (memory layer):
 *   The handler in AllocatorConfiguration fires when a FixedSizeMemoryPool slab
 *   within the ExpandablePoolAllocator is exhausted and a new slab must be
 *   allocated from the heap. This is a memory-layer event entirely independent
 *   of queue depth. It signals that the queue has grown beyond its
 *   pre-allocated capacity and that heap allocation is occurring. It may be
 *   used to log or raise an alert, but it is not a backpressure mechanism -
 *   by the time it fires, the message has already been enqueued successfully.
 *
 * Note that because the allocator can grow without bound, the only true
 * protection against unbounded memory growth is the high-watermark handler
 * combined with appropriate producer-side flow control.
 *
 * THREADING MODEL:
 *   - enqueue() is wait-free for multiple producers.
 *   - dequeue() is lock-free and must be called only by the ApplicationThread itself.
 *   - Watermark handlers run in the context of the thread that caused the transition.
 *
 * SHUTDOWN BEHAVIOR:
 *   - During shutdown, the queue marks itself as "shutting down".
 *   - Any enqueue() after shutdown begins is ignored and the message is dropped.
 *   - This is safe because the Reactor stops routing messages to a thread before
 *     destroying the ApplicationThread and its queue.
 *
 * APPLICATION-LEVEL GUARANTEE:
 *   - Messages lost during shutdown are acceptable for the intended usage pattern
 *     (threads run for the duration of the day and terminate at end-of-day).
 *   - No enqueue() will occur after the queue is destroyed, because Reactor
 *     unregisters the thread before destruction.
 */
// The members are in the order they must be built and destroyed in, which the thread's start and shutdown depend on,
// so they are not reordered to save the padding the analyser reports. There is one of each thread, so the bytes are few.
// NOLINTNEXTLINE(clang-analyzer-optin.performance.Padding)
class ApplicationThread {
  public:
    /**
     * @brief Descriptor for a thread that belongs in the background CPU tier.
     *
     * Subclasses call register_extra_thread() from their constructor to
     * enrol threads they manage themselves (not ApplicationThread event-loop
     * threads). The Reactor excludes these threads from hot-path CPU demand and
     * records them in its pinning log. It does not assign them a dedicated CPU;
     * they keep the background CPU affinity inherited from their process.
     *
     * @note The thread must already be running and the pthread_t valid at the
     * time register_extra_thread() is called. The Reactor reads this collection
     * during pin_registered_threads(), so registration must happen before that
     * method runs, usually in the subclass constructor or an override of start(),
     * not in response to the Initial or AppReady events. A thread started later
     * must be given the background CPU affinity by another mechanism.
     */
    struct ExtraThread {
        pthread_t thread_id;
        std::string name;
    };

    // The Passkey: Constructor is public, but only we can build the 'key'
    class ConstructorToken {
        friend class ApplicationThread;
        ConstructorToken() = default;
    };

    // Static Factory: The ONLY way for a user to get an instance
    template <typename T, typename... Args> static std::shared_ptr<T> create(Args&&... args) {
        static_assert(std::is_base_of_v<ApplicationThread, T>, "Template argument T must derive from ApplicationThread");

        return std::make_shared<T>(ConstructorToken{}, std::forward<Args>(args)...);
    }

    virtual ~ApplicationThread();

    ApplicationThread(ConstructorToken /*token*/, QuillLogger& logger, Reactor& reactor, std::string thread_name, ThreadID thread_id,
                      const QueueConfiguration& queue_config, const AllocatorConfiguration& allocator_config,
                      const ApplicationThreadConfiguration& thread_config);

    ApplicationThread(const ApplicationThread&) = delete;
    ApplicationThread& operator=(const ApplicationThread&) = delete;
    ApplicationThread(ApplicationThread&&) = delete;
    ApplicationThread& operator=(ApplicationThread&&) = delete;

    /**
     * Return the thread name, as a const ref to avoid copying
     */
    const std::string& get_thread_name() const;

    /**
     * @brief The main loop for the application thread.
     */
    void run();

    /**
     * Starts the underlying thread.
     */
    void start();

    /**
     * @brief Joins the underlying thread with a timeout for hung threads.
     */
    [[nodiscard]] bool join_with_timeout(std::chrono::milliseconds timeout) const;

    /**
     * @brief Returns the underlying pthread handle.
     *
     * Used by the Reactor to pin threads to CPU cores via pthread_setaffinity_np().
     *
     * @pre start() must have been called. Violating this throws PreconditionAssertion.
     */
    [[nodiscard]] pthread_t get_pthread_id() const;

    /** @brief Times this thread began polling an empty queue instead of blocking straight away. */
    [[nodiscard]] uint64_t spins_entered() const {
        return spins_entered_.load(std::memory_order_relaxed);
    }

    /** @brief Times polling found work, so the thread never blocked. */
    [[nodiscard]] uint64_t spins_caught() const {
        return spins_caught_.load(std::memory_order_relaxed);
    }

    /** @brief Times this thread blocked waiting to be signalled. */
    [[nodiscard]] uint64_t waits_blocked() const {
        return waits_blocked_.load(std::memory_order_relaxed);
    }

    /// Whether this thread stays on the background cores; see ApplicationThreadConfiguration::stays_on_background_cores.
    [[nodiscard]] bool stays_on_background_cores() const {
        return stays_on_background_cores_;
    }

    /**
     * @brief Returns the collection of extra threads registered by this subclass.
     *
     * Called by the Reactor during pin_registered_threads() to determine how
     * many additional cores to claim and which threads to pin.
     */
    [[nodiscard]] const std::vector<ExtraThread>& get_extra_threads() const {
        return extra_threads_;
    }

    /**
     * Returns the ID of the thread. This is chosen by the application developer
     * and enforced to be unique by the Reactor.
     *
     * @return ThreadID The thread ID.
     */
    ThreadID get_thread_id() const {
        return thread_id_;
    }

    /**
     * @brief Pauses the thread's execution loop.
     */
    void pause();

    /**
     * @brief Resumes the thread's execution loop.
     */
    void resume();

    /**
     * @brief Enqueues an event message to the thread's queue.
     *
     * @param[in] target_thread_id The id of the thread to post to.
     * @param[in] message The message to enqueue, a discriminated union.
     *
     * For now, this posts to this thread's own queue; routing to other
     * threads is handled by the Reactor.
     */
    void post_message(ThreadID target_thread_id, EventMessage message) const;

    /**
     * @brief Publishes how many pools this thread's queue has added since start, as the gauge itc_queue_pools_added.
     *
     * Called by the reactor at each housekeeping tick, on the reactor's thread. It reads a count the queue's allocator
     * keeps atomically and sets a gauge, which may be set from any thread, so it touches nothing this thread owns.
     */
    void publish_queue_pools_added();

    /**
     * @brief Returns a reference to the thread's message queue.
     * @return LockFreeMessageQueue<EventMessage>& The message queue.
     */
    LockFreeMessageQueue<EventMessage>& get_queue() const {
        return *message_queue_;
    }

    /**
     * @brief Enqueues a message and wakes the thread immediately.
     *
     * All producers (Reactor, InboundConnectionManager, OutboundConnectionManager,
     * PduParser, RawBytesProtocolHandler) must call this instead of accessing
     * get_queue().enqueue() directly.  The eventfd write that follows the queue
     * enqueue is what allows run_internal() to block on epoll_wait instead of
     * spin-sleeping, giving sub-10uss wakeup rather than the ~65uss sleep of
     * BackoffWithYield tier-3.
     *
     * @param[in] message The event message to deliver.
     */
    void enqueue(EventMessage message);

    /**
     * @brief Returns a reference to the logger.
     * @return QuillLogger& The logger instance.
     */
    QuillLogger& get_logger() const {
        return logger_;
    }

    /**
     * @name Timer API Contract
     *
     * A thread creates every timer it will use while it initialises, and during the day only starts and stops them.
     * Creating a timer makes a timer descriptor in the reactor, which allocates and makes system calls; starting or
     * stopping one re-arms or disarms that descriptor, which takes no lock and allocates nothing, on this thread or on
     * the reactor thread, whose time every order shares (docs/framework/timers_created_once.md).
     *
     * **Why creating a timer and starting it are separate**
     * -----------------------------------------------------
     * - Cost. Creating a timer is the expensive part, and a thread that created a timer at each start would pay it on
     *   the reactor thread every time a session arrived or a lease was renewed, during the trading day. Creating every
     *   timer at initialisation pays it once, before the venue takes orders.
     * - Descriptors. A timer's descriptor is closed only when its thread shuts down. A descriptor closed during the
     *   day frees its number for the next file or socket the process opens, and a mistaken second close of the old
     *   timer would then close that file or socket.
     * - No lock. Timers are created only while the thread initialises, by the thread itself, so the numbering of timers
     *   needs no lock shared with other threads.
     * - One id all day. A timer keeps its TimerID from its first start to its last, so the thread can hold it in a
     *   field and ask timer_is_running() about it, without replacing the id at every start.
     * - Known resources. The number of timers a thread holds is fixed once it is operational, so the descriptors and
     *   memory timers take do not grow during the day.
     * - Mistakes found at once. A timer created during the day is refused when it is created, in the first test that
     *   does it, not discovered as a slow leak.
     *
     * Things that come and go during the day, such as the sessions of members, keep their deadlines in a DeadlineTable,
     * which needs one timer of its own, created at initialisation, for any number of deadlines.
     *
     * **Threading Requirements**
     * --------------------------
     * - The timer functions must be called **only from within the owning ApplicationThread's callback context** (e.g.,
     *   `on_initial_event`, `on_app_ready_event`, `on_itc_message`, `on_timer_event`, etc.).
     * - They must never be called from other threads, including the Reactor thread or application threads posting
     *   messages to each other.
     * - Enforcement is performed by `assert_called_from_owner()`, which compares the current pthread ID with the owning
     *   thread's ID.
     *
     * **Lifecycle Requirements**
     * --------------------------
     * - A timer is created only while the thread initialises: in `on_initial_event` or `on_app_ready_event`. Creating
     *   one once the thread is operational throws PreconditionAssertion, so a timer created during the day is found by
     *   the first test that does it.
     * - A timer is started and stopped as often as needed, from initialisation on.
     * - Timers are destroyed only when the thread finishes.
     *
     * **A ring from an earlier start**
     * --------------------------------
     * A timer can ring just before it is stopped or started again, leaving its ring waiting in this thread's queue.
     * Each timer keeps an arming number (TimerArmingNumber), moved on by every start, which each ring carries. A ring
     * whose number is out of date, or of a timer that is stopped, is dropped before `on_timer_event` is called. So once `stop_timer` returns, `on_timer_event`
     * is not called for that timer until it is started again, and once `start_timer` returns, it is called only for the new start.
     *
     * **Safety Guarantees**
     * ---------------------
     * - If a timer function is called before the thread has started, or from the wrong thread, or is given a timer this
     *   thread did not create, a `PreconditionAssertion` is thrown.
     */

    /**
     * @brief Creates a timer, unarmed: it does not ring until start_timer starts it.
     * @param [in] type One-off, ringing once for each start, or recurring, ringing at its interval until stopped.
     * @return The timer's id; retain it to start and stop the timer, and to recognise it in on_timer_event.
     *
     * @pre The thread is initialising: this is called from on_initial_event or on_app_ready_event. Violating this throws
     *      PreconditionAssertion. So does creating more than timers_in_a_block - 1 timers, or a thread id above
     *      highest_thread_id_with_timers, since the timer's number could not then be told from another thread's.
     */
    TimerID create_timer(TimerType type);

    /**
     * @brief Creates a recurring timer that keeps its interval however much work is waiting in this thread's queue,
     *        unarmed until start_timer starts it.
     *
     * An ordinary timer's event goes into this thread's queue behind every message already there, and a thread that
     * prioritises data over timers handles it only once the queue is empty. A thread given more work than it can do,
     * such as a flood of execution reports, can then go seconds without its timer running. This timer is also checked
     * by the clock before each message is handled: once its interval has passed since it last ran, on_timer_event is
     * called with its id at once, between that message and the one before. Its queued event still arrives, so that an
     * idle thread runs it too, and runs it only when at least half the interval has passed since it last ran, so that
     * the two ways do not run it twice in quick succession.
     *
     * Meant for the timer that renews a lease, whose lateness makes another instance take the lead. It cannot help when
     * one message takes longer than the interval to handle, since nothing runs while a handler runs.
     *
     * @return The timer's id; retain it to start and stop the timer, and to recognise it in on_timer_event.
     * @pre As for create_timer. Violating this throws PreconditionAssertion.
     */
    TimerID create_recurring_timer_checked_between_messages();

    /**
     * @brief Starts a timer this thread created, or starts it again from now if it is running.
     * @param [in] id       The timer, as create_timer or create_recurring_timer_checked_between_messages returned it.
     * @param [in] interval How long until the timer rings, and for a recurring timer how often it rings after that. A
     *                      one-off timer of no interval rings at once.
     *
     * Puts a command on the reactor's queue; the reactor re-arms the timer's descriptor. No lock and no allocation.
     * A ring of an earlier start still waiting in this thread's queue is dropped when it is reached.
     *
     * @pre @p id is a timer this thread created, and a recurring timer's interval is greater than zero, since a timer of
     *      no interval could only never ring or ring without pause. Violating this throws PreconditionAssertion.
     */
    void start_timer(TimerID id, std::chrono::microseconds interval);

    /**
     * @brief Stops a timer this thread created. Stopping a timer that is not running does nothing.
     * @param [in] id The timer, as create_timer or create_recurring_timer_checked_between_messages returned it.
     *
     * Puts a command on the reactor's queue; the reactor disarms the timer's descriptor. No lock and no allocation. A ring
     * already waiting in this thread's queue is dropped when it is reached.
     *
     * @pre @p id is a timer this thread created. Violating this throws PreconditionAssertion.
     */
    void stop_timer(TimerID id);

    /**
     * @brief Whether a timer this thread created is running: started, not stopped, and, for a one-off timer, not yet
     *        rung. A one-off timer is no longer running by the time on_timer_event is called for its ring.
     * @param [in] id The timer, as create_timer or create_recurring_timer_checked_between_messages returned it.
     * @pre @p id is a timer this thread created. Violating this throws PreconditionAssertion.
     */
    [[nodiscard]] bool timer_is_running(TimerID id);

    /**
     * @name Connection API Contract
     *
     * connect_to_service() follows the same threading and lifecycle rules as
     * the timer APIs. It must only be called from within the owning
     * ApplicationThread's callback context (e.g. on_initial_event,
     * on_app_ready_event, on_itc_message, etc.) and never from another thread.
     *
     * connect_to_service() resolves the service name to its ServiceID via the
     * ServiceRegistry (failing fast on an unknown name); the reactor then resolves
     * that id to the service's endpoints, initiates a non-blocking TCP connect, and
     * delivers one of the following events to this thread's queue when the attempt
     * completes:
     *
     *   ConnectionEstablished - carrying the assigned ConnectionID.
     *   ConnectionFailed      - carrying a human-readable reason string.
     *
     * If the connection is later lost, a ConnectionLost event is delivered
     * carrying the ConnectionID and a reason string.
     */

    /**
     * @brief Requests the reactor to establish an outbound TCP connection to a
     *        named service.
     *
     * The name is resolved to its ServiceID via the ServiceRegistry supplied to
     * the Reactor at construction, and only that integer id is sent to the reactor
     * (so no service-name string is copied through the control-command queue). An
     * unknown service is a configuration error and fails fast: this throws
     * PreconditionAssertion on the calling thread rather than deferring an
     * asynchronous ConnectionFailed. The reactor tries the primary endpoint first
     * and falls back to the secondary if the primary is unreachable.
     *
     * The result for a known service is delivered asynchronously via
     * on_connection_established() or on_connection_failed().
     *
     * @param[in] service_name Logical name of a registered service to connect to;
     *                         an unregistered name throws PreconditionAssertion.
     */
    void connect_to_service(const std::string& service_name) const;

    /**
     * @brief Asks the reactor to make at once the attempt to connect again to a service that it is waiting to make.
     *
     * When an outbound connection is lost or cannot be made, the reactor tries again after
     * ReactorConfiguration::connect_retry_interval_. An application that learns sooner that the service is back, for
     * example because the peer has just opened a connection of its own to this process, calls this so that the
     * attempt is made on the reactor's next pass rather than when the interval runs out. A service with no attempt
     * waiting, because it is connected, is being connected, or was never asked for, is left alone.
     *
     * The same rules apply as for connect_to_service(): it is called from the owning thread, and an unregistered name
     * throws PreconditionAssertion on the calling thread. The outcome of the attempt is delivered as for any other
     * attempt, via on_connection_established() or not at all, and the reactor goes on trying at its usual interval.
     *
     * @param[in] service_name Logical name of a registered service.
     */
    void connect_now(const std::string& service_name) const;

    /**
     * @brief Asks the reactor to close an outbound connection and then to connect to its service again.
     *
     * For a connection that is open but no longer of use, such as one whose peer has stopped answering while its
     * socket stays open. Closing it with a plain disconnect would leave the service unconnected for good, because
     * the reactor connects again by itself only after a loss it did not cause.
     *
     * The thread is told the connection was lost, through on_connection_lost(), and the new attempt is made after
     * ReactorConfiguration::connect_retry_interval_, as for a connection the peer closed. If the connection has
     * already been closed by the time the reactor acts, nothing more is done, because a new attempt is then already
     * scheduled. So a thread calling this need not know whether the peer closed the connection at the same moment.
     *
     * Called from the owning thread.
     *
     * @param[in] connection_id An outbound connection this thread made with connect_to_service().
     */
    void close_and_reconnect(const ConnectionID& connection_id) const;

    /**
     * @brief Notifies the reactor that the application has finished processing
     *        a contiguous region of bytes from a RawBytesProtocolHandler connection.
     *
     * Must be called from within the owning ApplicationThread's callback context
     * (typically on_raw_socket_message()) after the application has read and
     * processed bytes_consumed bytes starting from EventMessage::payload().
     * The reactor advances the MirroredBuffer tail by this amount, freeing space
     * for future reads.
     *
     * Failing to call this will prevent the buffer from draining and will
     * eventually trigger the buffer-full backpressure policy, which closes
     * the connection.
     *
     * @param[in] connection_id        The ConnectionID of the raw-bytes connection.
     * @param[in] bytes_consumed The number of bytes the application has finished
     *                           processing. Must be > 0 and <= the bytes_available
     *                           count delivered in the most recent RawSocketCommunication
     *                           event for this connection.
     */
    void commit_raw_bytes(const ConnectionID& connection_id, int64_t bytes_consumed);

    /**
     * @brief Asks for a raw-bytes connection's bytes not yet committed to be delivered again, as one
     *        RawSocketCommunication event like any other.
     *
     * For a thread that stopped handling a connection's bytes part-way and committed only what it
     * handled: when it is ready to carry on, this hands it the rest, whether or not the peer has sent
     * anything since. The event starts at the buffer's tail, so the thread must tell bytes it has seen
     * before from new ones as it does for any event. Nothing is delivered if every byte was committed.
     *
     * @param[in] connection_id A raw-bytes connection belonging to this thread.
     */
    void deliver_raw_bytes_again(const ConnectionID& connection_id);

    /**
     * @brief Stops the reactor reading from a connection until resume_reading() is called.
     *
     * For a thread that must stop taking work from a peer for a while: the reactor stops watching
     * the connection for incoming data, the kernel's receive buffer fills, and TCP stops the peer
     * sending. Nothing is lost or refused. Messages the reactor had already read before the request
     * reached it are still delivered, so a caller pausing because its own storage is filling must
     * leave room for them. A peer whose sends cannot complete may stop sending on its other
     * connections too (docs/bug_list.md BUG-0112), so a pause should be short.
     *
     * Works on any connection this thread owns, PDU or raw-bytes, inbound or outbound. It is kept
     * apart from a raw-bytes handler's own pause for a full buffer: reading resumes only when
     * neither has paused it.
     *
     * @param[in] connection_id A connection belonging to this thread.
     */
    void pause_reading(const ConnectionID& connection_id);

    /**
     * @brief Lets the reactor read from a connection again after pause_reading().
     *
     * Data that arrived while reading was paused is read at once.
     *
     * @param[in] connection_id A connection belonging to this thread.
     */
    void resume_reading(const ConnectionID& connection_id);

    /**
     * @brief Limits how many of a connection's messages may wait in this thread's queue
     *        (docs/framework/bounding_messages_waiting.md).
     *
     * Once that many are waiting, the reactor stops reading the connection, so the peer's further messages stay in
     * its socket and TCP slows it; once this thread has taken them down to half the limit, the reactor reads the
     * connection again. Nothing is lost or refused. Set once, for the life of the connection, on a connection
     * carrying PDUs; on any other the reactor logs an Error and sets nothing.
     *
     * Limit only a connection whose peer copes with being slowed: a peer whose sends to it back up may reach its own
     * limit on waiting sends and close the connection.
     *
     * @param[in] connection_id A connection belonging to this thread.
     * @param[in] limit   The most messages that may wait; at least MessagesWaitingLimit::smallest_limit.
     */
    void limit_messages_waiting(const ConnectionID& connection_id, int64_t limit);

    /**
     * @brief How many of a limited connection's messages are waiting in this thread's queue now, counting the one being
     *        handled as taken; -1 for a connection with no limit. Called on this thread.
     */
    [[nodiscard]] int64_t messages_waiting(const ConnectionID& connection_id) const;

    /**
     * @brief Sends raw bytes on a RawBytesProtocolHandler connection.
     *
     * Allocates a slab chunk, copies the supplied bytes into it, and enqueues a
     * SendRaw command to the reactor. The reactor transmits the bytes as-is -- no
     * header is prepended. The slab chunk is deallocated by the reactor once the
     * send completes.
     *
     * Must be called from within the owning ApplicationThread's callback context
     * and never from another thread.
     *
     * @param[in] connection_id The ConnectionID of the raw-bytes connection.
     * @param[in] data    Pointer to the bytes to send. Must not be nullptr.
     * @param[in] size    Number of bytes to send. Must be > 0.
     * @return true if the bytes were handed to the reactor to send; false if @p size is larger than
     *         ReactorConfiguration::largest_message_bytes, in which case nothing is sent and the
     *         refusal has been logged at Error.
     */
    bool send_raw(const ConnectionID& connection_id, const void* data, uint32_t size);

    /**
     * @brief The largest message payload, in bytes, this thread sends or receives.
     * @return ReactorConfiguration::largest_message_bytes of the reactor this thread belongs to.
     */
    [[nodiscard]] size_t largest_message_bytes() const {
        return largest_message_bytes_;
    }

    /**
     * @brief How many sends this thread has refused because the message was larger than largest_message_bytes().
     */
    [[nodiscard]] int64_t sends_refused_as_too_large() const {
        return sends_refused_as_too_large_;
    }

    /**
     * @brief Requests a one-shot on_connection_writable() callback for a connection.
     *
     * Lets an application pace its own outbound sends instead of queueing everything
     * at once. After sending a frame, call this to be notified -- via
     * on_connection_writable() -- when the connection can accept the next frame
     * (immediately if the last send completed, or once the socket drains after a
     * partial send). The notification is one-shot: re-arm it each time there is more
     * to send, and stop arming when done. A streaming publisher uses this to keep its
     * backlog in the WAL (a cursor) rather than in the outbound queue (RAM).
     *
     * Must be called from within the owning ApplicationThread's callback context.
     *
     * @param[in] connection_id The ConnectionID to be notified about. Must belong to this thread.
     */
    void request_writable_notification(const ConnectionID& connection_id);

    /**
     * @brief Requests a one-shot on_connection_writable() callback, on this thread, for a connection
     *        another thread owns.
     *
     * For a thread that sends on a connection it does not own and must pace those sends, such as the
     * thread that reads a WAL and sends the records a follower lacks on the follower's own connection.
     * It works as request_writable_notification() does, except that the connection need not belong to
     * this thread, and the notification comes to this thread rather than to the owner.
     *
     * A connection remembers one thread to tell. Only one thread may wait for a connection's
     * notification at a time: the owner and this thread must agree between themselves which of them is
     * sending on it, as the hand-over in docs/availability/following_the_wal.md, section 3.4, does.
     * A request for a connection that no longer exists is ignored.
     *
     * Must be called from within this thread's callback context.
     *
     * @param[in] connection_id The ConnectionID to be notified about. Owned by some other thread.
     */
    void request_writable_notification_for_connection_owned_elsewhere(const ConnectionID& connection_id);

    /**
     * @brief When this thread last began handling an event.
     *
     * Written by this thread and read by the reactor thread, which checks once a second for a handler
     * that has run too long (Reactor::check_for_stuck_threads). The value is held as an atomic count of
     * nanoseconds, stored with release ordering and loaded with acquire ordering, so that the reactor
     * reads a value this thread wrote rather than one the compiler assumed nobody else reads. On
     * x86-64 both are ordinary loads and stores. A caller that compares the two times should load each
     * once.
     */
    [[nodiscard]] HighResolutionClock::time_point get_time_event_started() const {
        return HighResolutionClock::time_point{HighResolutionClock::duration{time_event_started_ns_.load(std::memory_order_acquire)}};
    }

    /**
     * @brief When this thread last finished handling an event. See get_time_event_started().
     */
    [[nodiscard]] HighResolutionClock::time_point get_time_event_finished() const {
        return HighResolutionClock::time_point{HighResolutionClock::duration{time_event_finished_ns_.load(std::memory_order_acquire)}};
    }

    void set_time_event_started(HighResolutionClock::time_point time_event_started) {
        time_event_started_ns_.store(time_event_started.time_since_epoch().count(), std::memory_order_release);
    }

    void set_time_event_finished(HighResolutionClock::time_point time_event_finished) {
        time_event_finished_ns_.store(time_event_finished.time_since_epoch().count(), std::memory_order_release);
    }

    /**
     * Requests shutdown of this ApplicationThread.
     *
     * This does NOT join the underlying thread. Threads are joined exclusively
     * by Reactor::finalize_threads_after_shutdown(). Calling shutdown() is
     * idempotent once the thread has entered ShuttingDown or a later state.
     */
    void shutdown(const std::string& reason);

    /**
     * @brief Stops the component for the end of the trading day, once this thread has finished handling the message it is
     *        handling now (docs/venue/start_and_end_of_day.md, section 4.1).
     *
     * The request reaches the reactor only when the present message has been dealt with, so that everything the handler
     * asks to be sent after calling this, such as an acknowledgement, is queued before the reactor looks; the reactor then
     * writes it before it stops (Reactor::shutdown_for_end_of_day). Only the first call counts.
     */
    void stop_for_end_of_day(const std::string& reason);

    /**
     * @brief Says that this component has learned the trading day has ended, so that other components leaving from now on
     *        are expected (docs/venue/start_and_end_of_day.md, section 4.4, item 5): the reactor logs their connections
     *        closing at Info, and day_has_ended() is true, for the component's own handlers to do the same. A component
     *        that stays up after the end, as the leading sequencer and the publishers do, calls it as it learns of the
     *        end; stop_for_end_of_day() implies it.
     */
    void note_the_day_has_ended();

    /// Whether this component has learned the trading day has ended.
    [[nodiscard]] bool day_has_ended() const {
        return day_has_ended_;
    }

    /// Warning for another component leaving or being lost, unless the day has ended, when that is expected and Info.
    [[nodiscard]] FwLogLevel departure_level() const {
        return day_has_ended_ ? FwLogLevel::Info : FwLogLevel::Warning;
    }

    bool is_running() const {
        auto tag = get_lifecycle_state().as_tag();
        return tag >= ThreadLifecycleState::Started && tag < ThreadLifecycleState::ShuttingDown;
    }

    /**
     * @brief Whether run() has actually returned, as opposed to the lifecycle state saying so.
     *
     * `is_running()` reports the lifecycle STATE, and shutdown promotes every thread to Terminated
     * whether or not its OS thread stopped -- so after `finalize_threads_after_shutdown()` it is
     * false for a thread that is still executing. That distinction is the whole point here: a
     * thread abandoned by a timed-out join is dangerous precisely because it is still running while
     * the state says otherwise.
     *
     * Set once, by the thread itself, as the last thing `run()` does. See docs/bug_list.md,
     * BUG-0057.
     */
    [[nodiscard]] bool has_exited() const {
        return thread_exited_.load(std::memory_order_acquire);
    }

    bool is_operational() const {
        auto tag = get_lifecycle_state().as_tag();
        return tag == ThreadLifecycleState::Operational;
    }

    bool has_processed_initial() const {
        return get_lifecycle_state().as_tag() >= ThreadLifecycleState::InitialProcessed;
    }

    ThreadLifecycleState get_lifecycle_state() const {
        return ThreadLifecycleState(lifecycle_state_.load(std::memory_order_acquire));
    }

    void set_lifecycle_state(ThreadLifecycleState::Tag new_tag);

    void assert_called_from_owner() const {
        if (thread_ == nullptr) {
            throw PreconditionAssertion("Timer APIs must not be called before the ApplicationThread has been started", __FILE__, __LINE__);
        }

        const pthread_t owner = thread_->get_pthread_id();
        if (pthread_equal(owner, pthread_self()) == 0) {
            throw PreconditionAssertion("Timer APIs must be called from within the owning ApplicationThread's callbacks", __FILE__, __LINE__);
        }
    }

  protected:
    /**
     * @brief Returns a reference to the owning Reactor.
     *
     * Available to subclasses so they can enqueue ReactorControlCommands
     * (e.g. Connect, SendPdu, Disconnect) and access slab allocators
     * from within their callback implementations.
     */
    Reactor& get_reactor() const {
        return reactor_;
    }

    /**
     * @brief Registers an extra thread for CPU pinning by the Reactor.
     *
     * Call this from the subclass constructor for each thread the subclass
     * starts and wants the Reactor to pin.  The thread must already be
     * running when this is called.  See ExtraThread for the timing constraint.
     *
     * @param id    pthread handle of the already-running thread to pin.
     * @param name  Human-readable label, e.g. "rdkafka-consumer-0".
     *              Appears verbatim in the pinning log messages.
     */
    void register_extra_thread(pthread_t id, std::string name);

    /**
     * @brief Returns a reference to this thread's outbound PDU slab allocator.
     *
     * Each ApplicationThread owns its own ExpandableSlabAllocator for outbound
     * PDUs. Subclasses call this from their callback implementations to allocate
     * a chunk, encode a PDU into it, and enqueue a SendPdu command to the reactor.
     * The reactor deallocates the chunk once the send is complete, using the
     * allocator pointer carried in the SendPdu command.
     *
     * This allocator is not shared with the reactor or any other thread. Allocation
     * happens entirely on this application thread. Deallocation is performed by the
     * reactor thread, which is safe because ExpandableSlabAllocator::deallocate()
     * is thread-safe.
     */

    /**
     * @brief Releases the slab-allocated payload of a FrameworkPdu EventMessage.
     *
     * Must be called by on_framework_pdu_message() after the payload has been
     * processed. Failure to call this leaks the slab chunk.
     *
     * This is the canonical way to free an inbound PDU payload. It delegates
     * to the reactor's inbound slab allocator using the slab_id and payload
     * pointer carried by the EventMessage.
     *
     * @param[in] message The FrameworkPdu EventMessage whose payload is to be freed.
     */
    void release_pdu_payload(const EventMessage& message) const;

    /**
     * @brief Releases an inbound PDU payload by its slab handle and pointer, after its message has gone.
     *
     * For a thread that keeps an inbound payload beyond the call that delivered it, so that it can act
     * on it later without copying it: it records message.slab_id() and message.payload() and releases
     * them with this once it has finished. Each payload must be released exactly once, by one of the
     * two overloads.
     *
     * @param[in] slab_id The slab the payload was allocated from, as EventMessage::slab_id() gave it.
     * @param[in] payload The payload pointer, as EventMessage::payload() gave it.
     */
    void release_pdu_payload(SlabHandle slab_id, const uint8_t* payload) const;

    ExpandableSlabAllocator& outbound_slab_allocator() {
        return outbound_allocator_;
    }

    /**
     * @brief Returns a reference to this thread's inbound PDU decode arena buffer.
     *
     * This buffer provides the backing store for a BumpAllocator used when decoding
     * variable-length inbound PDUs (those containing string, optional, or list fields).
     * It is sized once at construction (resize()) to ApplicationThreadConfiguration::inbound_decode_arena_size
     * bytes and reused for every inbound PDU callback - no heap allocation occurs on
     * the message handling path. Because it is resized (not merely reserved), both
     * size() and capacity() report the usable length, so a BumpAllocator built from
     * either is correct.
     *
     * Usage in on_framework_pdu_message:
     * @code
     *     BumpAllocator arena(decode_arena_buffer().data(), decode_arena_buffer().size());
     *     size_t consumed = 0;
     *     size_t arena_bytes_needed = 0;
     *     if (decode(view, payload, size, consumed, arena, arena_bytes_needed)) { ... }
     * @endcode
     *
     * The decoded view's string_view and ListView fields point into this buffer.
     * They are valid only for the duration of the current callback - the buffer
     * is reused on the next call.
     *
     * Must only be called from within the owning ApplicationThread's callback
     * context and never from another thread.
     */
    std::vector<uint8_t>& decode_arena_buffer() {
        return decode_arena_buffer_;
    }

    /**
     * @brief Sends a DSL-encoded PDU on an established connection.
     *
     * Handles all framing details: measures the encoded payload size, allocates
     * a slab chunk, writes the PduHeader in network byte order, encodes the
     * message payload, and enqueues a SendPdu command to the reactor. Both
     * fixed-size and variable-length messages are supported.
     *
     * Must only be called from within the owning ApplicationThread's callback
     * context (e.g. on_connection_established, on_framework_pdu_message, etc.)
     * and never from another thread.
     *
     * The reactor deallocates the slab chunk once the send is complete.
     *
     * @param[in] connection_id  The ConnectionID of the established connection to send on.
     * @param[in] pdu_id   The DSL message ID as defined in the .dsl file.
     * @param[in] seq_no   The sequencer-assigned sequence number to stamp into the
     *                     PduHeader. Pass 0 for PDUs not yet stamped by the sequencer
     *                     (e.g. a gateway emitting an inbound order PDU). The sequencer
     *                     itself passes its own monotonic counter.
     * @param[in] message      The DSL message struct to encode and send.
     * @param[in] latency_class Whether something waits for this message to arrive: Waited for a
     *                     request on its way to be answered or the answer on its way back,
     *                     Routine for everything else -- replication, subscriber streams,
     *                     heartbeats and the rest. It decides nothing about the send itself, only
     *                     which of two histograms records how long the request waited for the
     *                     reactor, so that the routine sends are not averaged in with the waited
     *                     ones. See SendLatencyClass.
     * @return true if the message was handed to the reactor to send; false if its payload is larger
     *         than ReactorConfiguration::largest_message_bytes, in which case nothing is sent and the
     *         refusal has been logged at Error. A caller that owes someone an answer for the message
     *         checks this; any other caller may leave it, because the refusal is already recorded.
     */
    template <typename MessageType>
    bool send_pdu(const ConnectionID& connection_id, int16_t pdu_id, int64_t seq_no, const MessageType& message,
                  SendLatencyClass latency_class = SendLatencyClass{SendLatencyClass::Routine}) {
        // Pass 1: measure payload size. encode() with out_size=0 sets bytes_needed
        // without writing anything. The call cannot fail on the measuring pass
        // (out_size=0 guarantees the buffer-too-small branch is not reached for
        // variable-length messages), but we check anyway for safety.
        size_t bytes_written = 0;
        size_t bytes_needed = 0;
        [[maybe_unused]] const bool ok = encode(message, nullptr, 0, bytes_written, bytes_needed);
        if (refuse_if_too_large("send_pdu", pdu_id, bytes_needed)) {
            return false;
        }

        const size_t frame_size = sizeof(PduHeader) + bytes_needed;
        auto [slab_id, chunk] = outbound_allocator_.allocate(frame_size);

        // Write PduHeader in network byte order.
        auto* header = static_cast<PduHeader*>(chunk);
        header->byte_count = htonl(static_cast<uint32_t>(bytes_needed));
        header->pdu_id = static_cast<int16_t>(htons(static_cast<uint16_t>(pdu_id)));
        header->version = 1;
        header->filler_a = 0;
        header->seq_no = static_cast<int64_t>(htobe64(static_cast<uint64_t>(seq_no)));
        header->canary = htonl(pdu_canary_value);
        header->filler_b = 0;

        // Pass 2: encode payload directly into the slab chunk after the header.
        // The buffer is sized exactly to bytes_needed so this must succeed.
        auto* payload = static_cast<uint8_t*>(chunk) + sizeof(PduHeader);
        if (!encode(message, payload, bytes_needed, bytes_written, bytes_needed)) {
            outbound_allocator_.deallocate(slab_id, chunk);
            throw PubSubItcException("ApplicationThread::send_pdu: encode failed on second pass - this should not happen");
        }

        // Delegate the reactor call to a non-template method defined in the .cpp,
        // where Reactor is fully defined. This avoids an incomplete-type error when
        // send_pdu is instantiated in translation units that only have a forward
        // declaration of Reactor.
        enqueue_send_pdu_command(connection_id, slab_id, chunk, static_cast<uint32_t>(bytes_written), latency_class);
        return true;
    }

    /**
     * @brief Sends an already-encoded PDU payload, framing it without decoding it.
     *
     * @param[in] connection_id The connection to send on.
     * @param[in] pdu_id  The DSL message ID to stamp in the header.
     * @param[in] seq_no  The sequence number to stamp; 0 when not yet sequenced.
     * @param[in] payload Pointer to the encoded payload. Must not be nullptr.
     * @param[in] size    Payload length in bytes. Must be greater than zero.
     *
     * For components that relay a PDU rather than originate one. A gateway that
     * receives an ExecutionReport wrapped in an envelope already holds the encoded
     * inner PDU; forwarding it through send_pdu would mean decoding it into a struct
     * only to encode the identical bytes straight back. This copies the payload into
     * the outbound slab behind a PduHeader and sends it, so the relayed message never
     * has to be understood -- which also means a relay does not break when a message
     * it merely passes through gains a field.
     *
     * The bytes must be a complete, valid encoding of pdu_id; nothing here checks
     * that. The caller owns @p payload only until this returns, as the bytes are
     * copied into the slab.
     *
     * @return true if the message was handed to the reactor to send; false if @p size is larger than
     *         ReactorConfiguration::largest_message_bytes, in which case nothing is sent and the
     *         refusal has been logged at Error.
     */
    bool send_pdu_payload(const ConnectionID& connection_id, int16_t pdu_id, int64_t seq_no, const void* payload, size_t size) {
        if (payload == nullptr) {
            throw PreconditionAssertion("send_pdu_payload: payload must not be nullptr", __FILE__, __LINE__);
        }
        if (size == 0) {
            throw PreconditionAssertion("send_pdu_payload: size must be greater than zero", __FILE__, __LINE__);
        }
        if (refuse_if_too_large("send_pdu_payload", pdu_id, size)) {
            return false;
        }

        const size_t frame_size = sizeof(PduHeader) + size;
        auto [slab_id, chunk] = outbound_allocator_.allocate(frame_size);

        auto* header = static_cast<PduHeader*>(chunk);
        header->byte_count = htonl(static_cast<uint32_t>(size));
        header->pdu_id = static_cast<int16_t>(htons(static_cast<uint16_t>(pdu_id)));
        header->version = 1;
        header->filler_a = 0;
        header->seq_no = static_cast<int64_t>(htobe64(static_cast<uint64_t>(seq_no)));
        header->canary = htonl(pdu_canary_value);
        header->filler_b = 0;

        std::memcpy(static_cast<uint8_t*>(chunk) + sizeof(PduHeader), payload, size);

        enqueue_send_pdu_command(connection_id, slab_id, chunk, static_cast<uint32_t>(size));
        return true;
    }

  protected:
    void run_internal();

    void process_message(EventMessage& message);

    virtual void on_initial_event() {}

    virtual void on_app_ready_event() {}

    virtual void on_termination_event([[maybe_unused]] const std::string& reason) {}

    virtual void on_itc_message(const EventMessage& message) = 0;

    void on_timer_id_event(TimerID id);

    /**
     * @brief Called when a timer this thread started rings. Not called for a ring from an earlier start of the timer.
     * @param [in] id The TimerID returned by create_timer or create_recurring_timer_checked_between_messages. Compare
     *                against the ids the thread retained to identify which timer rang.
     */
    virtual void on_timer_event([[maybe_unused]] TimerID id) {}

    /**
     * @brief Controls timer event deferral in the drain loop.
     *
     * When this returns true, Timer events encountered during a queue drain are
     * buffered and processed only after all non-timer events in the same drain
     * cycle have been handled, or once 64 of them are waiting, which is all
     * there is room for without using the heap.  This prevents a heartbeat or snapshot timer from
     * adding latency before a WalAck (or any other data event) that arrived in
     * the same wakeup.  Subclasses that require this behaviour override to return
     * true; all other threads use the default FIFO ordering.
     */
    virtual bool prioritise_data_over_timers() const {
        return false;
    }

    virtual void on_pubsub_message([[maybe_unused]] const EventMessage& message) {}

    virtual void on_raw_socket_message([[maybe_unused]] const EventMessage& message) {}

    /**
     * @brief Handler for fully packetized framework PDUs.
     *
     * The Reactor's framing layer has already assembled a complete PDU and
     * stripped any transport header. The payload in the EventMessage is the
     * exact PDU byte sequence expected by the DSL-generated decode functions.
     *
     * Override this in ApplicationThread subclasses that consume framework
     * PDUs (e.g., leader-follower, replication, or component-to-component
     * protocols). Threads that only care about foreign protocols (e.g. FIX)
     * may ignore this and rely solely on on_raw_socket_message().
     */
    virtual void on_framework_pdu_message([[maybe_unused]] const EventMessage& message) {}

    /**
     * @brief Called when an outbound TCP connection requested via
     *        connect_to_service() has been successfully established.
     *
     * @param[in] id The ConnectionID assigned by the reactor. Use this in
     *               subsequent send_pdu() calls to identify the connection.
     */
    virtual void on_connection_established([[maybe_unused]] ConnectionID id);

    /**
     * @brief Called when an outbound TCP connection attempt has failed.
     *
     * @param[in] reason Human-readable description of the failure.
     */
    virtual void on_connection_failed([[maybe_unused]] const std::string& reason) {}

    /**
     * @brief Called when an established TCP connection has been lost unexpectedly.
     *
     * The application should re-issue connect_to_service() if it wishes to
     * reconnect.
     *
     * @param[in] id     The ConnectionID of the lost connection.
     * @param[in] reason Human-readable description of why the connection was lost.
     */
    virtual void on_connection_lost([[maybe_unused]] const ConnectionID& id, [[maybe_unused]] const std::string& reason) {}

    /**
     * @brief Called when a connection can accept another outbound frame.
     *
     * Delivered once per request_writable_notification() call (one-shot). The
     * application typically sends its next frame here and re-arms with
     * request_writable_notification() if it has more to send.
     *
     * @param[in] id The ConnectionID that can accept another frame.
     */
    virtual void on_connection_writable([[maybe_unused]] ConnectionID id) {}

  private:
    // Set by run() on the way out, so that somebody asking "is this thread still executing?" gets
    // an answer about the thread rather than about its lifecycle label.
    std::atomic<bool> thread_exited_{false};
    QuillLogger& logger_;
    Reactor& reactor_;
    /// How long start() waits for the new thread to enter its run loop, which normally takes microseconds.
    static constexpr std::chrono::seconds thread_start_timeout{10};

    ExpandableSlabAllocator outbound_allocator_;

    // The reactor's largest_message_bytes, copied at construction so that the send templates can read it without
    // Reactor being a complete type where they are instantiated. Sends larger than this are refused and counted.
    size_t largest_message_bytes_{0};
    int64_t sends_refused_as_too_large_{0};

    // eventfd used to wake the ApplicationThread immediately when a message is
    // enqueued.  Producers write 1 via enqueue(); run_internal() blocks on this
    // fd via epoll_wait instead of polling with BackoffWithYield.
    int notify_fd_ = -1;

    // How long to poll an empty queue before blocking, in nanoseconds; zero blocks at once.
    // Held as a plain integer rather than a duration because the run loop compares it against
    // a clock reading on every iteration of a spin. See ApplicationThreadConfiguration.
    int64_t spin_before_block_ns_ = 0;
    bool stays_on_background_cores_ = false;

    // Backing store for BumpAllocator when decoding variable-length inbound PDUs.
    // Reserved once at construction to inbound_decode_arena_size bytes and reused
    // for every inbound PDU. No heap allocation occurs on the message handling path
    // because reserve() is called in the constructor and the buffer is never allowed
    // to grow beyond its initial capacity.
    std::vector<uint8_t> decode_arena_buffer_;

    // When the current or last handler began and finished, in nanoseconds on HighResolutionClock. Written
    // by this thread, read by the reactor thread; see get_time_event_started().
    std::atomic<int64_t> time_event_started_ns_{0};
    std::atomic<int64_t> time_event_finished_ns_{0};

    // When a timer runs: when its ring is taken from this thread's queue, or also, for a recurring timer created by
    // create_recurring_timer_checked_between_messages, before any message once its interval has passed.
    enum class WhenATimerRuns : uint8_t { WhenItsRingIsTaken, AlsoCheckedBetweenMessages };

    // A timer this thread created. Only this thread reads or writes these.
    struct CreatedTimer {
        TimerType type{TimerType::SingleShot};
        WhenATimerRuns when{WhenATimerRuns::WhenItsRingIsTaken};
        // Whether the timer is started and has not yet rung for the last time: a one-off timer stops running when its
        // ring is handled.
        bool running{false};
        // Moved on by every start and every stop of a running timer. A ring carries the number of the start it belongs
        // to, and a ring whose number differs from this is from an earlier start, and is dropped.
        TimerArmingNumber arming_number{};
        // For a timer checked between messages: its interval, and when it last ran, in nanoseconds on
        // HighResolutionClock.
        int64_t interval_ns{0};
        int64_t last_ran_ns{0};
        // The arming number of a ring of this timer waiting in this thread's queue, or zero. The reactor writes it when it
        // sends a ring and this thread clears it when it takes one, so at most one ring of a start waits
        // (docs/framework/one_timer_ring_waiting.md). On the heap so that it keeps its address, which the reactor holds,
        // while created_timers_ grows.
        std::unique_ptr<WaitingRingArmingNumber> waiting_ring_arming_number{std::make_unique<WaitingRingArmingNumber>(0U)};
    };

    // The timers this thread created, in the order it created them: timer number t * timers_in_a_block + 1 + i, for
    // thread t, is at index i. Grows only while the thread initialises.
    std::vector<CreatedTimer> created_timers_;

    // The indexes in created_timers_ of the timers checked between messages.
    std::vector<size_t> timers_checked_between_messages_;

    // Creates a timer for create_timer and create_recurring_timer_checked_between_messages.
    TimerID create_timer_that_runs(TimerType type, WhenATimerRuns when);

    // The timer @p id, which this thread created; throws PreconditionAssertion, naming @p asked_by, if it did not.
    CreatedTimer& created_timer(TimerID id, const char* asked_by);

    // Runs each timer checked between messages whose interval has passed by now_ns. Returns whether any ran.
    bool run_timers_due_between_messages(int64_t now_ns);

    // Called when a timer's ring is taken from the queue. A ring from an earlier start is dropped. A timer checked
    // between messages runs only if at least half its interval has passed since it last ran; any other timer runs.
    void run_queued_timer(TimerID id, TimerArmingNumber arming_number);

    // Returns true, having logged at Error and counted the refusal, if a payload of payload_bytes is larger than
    // largest_message_bytes_. Names the function refusing and, for a PDU, its pdu_id; send_raw passes no pdu_id.
    bool refuse_if_too_large(const char* function_name, std::optional<int16_t> pdu_id, size_t payload_bytes);

    // Non-template helper for send_pdu. Defined in ApplicationThread.cpp where
    // Reactor is fully defined, avoiding incomplete-type errors in translation
    // units that include ApplicationThread.hpp with only a forward-declared Reactor.
    void enqueue_send_pdu_command(const ConnectionID& connection_id, SlabHandle slab_id, void* chunk, uint32_t payload_bytes,
                                  SendLatencyClass latency_class = SendLatencyClass{SendLatencyClass::Routine});

    std::string thread_name_;
    ThreadID thread_id_;

    /**
     * Counts framework PDUs delivered to this thread, one series per thread.
     *
     * Left unbound, and recording through it a no-op, unless the thread's configuration
     * names a metrics_scope; see ApplicationThreadConfiguration::metrics_scope for why that
     * is opt-in. Held by value rather than by reference so it can be assigned in the
     * constructor body, which keeps it independent of member declaration order.
     */
    CounterHandle framework_pdu_counter_;

    /**
     * @brief Nanoseconds a message spent between being enqueued and being dispatched.
     *
     * One series per thread, bound only when the thread's configuration names a
     * metrics_scope, exactly as framework_pdu_counter_ above.
     *
     * This is the hand-off cost and nothing else: the stamp is written immediately
     * before the queue push and read as the first act of process_message, so message
     * construction sits outside it. What it therefore contains is the queue wait plus
     * the wakeup -- the eventfd write and the epoll_wait return -- which is the part a
     * lock-free queue and a different wakeup strategy could change.
     *
     * Messages that arrive unstamped are counted rather than recorded, because an
     * unstamped message reads as one enqueued at the epoch, and a handful of those
     * would put the whole distribution into the overflow bucket.
     */
    HistogramHandle itc_queue_latency_histogram_;

    /**
     * @brief How many messages were still queued behind each one taken off for dispatch.
     *
     * Recorded over exactly the same messages as itc_queue_latency_nanoseconds, so the two
     * can be read against each other. A long wait behind an empty queue means this thread
     * was not running; a long wait behind a full one means the thread was running and
     * behind. The latency alone cannot tell those apart, and they call for opposite fixes.
     *
     * Sampled where the message leaves the queue rather than where it is dispatched, so the
     * count is true at the moment it describes.
     */
    HistogramHandle itc_queue_depth_histogram_;
    // The pools this thread's queue's allocator has added since start, set by the reactor at each housekeeping tick.
    GaugeHandle itc_queue_pools_added_gauge_;

    // How the wait for work turned out, counted rather than logged. Written only by this
    // thread's own run loop and read after the fact, so relaxed ordering is enough: nothing
    // depends on when a reader sees an increment, only on the totals once the work is done.
    //
    // Every wait has exactly one outcome, so spins_entered() == spins_caught() +
    // waits_blocked() always holds. That identity is what makes the numbers worth trusting,
    // and ApplicationThreadTest asserts it.
    std::atomic<uint64_t> spins_entered_{0};
    std::atomic<uint64_t> spins_caught_{0};
    std::atomic<uint64_t> waits_blocked_{0};
    CounterHandle itc_queue_latency_unstamped_counter_;

    std::atomic<bool> is_paused_{false};
    std::atomic<ThreadLifecycleState::Tag> lifecycle_state_{ThreadLifecycleState::NotCreated};

    // Note: We heap allocate the lock free queue so that if the application thread
    // misbehaves and does not join properly in the dtor, we can still destroy the
    // application thread, but we leave the queue alone, in case the rogue thread
    // still tries to use it.
    std::unique_ptr<LockFreeMessageQueue<EventMessage>> message_queue_;
    std::unique_ptr<ThreadWithJoinTimeout> thread_;

    /// Extra threads registered by the subclass for Reactor CPU pinning.
    std::vector<ExtraThread> extra_threads_;

    /** Set of ConnectionIDs currently active on this thread.
     * Maintained by process_message() on ConnectionEstablished/ConnectionLost.
     * Used by commit_raw_bytes() and send_raw() to detect misuse early,
     * on the application thread, before any command reaches the reactor.
     * */
    std::unordered_set<ConnectionID> active_connection_ids_;

    /**
     * The connections this thread has limited, each with the count it shares with the reactor. Few, so a vector,
     * searched for each message from a connection only when it is not empty.
     */
    std::vector<std::pair<ConnectionID, std::shared_ptr<MessagesWaitingLimit>>> messages_waiting_limits_;

    /// A message from @p connection_id has been taken off the queue: count it, and have the reactor read the connection
    /// again if the count says so.
    void message_taken_from(const ConnectionID& connection_id);

  private:
    // A stop for the end of day asked for while a message was being handled, passed to the reactor once it has been.
    std::optional<std::string> end_of_day_stop_reason_;
    bool end_of_day_stop_passed_{false};
    bool day_has_ended_{false};
};

} // namespaces

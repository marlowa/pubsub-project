#pragma once

// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <atomic>
#include <functional>
#include <memory>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include <pubsub_itc_fw/ConnectionID.hpp>
#include <pubsub_itc_fw/DeliverLostEventFlag.hpp>
#include <pubsub_itc_fw/ExpandableSlabAllocator.hpp>
#include <pubsub_itc_fw/GatheredWriting.hpp>
#include <pubsub_itc_fw/MessagesWaitingLimit.hpp>
#include <pubsub_itc_fw/OutboundConnection.hpp>
#include <pubsub_itc_fw/QuillLogger.hpp>
#include <pubsub_itc_fw/ReactorConfiguration.hpp>
#include <pubsub_itc_fw/ReactorControlCommand.hpp>
#include <pubsub_itc_fw/ServiceRegistry.hpp>
#include <pubsub_itc_fw/ThreadLookupInterface.hpp>
#include <pubsub_itc_fw/WaitingSendQueue.hpp>
#ifdef PUBSUB_ITC_FW_THREAD_CHECKS
#include <pubsub_itc_fw/ThreadConfinementCheck.hpp>
#endif

namespace pubsub_itc_fw {

/**
 * @brief Manages all outbound TCP connections on behalf of the Reactor.
 *
 * @ingroup reactor_subsystem
 *
 * This class owns the outbound connection maps and all logic for connecting,
 * reading, writing, timing out, and tearing down outbound connections. It is
 * extracted from the Reactor to keep that class focused on orchestration.
 *
 * The Reactor constructs this manager and delegates outbound epoll events to
 * it. The manager calls back into the Reactor only via ThreadLookupInterface
 * to deliver EventMessages to ApplicationThreads.
 *
 * ConnectionID allocation:
 *   ConnectionIDs are pre-allocated by the Reactor (which maintains the shared
 *   monotonic counter) and passed into process_connect_command() as a parameter,
 *   keeping the shared ID space unified without coupling this manager to the
 *   Reactor.
 *
 * Threading model:
 *   All methods must be called from the reactor thread only.
 *
 * Ownership:
 *   Does not own the epoll file descriptor, ReactorConfiguration, QuillLogger,
 *   ExpandableSlabAllocator, ServiceRegistry, or ThreadLookupInterface. The
 *   Reactor is responsible for their lifetimes.
 */
class OutboundConnectionManager {
  public:
    ~OutboundConnectionManager() = default;

    OutboundConnectionManager(const OutboundConnectionManager&) = delete;
    OutboundConnectionManager& operator=(const OutboundConnectionManager&) = delete;

    /**
     * @brief Constructs an OutboundConnectionManager.
     *
     * @param[in] epoll_fd          The reactor's epoll file descriptor.
     * @param[in] config            Reactor configuration (connect timeout etc.).
     *                              Must outlive this object.
     * @param[in] inbound_allocator Slab allocator for inbound PDU payloads on
     *                              established connections. Must outlive this object.
     * @param[in] service_registry  Registry for resolving service names to endpoints.
     *                              Must outlive this object.
     * @param[in] thread_lookup     Interface for delivering events to threads.
     *                              Must outlive this object.
     * @param[in] logger            Logger instance. Must outlive this object.
     */
    OutboundConnectionManager(int epoll_fd, const ReactorConfiguration& config, ExpandableSlabAllocator& inbound_allocator,
                              const ServiceRegistry& service_registry, ThreadLookupInterface& thread_lookup, QuillLogger& logger);

    /**
     * @brief Initiates an outbound TCP connection.
     *
     * Resolves the service name, starts a non-blocking connect to the primary
     * endpoint, and registers the socket with epoll for EPOLLOUT. The
     * ConnectionID must be pre-allocated by the Reactor.
     *
     * @param[in] command The Connect command carrying the service name and
     *                    requesting thread ID.
     * @param[in] id      ConnectionID pre-allocated by the Reactor.
     */
    void process_connect_command(const ReactorControlCommand& command, ConnectionID id);

    /**
     * @brief Called when epoll signals EPOLLOUT on a connecting socket.
     *
     * Calls finish_connect(). On success transitions to established phase and
     * delivers ConnectionEstablished. On failure retries the secondary endpoint
     * or delivers ConnectionFailed.
     *
     * @param[in] connection The outbound connection whose connect completed.
     */
    void on_connect_ready(OutboundConnection& connection);

    /**
     * @brief Called when epoll signals EPOLLIN on an established outbound connection.
     *
     * Delegates to PduParser::receive(). On error or peer disconnect tears down
     * the connection and delivers ConnectionLost.
     *
     * @param[in] connection The outbound connection to service.
     */
    void on_data_ready(OutboundConnection& connection);

    /**
     * @brief Called when epoll signals EPOLLOUT on an established outbound
     *        connection with a partial send in flight.
     *
     * Calls PduFramer::continue_send(). On completion deallocates the slab
     * chunk, clears pending send state, and deregisters EPOLLOUT.
     *
     * @param[in] connection The outbound connection to service.
     */
    void on_write_ready(OutboundConnection& connection);

    /**
     * @brief Sends a framed message on an outbound connection, or queues it behind the sends the
     * connection is still writing, or until the connection is established.
     *
     * A connection whose queue of waiting sends is full is closed, the application is told the
     * connection was lost, and a reconnection is scheduled: its peer is not reading what is sent to
     * it. See WaitingSendQueue.
     *
     * @param[in] command The SendPdu command to process.
     * @return What became of the send. NoSuchConnection if no outbound connection has the id.
     */
    [[nodiscard]] SendDisposition process_send_pdu_command(const ReactorControlCommand& command);

    /**
     * @brief Writes the sends gathered on each connection during this pass of control commands, each connection's with
     *        as few system calls as it allows (docs/framework/gathering_sends.md). Called by the reactor at the end of
     *        every pass.
     */
    void write_gathered_sends();

    /// Whether any connection has anything left to write: a message part written, sends waiting, or sends gathered in this
    /// pass. A stop for the end of day waits until none has.
    [[nodiscard]] bool has_sends_to_write() const;

    /**
     * @brief Gives the manager the reactor's record of whether the trading day has ended. Once it says so, a peer that
     *        closes its connection and a service that cannot be reached again are expected, because the other components
     *        are stopping (docs/venue/start_and_end_of_day.md, section 4.4, item 5), and each is logged at Info rather
     *        than Warning. The flag is read as each departure is logged, so a departure that follows the component
     *        learning of the end is never logged at Warning, however busy the reactor is. Called once, by the reactor.
     */
    void watch_whether_the_day_has_ended(const std::atomic<bool>& day_has_ended) {
        day_has_ended_ = &day_has_ended;
    }

    /**
     * @brief Attempts to satisfy a RequestWritableNotification for an outbound connection.
     *
     * If the ConnectionID belongs to an outbound connection, enqueues a
     * ConnectionWritable event to the requesting ApplicationThread. Reached (per the
     * reactor's command loop) only when the connection can accept another frame.
     *
     * @param[in] command The RequestWritableNotification command.
     * @return true if the ConnectionID belongs to an outbound connection, false if not.
     */
    [[nodiscard]] bool process_writable_notification_command(const ReactorControlCommand& command);

    /**
     * @brief Sends raw bytes on an outbound TLS connection, or queues them, exactly as
     * process_send_pdu_command() does for a framed message.
     *
     * A plain TCP outbound connection carries framed messages only, so raw bytes for one are not
     * accepted here.
     *
     * @param[in] command The SendRaw command to process.
     * @return What became of the send. NoSuchConnection if no outbound TLS connection has the id.
     */
    [[nodiscard]] SendDisposition process_send_raw_command(const ReactorControlCommand& command);

    /**
     * @brief Stop watching a connection for incoming data, at the application's request.
     * @param[in] id The connection.
     * @return false if this manager holds no such connection.
     */
    [[nodiscard]] bool pause_reading(ConnectionID id);

    /**
     * @brief Watch a connection for incoming data again after pause_reading().
     *
     * Epoll here is level-triggered, so data that arrived while reading was paused is reported at
     * once and read.
     *
     * @param[in] id The connection.
     * @return false if this manager holds no such connection.
     */
    [[nodiscard]] bool resume_reading(ConnectionID id);

    /**
     * @brief Posts again a raw-bytes connection's bytes not yet committed, as one event
     *        (ProtocolHandlerInterface::deliver_uncommitted_bytes_again).
     *
     * @param[in] id The connection.
     * @return false if this manager holds no such connection.
     */
    [[nodiscard]] bool deliver_raw_bytes_again(ConnectionID id);

    /**
     * @brief Limits how many of a connection's messages may wait in its thread's queue
     *        (docs/framework/bounding_messages_waiting.md).
     * @param[in] id    The connection.
     * @param[in] limit Shared with the connection's thread.
     * @return false if this manager holds no such connection; the connection's protocol not carrying
     *         messages is reported at Error and counts as held.
     */
    [[nodiscard]] bool limit_messages_waiting(ConnectionID id, std::shared_ptr<MessagesWaitingLimit> limit);

    /**
     * @brief Watch a connection for incoming data again, after its thread has taken enough of the messages
     *        waiting in its queue. Reading starts only if nothing else has stopped it.
     * @param[in] id The connection.
     * @return false if this manager holds no such connection.
     */
    [[nodiscard]] bool read_again(ConnectionID id);

    /**
     * @brief Advances the inbound MirroredBuffer tail for a RawBytesProtocolHandler
     *        connection by the number of bytes the application has consumed.
     *
     * Called by the Reactor in response to a CommitRawBytes command. Looks up
     * the connection by ID and forwards the call to
     * ProtocolHandlerInterface::commit_bytes(). For PduProtocolHandler connections
     * this is a no-op. If the connection ID is not found, returns false so the
     * Reactor can log an appropriate warning.
     *
     * @param[in] id             The ConnectionID of the raw-bytes connection.
     * @param[in] bytes_consumed Number of bytes the application has finished processing.
     * @return true if the ConnectionID belongs to an outbound connection, false otherwise.
     */
    [[nodiscard]] bool process_commit_raw_bytes(ConnectionID id, int64_t bytes_consumed);

    /**
     * @brief Attempts to tear down an outbound connection by application request.
     *
     * @param[in] id The ConnectionID to disconnect.
     * @return true if the connection was found and torn down, false otherwise.
     */
    [[nodiscard]] bool process_disconnect_command(ConnectionID id);

    /**
     * @brief Closes an outbound connection at the application's request and schedules a new attempt to connect to its
     *        service, as for a connection the peer closed.
     *
     * The application is told the connection was lost, with @p reason. The new attempt is made after
     * ReactorConfiguration::connect_retry_interval_, by the same means as any other retry.
     *
     * @param[in] id     The ConnectionID to close.
     * @param[in] reason Why the application closed it, given to the application with the loss.
     * @return true if the connection was found, closed and a new attempt scheduled; false if it is not an outbound
     *         connection this manager holds, which includes one already closed for another reason. A connection the
     *         peer closed already has a new attempt scheduled, so false needs nothing more from the caller.
     */
    [[nodiscard]] bool process_close_and_reconnect_command(ConnectionID id, const std::string& reason);

    /**
     * @brief Checks all pending connect retries and re-issues any that are due.
     *
     * Called by the Reactor alongside check_for_timed_out_connections() on each
     * housekeeping sweep.
     *
     * @param[in] next_id_fn Callable returning the next ConnectionID to allocate.
     */
    void retry_failed_connections(const std::function<ConnectionID()>& next_id_fn);

    /**
     * @brief Makes at once the attempt to connect again to a service that is waiting for its retry interval to run out.
     *
     * For ApplicationThread::connect_now(). The attempt is made exactly as a due retry is, and if it fails another is
     * scheduled at the usual interval.
     *
     * @param[in] service_id The service.
     * @param[in] next_id_fn Callable returning the next ConnectionID to allocate.
     * @return true when an attempt was waiting and has been made; false when none was waiting for this service.
     */
    [[nodiscard]] bool connect_now(ServiceID service_id, const std::function<ConnectionID()>& next_id_fn);

    /**
     * @brief Checks all connecting outbound connections against connect_timeout
     *        and tears down any that have exceeded it, delivering ConnectionFailed.
     */
    void check_for_timed_out_connections();

    /**
     * @brief Returns a non-owning pointer to an outbound connection by fd,
     *        or nullptr if not found. Used by the Reactor's epoll dispatch.
     */
    [[nodiscard]] OutboundConnection* find_by_fd(int fd) const;

    /**
     * @brief Returns a non-owning pointer to an outbound connection by
     *        ConnectionID, or nullptr if not found.
     *
     * TEST SEAM: exists solely for unit tests that drive the manager directly
     * without a running reactor. Must not be used by application code.
     */
    [[nodiscard]] OutboundConnection* find_by_id(ConnectionID id) const;

    /**
     * @brief Tears down an outbound connection.
     *
     * Deregisters from epoll, frees any in-flight slab chunk, and optionally
     * delivers ConnectionLost to the requesting thread.
     *
     * @param[in] id                 ConnectionID of the connection to tear down.
     * @param[in] reason             Human-readable reason for logging and event delivery.
     * @param[in] deliver_lost_event If true, delivers ConnectionLost to the requesting thread.
     */
    void teardown_connection(ConnectionID id, const std::string& reason, DeliverLostEventFlag deliver_lost_event);

    /**
     * @brief Tears down an established outbound connection whose socket reported an error, and
     *        schedules the reconnect.
     *
     * The pairing is the whole point of the method existing. A teardown that transport failure
     * caused must be followed by a retry, and this was the one path where the two were written
     * apart: an error raised on an established connection is noticed by the reactor's epoll loop,
     * which tore the connection down and scheduled nothing. The service then stayed disconnected
     * for the life of the process.
     *
     * What made it hard to see is that it depends on how the peer's socket dies. A process that
     * closes cleanly leaves a FIN, which arrives as a read of zero bytes and is recovered from
     * here in on_data_ready; one killed with data in flight leaves an RST, which arrives as
     * EPOLLERR and was not. No application asked for that distinction. See docs/bug_list.md,
     * BUG-0078.
     *
     * @param[in] connection The established connection whose socket reported an error.
     */
    void handle_socket_error(OutboundConnection& connection);

    /**
     * @brief Makes the thread that calls this the owner of the connection table, in builds with thread
     *        checks. Called by Reactor::run() as it starts: the table is filled by the thread that
     *        builds the reactor and then used by the thread that runs it, a hand-over made once
     *        before the reactor runs. Does nothing in a build without thread checks.
     */
    void hand_over_ownership() {
#ifdef PUBSUB_ITC_FW_THREAD_CHECKS
        connections_owner_.hand_over();
#endif
    }

  private:
    // Whether a connection should be watched for incoming data: neither its handler nor the application has paused it.
    [[nodiscard]] static bool wants_reads(const OutboundConnection& connection);
    // Re-register a connection with epoll for what it now wants: incoming data, a send in flight, errors.
    void rearm(OutboundConnection& connection);

    /**
     * @brief Schedules an automatic reconnect attempt for a configured outbound
     *        service whose connection was just torn down by an internal failure
     *        (peer close, send error, parse error, connect timeout etc.).
     *
     * Callers must invoke this only for teardowns triggered by transport-level
     * failures, never for teardowns requested by the application via
     * process_disconnect_command(). Caller is responsible for snapshotting
     * service_name and requesting_thread_id before calling teardown_connection,
     * since that erases the OutboundConnection from connections_.
     *
     * If an entry for service_name already exists in pending_retries_ (for
     * example, the initial-connect path failed twice in rapid succession), it
     * is replaced. The retry interval comes from
     * ReactorConfiguration::connect_retry_interval_.
     */
    void schedule_retry(const std::string& service_name, ThreadID requesting_thread_id);

    int epoll_fd_;
    const ReactorConfiguration& config_;
    ExpandableSlabAllocator& inbound_allocator_;
    const ServiceRegistry& service_registry_;
    ThreadLookupInterface& thread_lookup_;
    QuillLogger& logger_;

    std::unordered_map<ConnectionID, std::unique_ptr<OutboundConnection>> connections_;
#ifdef PUBSUB_ITC_FW_THREAD_CHECKS
    // Connections are added and removed by the reactor thread alone (principle F1).
    ThreadConfinementCheck connections_owner_{"OutboundConnectionManager connections"};
#endif
    std::unordered_map<int, OutboundConnection*> connections_by_fd_;

    // Pending connect retries. Keyed by service name. Each entry holds the
    // original Connect command and the time after which the retry should fire.
    // This is a temporary workaround for the TCP rendezvous problem pending
    // WAL-based pub/sub. See ReactorConfiguration::connect_retry_interval_.
    struct PendingRetry {
        PendingRetry() : command(ReactorControlCommand::CommandTag::Connect) {}
        PendingRetry(ReactorControlCommand original_command, std::chrono::steady_clock::time_point when)
            : command(std::move(original_command)), retry_after(when) {}

        ReactorControlCommand command;
        std::chrono::steady_clock::time_point retry_after;
    };
    std::unordered_map<std::string, PendingRetry> pending_retries_;

    // Tracks the start time and last-warning time for each service currently in
    // retry. Created on first failure, erased when the connection is established.
    // Lives separately from pending_retries_ so the timing survives the
    // erase/reschedule cycle in retry_failed_connections().
    struct RetryContext {
        std::chrono::steady_clock::time_point first_fail_time;
        std::chrono::steady_clock::time_point last_warning_time;
    };
    std::unordered_map<std::string, RetryContext> retry_contexts_;
    // Services that have been successfully established at least once. Used to
    // distinguish a startup connection race (first attempt fails, retry succeeds
    // -> Info) from a runtime reconnect (was established, dropped, reconnected
    // -> Warning).
    std::unordered_set<std::string> ever_established_services_;

    // Starts the send at once if the connection is established and writing nothing else, and otherwise
    // adds it to the connection's queue, closing the connection if the queue is full.
    SendDisposition send_or_wait(OutboundConnection& connection, const WaitingSend& send);
    // Hands a send to the connection's framer or TLS handler. Returns false if that failed and the
    // connection was closed, in which case connection no longer exists.
    [[nodiscard]] bool start_send(OutboundConnection& connection, const WaitingSend& send);
    // Starts the waiting sends, oldest first, until one cannot be written at once or none is left.
    // Returns false if the connection was closed, in which case connection no longer exists.
    [[nodiscard]] bool start_waiting_sends(OutboundConnection& connection);
    // Gathers @p send on @p connection, which has nothing in progress or waiting, to be written at the end of the pass, or at
    // once if the gathered sends are full.
    void gather(OutboundConnection& connection, const WaitingSend& send);
    // Writes the sends gathered on @p connection, closing it on a failure.
    void write_gathered_now(OutboundConnection& connection);
    // Acts on what a gathered write did: watches for room if something is left, warns once if the stream was short of
    // memory, and closes the connection on a failure. Returns false when it closed the connection.
    [[nodiscard]] bool after_gathered_write(OutboundConnection& connection, const gathered_writing::Step& step);
    // The ids of the connections with sends gathered in this pass, in the order their first was gathered. Reserved when
    // the manager is made, so that it does not allocate on the order path.
    std::vector<int> gathered_connections_;
    // Room for that many connections with sends gathered in one pass before the list grows; a pass takes at most 64 commands.
    static constexpr size_t gathered_connections_reserved = 64;
    // Tells the application the connection can take another send, if it asked to be told and the
    // connection is established and now has nothing left to write.
    void deliver_owed_writable_notification(OutboundConnection& connection);

    // The reactor's record of whether the trading day has ended (watch_whether_the_day_has_ended()); none in a manager
    // built without a reactor.
    const std::atomic<bool>* day_has_ended_{nullptr};
    // Warning for a peer that leaves or cannot be reached, unless the day has ended, when that is expected.
    [[nodiscard]] FwLogLevel departure_level() const {
        return day_has_ended_ != nullptr && day_has_ended_->load(std::memory_order_acquire) ? FwLogLevel::Info : FwLogLevel::Warning;
    }
};

} // namespaces

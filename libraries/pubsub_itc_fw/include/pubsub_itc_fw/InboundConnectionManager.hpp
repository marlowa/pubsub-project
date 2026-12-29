#pragma once

// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <chrono>
#include <cstdint>
#include <map>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

#include <pubsub_itc_fw/ConnectionID.hpp>
#include <pubsub_itc_fw/DeliverLostEventFlag.hpp>
#include <pubsub_itc_fw/ExpandableSlabAllocator.hpp>
#include <pubsub_itc_fw/GatheredWriting.hpp>
#include <pubsub_itc_fw/IdleTimeoutFlag.hpp>
#include <pubsub_itc_fw/InboundConnection.hpp>
#include <pubsub_itc_fw/InboundListener.hpp>
#include <pubsub_itc_fw/MessagesWaitingLimit.hpp>
#include <pubsub_itc_fw/NetworkEndpointConfiguration.hpp>
#include <pubsub_itc_fw/ProtocolType.hpp>
#include <pubsub_itc_fw/QuillLogger.hpp>
#include <pubsub_itc_fw/ReactorConfiguration.hpp>
#include <pubsub_itc_fw/ReactorControlCommand.hpp>
#include <pubsub_itc_fw/ThreadID.hpp>
#include <pubsub_itc_fw/ThreadLookupInterface.hpp>
#include <pubsub_itc_fw/WaitingSendQueue.hpp>
#ifdef PUBSUB_ITC_FW_THREAD_CHECKS
#include <pubsub_itc_fw/ThreadConfinementCheck.hpp>
#endif

namespace pubsub_itc_fw {

/**
 * @brief Manages all inbound TCP connections on behalf of the Reactor.
 *
 * @ingroup reactor_subsystem
 *
 * This class owns the inbound listener registry, the accepted connection maps,
 * and all logic for accepting, reading, writing, timing out, and tearing down
 * inbound connections. It is extracted from the Reactor to keep that class
 * focused on orchestration rather than protocol detail.
 *
 * The Reactor constructs this manager and delegates inbound epoll events to it.
 * The manager calls back into the Reactor only via ThreadLookupInterface to
 * deliver EventMessages to ApplicationThreads.
 *
 * ConnectionID allocation:
 *   ConnectionIDs are allocated by the Reactor (which maintains the shared
 *   monotonic counter used by both inbound and outbound connections) and passed
 *   into on_accept() as a parameter. This keeps the ID space unified without
 *   coupling this manager to the Reactor.
 *
 * Threading model:
 *   All methods must be called from the reactor thread only.
 *
 * Ownership:
 *   Does not own the epoll file descriptor, ReactorConfiguration, QuillLogger,
 *   ExpandableSlabAllocator, or ThreadLookupInterface. The Reactor is responsible
 *   for their lifetimes.
 */
class InboundConnectionManager {
  public:
    ~InboundConnectionManager() = default;

    InboundConnectionManager(const InboundConnectionManager&) = delete;
    InboundConnectionManager& operator=(const InboundConnectionManager&) = delete;

    /**
     * @brief Constructs an InboundConnectionManager.
     *
     * @param[in] epoll_fd          The reactor's epoll file descriptor.
     * @param[in] config            Reactor configuration (idle timeout etc.).
     *                              Must outlive this object.
     * @param[in] inbound_allocator Slab allocator for inbound PDU payloads.
     *                              Must outlive this object.
     * @param[in] thread_lookup     Interface for delivering events to threads.
     *                              Must outlive this object.
     * @param[in] logger            Logger instance. Must outlive this object.
     */
    InboundConnectionManager(int epoll_fd, const ReactorConfiguration& config, ExpandableSlabAllocator& inbound_allocator, ThreadLookupInterface& thread_lookup,
                             QuillLogger& logger);

    /**
     * @brief Stages an inbound listener for initialisation.
     *
     * Must be called before initialize_listeners(). The listener is bound
     * and registered with epoll during initialize_listeners().
     *
     * @param[in] address             The address and port to listen on.
     * @param[in] target_thread_id    The ThreadID to receive connection events.
     * @param[in] protocol_type       Whether accepted connections use PduProtocolHandler
     *                                or RawBytesProtocolHandler. Defaults to FrameworkPdu.
     * @param[in] raw_buffer_capacity Minimum MirroredBuffer capacity in bytes for RawBytes
     *                                listeners. Ignored for FrameworkPdu listeners.
     * @param[in] idle_timeout        IdleTimeoutFlag::UseIdleTimeout (default) or
     *                                IdleTimeoutFlag::BypassIdleTimeout for listeners that
     *                                serve long-lived connections without heartbeats.
     */
    void register_inbound_listener(NetworkEndpointConfiguration address, ThreadID target_thread_id,
                                   ProtocolType protocol_type = ProtocolType{ProtocolType::FrameworkPdu}, int64_t raw_buffer_capacity = 0,
                                   IdleTimeoutFlag idle_timeout = IdleTimeoutFlag{IdleTimeoutFlag::UseIdleTimeout});

    /**
     * @brief Stages a TLS inbound listener for initialisation.
     *
     * Equivalent to register_inbound_listener with ProtocolType::TlsRawBytes, but
     * also carries the TlsListenerConfiguration needed to load certificates during
     * initialize_listeners(). Must be called before initialize_listeners().
     *
     * @param[in] address             The address and port to listen on.
     * @param[in] target_thread_id    The ThreadID to receive connection events.
     * @param[in] raw_buffer_capacity Minimum MirroredBuffer capacity in bytes.
     * @param[in] tls_config          Certificate and key paths for the TLS context.
     */
    void register_inbound_tls_listener(NetworkEndpointConfiguration address, ThreadID target_thread_id, int64_t raw_buffer_capacity,
                                       TlsListenerConfiguration tls_config);

    /**
     * @brief Binds, listens, and registers all staged listeners with epoll.
     *
     * Called once during Reactor initialisation. Populates inbound_listeners_
     * from inbound_listeners_staging_.
     *
     * @return true on success, false if any listener fails to bind or listen.
     */
    [[nodiscard]] bool initialize_listeners();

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

    /**
     * @brief Called when EPOLLIN fires on a listening socket.
     *
     * Accepts the connection, constructs a PduProtocolHandler and
     * InboundConnection, registers with epoll, and delivers ConnectionEstablished.
     * The ConnectionID must be pre-allocated by the Reactor and passed in here
     * to keep the shared ID space unified.
     *
     * @param[in] listener The InboundListener whose socket became readable.
     * @param[in] id       ConnectionID pre-allocated by the Reactor.
     */
    void on_accept(InboundListener& listener, ConnectionID id);

    /**
     * @brief Called when epoll signals EPOLLIN on an established inbound connection.
     *
     * Delegates to InboundConnection::handle_read(). The connection may be
     * destroyed synchronously if the disconnect handler fires during the call.
     *
     * @param[in] connection The inbound connection to service.
     */
    void on_data_ready(InboundConnection& connection);

    /**
     * @brief Called when epoll signals EPOLLOUT on an inbound connection with
     *        a partial send in flight.
     *
     * Delegates to the connection's handler. Clears EPOLLOUT when the send
     * completes. The connection may be destroyed synchronously on send error.
     *
     * @param[in] connection The inbound connection to service.
     */
    void on_write_ready(InboundConnection& connection);

    /**
     * @brief Tears down an inbound connection.
     *
     * Deregisters from epoll, frees any in-flight slab chunk, clears the
     * listener's current connection, and optionally delivers ConnectionLost.
     *
     * @param[in] id                 ConnectionID of the connection to tear down.
     * @param[in] reason             Human-readable reason for logging and event delivery.
     * @param[in] deliver_lost_event If true, delivers ConnectionLost to the target thread.
     */
    void teardown_connection(ConnectionID id, const std::string& reason, DeliverLostEventFlag deliver_lost_event);

    /**
     * @brief Checks all inbound connections for idle timeout and tears down
     *        any that have exceeded socket_maximum_inactivity_interval_.
     *
     * Uses the two-phase identify-then-process pattern to avoid iterator
     * invalidation during map modification.
     */
    void check_for_inactive_connections();

    /**
     * @brief Says, for each connection whose buffer has been filling, how many times it was stopped being read since the
     *        last call, in one Info line, and writes a Warning for each that has now been stopped for longest_usual_stop.
     *
     * Called at each housekeeping tick. A connection that is stopped and started again is only being slowed, which is
     * routine under load. One that stays stopped has an application that is not using what it was sent.
     */
    void report_reading_stops();

    /// How long a connection may stay stopped before report_reading_stops() writes a Warning. An application that is
    /// working uses a quarter of a buffer, which is what starts reading again, in a small part of this.
    static constexpr std::chrono::seconds longest_usual_stop{5};

    /**
     * @brief Sends a framed message on an inbound connection, or queues it behind the sends the
     * connection is still writing.
     *
     * A connection whose queue of waiting sends is full is closed, and the application is told the
     * connection was lost: its peer is not reading what is sent to it. See WaitingSendQueue.
     *
     * @param[in] command The SendPdu command to process.
     * @return What became of the send. NoSuchConnection if no inbound connection has the id.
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
     * @brief Attempts to satisfy a RequestWritableNotification for an inbound connection.
     *
     * If the ConnectionID belongs to an inbound connection, enqueues a
     * ConnectionWritable event to its owning ApplicationThread once the connection
     * has nothing left to write: at once if it is idle, and otherwise when the send
     * in progress and every send waiting behind it have been written. An application
     * that sends one message and then asks to be told before sending the next is so
     * paced by its peer, and builds no queue of waiting sends.
     *
     * @param[in] command The RequestWritableNotification command.
     * @return true if the ConnectionID belongs to an inbound connection, false if not.
     */
    [[nodiscard]] bool process_writable_notification_command(const ReactorControlCommand& command);

    /**
     * @brief Sends raw bytes on an inbound connection, or queues them behind the sends the connection
     * is still writing, exactly as process_send_pdu_command() does for a framed message.
     *
     * @param[in] command The SendRaw command to process.
     * @return What became of the send. NoSuchConnection if no inbound connection has the id.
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
     * Reactor can try the outbound manager.
     *
     * @param[in] id             The ConnectionID of the raw-bytes connection.
     * @param[in] bytes_consumed Number of bytes the application has finished processing.
     * @return true if the ConnectionID belongs to an inbound connection, false otherwise.
     */
    [[nodiscard]] bool process_commit_raw_bytes(ConnectionID id, int64_t bytes_consumed);

    /**
     * @brief Attempts to tear down an inbound connection by application request.
     *
     * @param[in] id The ConnectionID to disconnect.
     * @return true if the connection was found and torn down, false otherwise.
     */
    [[nodiscard]] bool process_disconnect_command(ConnectionID id);

    /**
     * @brief Returns a non-owning pointer to an inbound connection by fd,
     *        or nullptr if not found. Used by the Reactor's epoll dispatch.
     */
    [[nodiscard]] InboundConnection* find_by_fd(int fd) const;

    /**
     * @brief Returns a non-owning pointer to an inbound connection by ConnectionID,
     *        or nullptr if not found.
     */
    [[nodiscard]] InboundConnection* find_by_id(ConnectionID id) const;

    /**
     * @brief Returns a non-owning pointer to an InboundListener by fd,
     *        or nullptr if not found. Used by the Reactor's epoll dispatch.
     */
    [[nodiscard]] InboundListener* find_listener_by_fd(int fd);

    /**
     * @brief Returns the OS-assigned port number for the inbound listener
     *        registered at the given zero-based index.
     *
     * Listeners are indexed in the order they were registered via
     * register_inbound_listener(). Index 0 is the first registered listener,
     * index 1 the second, and so on.
     *
     * TEST SEAM. Valid only after initialize_listeners() has been called.
     *
     * @param[in] index Zero-based registration index.
     * @return The port number, or 0 if the port cannot be determined.
     * @pre index must be in range. Violating this throws PreconditionAssertion.
     */
    [[nodiscard]] uint16_t get_listener_port(int index) const;

  private:
    // Whether a connection should be watched for incoming data: neither its handler nor the application has paused it.
    [[nodiscard]] static bool wants_reads(const InboundConnection& connection);
    // Re-register a connection with epoll for what it now wants: incoming data, a send in flight, errors.
    void rearm(InboundConnection& connection);

    // Starts the send at once if the connection is writing nothing else, and otherwise adds it to the
    // connection's queue, closing the connection if the queue is full.
    SendDisposition send_or_wait(InboundConnection& connection, const WaitingSend& send);
    // Hands a send to the connection's protocol handler. Returns false if that failed and the
    // connection was closed, in which case connection no longer exists.
    [[nodiscard]] bool start_send(InboundConnection& connection, const WaitingSend& send);
    // Starts the waiting sends, oldest first, until one cannot be written at once or none is left.
    // Returns false if the connection was closed, in which case connection no longer exists.
    [[nodiscard]] bool start_waiting_sends(InboundConnection& connection);
    // Gathers @p send on @p connection, which has nothing in progress or waiting, to be written at the end of the pass, or at
    // once if the gathered sends are full.
    void gather(InboundConnection& connection, const WaitingSend& send);
    // Writes the sends gathered on @p connection, closing it on a failure.
    void write_gathered_now(InboundConnection& connection);
    // Acts on what a gathered write did: watches for room if something is left, warns once if the stream was short of
    // memory, and closes the connection on a failure. Returns false when it closed the connection.
    [[nodiscard]] bool after_gathered_write(InboundConnection& connection, const gathered_writing::Step& step);
    // The ids of the connections with sends gathered in this pass, in the order their first was gathered. Reserved when
    // the manager is made, so that it does not allocate on the order path.
    std::vector<int> gathered_connections_;
    // Room for that many connections with sends gathered in one pass before the list grows; a pass takes at most 64 commands.
    static constexpr size_t gathered_connections_reserved = 64;
    // Tells the application the connection can take another send, if it asked to be told and the
    // connection now has nothing left to write.
    void deliver_owed_writable_notification(InboundConnection& connection);

    int epoll_fd_;
    const ReactorConfiguration& config_;
    ExpandableSlabAllocator& inbound_allocator_;
    ThreadLookupInterface& thread_lookup_;
    QuillLogger& logger_;

    std::vector<InboundListener> inbound_listeners_staging_;
    std::map<int, InboundListener> inbound_listeners_;
    // listener_fds_in_registration_order_ records each successfully bound
    // listener's fd in the order register_inbound_listener() was called.
    // This is needed because inbound_listeners_ is keyed by fd and iterates
    // in fd order, which is not necessarily the same as registration order.
    std::vector<int> listener_fds_in_registration_order_;
    std::unordered_map<ConnectionID, std::unique_ptr<InboundConnection>> connections_;
#ifdef PUBSUB_ITC_FW_THREAD_CHECKS
    // Connections are added and removed by the reactor thread alone (principle F1).
    ThreadConfinementCheck connections_owner_{"InboundConnectionManager connections"};
#endif
    std::unordered_map<int, InboundConnection*> connections_by_fd_;
};

} // namespaces

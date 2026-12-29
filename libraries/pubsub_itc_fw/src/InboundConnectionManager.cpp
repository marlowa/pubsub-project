// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <chrono>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <cstddef>
#include <cstdint>

#include <arpa/inet.h> // IWYU pragma: keep
#include <asm-generic/socket.h>
#include <netinet/in.h>
#include <sys/epoll.h>
#include <sys/socket.h>

#include <fmt/format.h>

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
#include <pubsub_itc_fw/ReadingStops.hpp>
#include <pubsub_itc_fw/ThreadID.hpp>
#include <pubsub_itc_fw/ThreadLookupInterface.hpp>

#include <pubsub_itc_fw/ApplicationThread.hpp>
#include <pubsub_itc_fw/ConnectionID.hpp>
#include <pubsub_itc_fw/EventMessage.hpp>
#include <pubsub_itc_fw/FwLogLevel.hpp>
#include <pubsub_itc_fw/InboundConnectionManager.hpp>
#include <pubsub_itc_fw/InetAddress.hpp>
#include <pubsub_itc_fw/LoggingMacros.hpp>
#include <pubsub_itc_fw/PduHeader.hpp>
#include <pubsub_itc_fw/PduProtocolHandler.hpp>
#include <pubsub_itc_fw/PreconditionAssertion.hpp>
#include <pubsub_itc_fw/ProtocolHandlerInterface.hpp>
#include <pubsub_itc_fw/RawBytesProtocolHandler.hpp>
#include <pubsub_itc_fw/StringUtils.hpp>
#include <pubsub_itc_fw/TcpAcceptor.hpp>
#include <pubsub_itc_fw/TlsContext.hpp>
#include <pubsub_itc_fw/TlsListenerConfiguration.hpp>
#include <pubsub_itc_fw/TlsRawBytesProtocolHandler.hpp>
#include <pubsub_itc_fw/WaitingSendQueue.hpp>

namespace pubsub_itc_fw {

InboundConnectionManager::InboundConnectionManager(int epoll_fd, const ReactorConfiguration& config, ExpandableSlabAllocator& inbound_allocator,
                                                   ThreadLookupInterface& thread_lookup, QuillLogger& logger)
    : epoll_fd_(epoll_fd), config_(config), inbound_allocator_(inbound_allocator), thread_lookup_(thread_lookup), logger_(logger) {
    gathered_connections_.reserve(gathered_connections_reserved);
}

void InboundConnectionManager::register_inbound_listener(NetworkEndpointConfiguration address, ThreadID target_thread_id, ProtocolType protocol_type,
                                                         int64_t raw_buffer_capacity, IdleTimeoutFlag idle_timeout) {
    InboundListener listener;
    listener.configuration.address = std::move(address);
    listener.configuration.target_thread_id = target_thread_id;
    listener.configuration.protocol_type = protocol_type;
    listener.configuration.raw_buffer_capacity = raw_buffer_capacity;
    listener.configuration.idle_timeout = idle_timeout;
    inbound_listeners_staging_.push_back(std::move(listener));
}

void InboundConnectionManager::register_inbound_tls_listener(NetworkEndpointConfiguration address, ThreadID target_thread_id, int64_t raw_buffer_capacity,
                                                             TlsListenerConfiguration tls_config) {
    InboundListener listener;
    listener.configuration.address = std::move(address);
    listener.configuration.target_thread_id = target_thread_id;
    listener.configuration.protocol_type = ProtocolType{ProtocolType::TlsRawBytes};
    listener.configuration.raw_buffer_capacity = raw_buffer_capacity;
    listener.configuration.tls = std::move(tls_config);
    inbound_listeners_staging_.push_back(std::move(listener));
}

bool InboundConnectionManager::initialize_listeners() {
    for (auto& listener : inbound_listeners_staging_) {
        auto [address, address_error] = InetAddress::create(listener.configuration.address.host, listener.configuration.address.port);
        if (!address) {
            PUBSUB_LOG(logger_, FwLogLevel::Error, "InboundConnectionManager::initialize_listeners: failed to resolve {}:{} -- {}",
                       listener.configuration.address.host, listener.configuration.address.port, address_error);
            return false;
        }

        auto [acceptor, accept_error] = TcpAcceptor::create(*address, /*backlog=*/4);
        if (!acceptor) {
            PUBSUB_LOG(logger_, FwLogLevel::Error, "InboundConnectionManager::initialize_listeners: failed to create acceptor on {}:{} -- {}",
                       listener.configuration.address.host, listener.configuration.address.port, accept_error);
            return false;
        }

        if (listener.configuration.protocol_type == ProtocolType::TlsRawBytes) {
            if (!listener.configuration.tls.has_value()) {
                PUBSUB_LOG(logger_, FwLogLevel::Error, "InboundConnectionManager::initialize_listeners: TlsRawBytes listener on {}:{} has no TLS configuration",
                           listener.configuration.address.host, listener.configuration.address.port);
                return false;
            }
            const TlsListenerConfiguration& tls_config = listener.configuration.tls.value();
            auto [tls_context, tls_error] =
                TlsContext::create_server(tls_config.certificate_path, tls_config.private_key_path, tls_config.ca_path, tls_config.client_certificate);
            if (tls_context == nullptr) {
                PUBSUB_LOG(logger_, FwLogLevel::Error, "InboundConnectionManager::initialize_listeners: failed to create TlsContext for {}:{} -- {}",
                           listener.configuration.address.host, listener.configuration.address.port, tls_error);
                return false;
            }
            listener.tls_context = std::move(tls_context);
        }

        const int listen_fd = acceptor->get_listening_file_descriptor();
        listener.acceptor = std::move(acceptor);

        PUBSUB_LOG(logger_, FwLogLevel::Info, "InboundConnectionManager::initialize_listeners: listening on {}:{}", listener.configuration.address.host,
                   listener.configuration.address.port);

        inbound_listeners_[listen_fd] = std::move(listener);

        epoll_event event{};
        event.events = EPOLLIN;
        event.data.fd = listen_fd;
        if (::epoll_ctl(epoll_fd_, EPOLL_CTL_ADD, listen_fd, &event) == -1) {
            PUBSUB_LOG(logger_, FwLogLevel::Error, "InboundConnectionManager::initialize_listeners: epoll_ctl ADD failed -- {}",
                       StringUtils::get_errno_string());
            return false;
        }

        listener_fds_in_registration_order_.push_back(listen_fd);
    }
    inbound_listeners_staging_.clear();
    return true;
}

void InboundConnectionManager::on_accept(InboundListener& listener, ConnectionID id) {
    auto [socket, peer_address, error] = listener.acceptor->accept_connection();
    if (!socket) {
        if (!error.empty()) {
            PUBSUB_LOG(logger_, FwLogLevel::Error, "InboundConnectionManager::on_accept: accept_connection failed on port {} -- {}",
                       listener.configuration.address.port, error);
        }
        return;
    }
    const std::string peer_desc = peer_address ? fmt::format("{}:{}", peer_address->get_ip_address_string(), peer_address->get_port()) : "unknown peer";

    // Build the populated ConnectionID once. Every downstream reference to this
    // connection (handler, InboundConnection, map key, ConnectionEstablished
    // event, FrameworkPdu events stamped by PduParser) must use this object so
    // that service_name is consistently visible.
    // The longest name this can make, "inbound:" and a port of five digits, must fit in a ConnectionID (BUG-0270).
    static_assert(std::string_view("inbound:").size() + 5 <= max_service_name_length, "the longest inbound service name must fit in a ConnectionID");
    const ConnectionID populated_id{id.get_value(), fmt::format("inbound:{}", listener.configuration.address.port)};

    const int fd = socket->get_file_descriptor();
    if (config_.socket_send_buffer_size > 0) {
        ::setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &config_.socket_send_buffer_size, sizeof(config_.socket_send_buffer_size));
    }
    if (config_.socket_receive_buffer_size > 0) {
        ::setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &config_.socket_receive_buffer_size, sizeof(config_.socket_receive_buffer_size));
    }
    auto* target_thread = thread_lookup_.get_fast_path_thread(listener.configuration.target_thread_id);
    if (target_thread == nullptr) {
        PUBSUB_LOG(logger_, FwLogLevel::Error,
                   "InboundConnectionManager::on_accept: target thread {} not found -- "
                   "rejecting connection from {}",
                   listener.configuration.target_thread_id.get_value(), peer_desc);
        socket->close();
        return;
    }

    std::unique_ptr<ProtocolHandlerInterface> handler;
    if (listener.configuration.protocol_type == ProtocolType::RawBytes) {
        handler = std::make_unique<RawBytesProtocolHandler>(populated_id, *socket, *target_thread, listener.configuration.raw_buffer_capacity);
    } else if (listener.configuration.protocol_type == ProtocolType::TlsRawBytes) {
        handler = TlsRawBytesProtocolHandler::for_accepted_connection(populated_id, *socket, *target_thread, listener.configuration.raw_buffer_capacity,
                                                                      *listener.tls_context, logger_);
    } else {
        handler = std::make_unique<PduProtocolHandler>(*socket, *target_thread, inbound_allocator_, logger_, populated_id);
    }
    auto connection = std::make_unique<InboundConnection>(populated_id, std::move(socket), listener.configuration.target_thread_id, std::move(handler),
                                                          peer_desc, listener.configuration.idle_timeout);
    InboundConnection* connection_pointer = connection.get();
#ifdef PUBSUB_ITC_FW_THREAD_CHECKS
    connections_owner_.check();
#endif
    connections_[populated_id] = std::move(connection);
    connections_by_fd_[fd] = connection_pointer;

    epoll_event event{};
    event.events = EPOLLIN | EPOLLERR;
    event.data.fd = fd;
    if (::epoll_ctl(epoll_fd_, EPOLL_CTL_ADD, fd, &event) == -1) {
        PUBSUB_LOG(logger_, FwLogLevel::Error,
                   "InboundConnectionManager::on_accept: epoll_ctl ADD failed for "
                   "connection from {} -- {}",
                   peer_desc, StringUtils::get_errno_string());
        teardown_connection(populated_id, "epoll_ctl failed", DeliverLostEventFlag{DeliverLostEventFlag::SuppressLostEvent});
        return;
    }

    PUBSUB_LOG(logger_, FwLogLevel::Debug, "InboundConnectionManager::on_accept: accepted connection {} from {} on port {} service [{}]",
               populated_id.get_value(), peer_desc, listener.configuration.address.port, populated_id.service_name());

    target_thread->enqueue(EventMessage::create_connection_established_event(populated_id));
}

void InboundConnectionManager::on_data_ready(InboundConnection& connection) {
    const ConnectionID id = connection.id();
    // Not copied: this runs each time data arrives, and copying an address of more than 15 characters uses the heap. It is
    // not used after the teardown below, which destroys the connection that holds it.
    const std::string& peer_desc = connection.peer_description();

    auto [ok, error, pause_reads] = connection.handle_read();
    if (!ok) {
        const std::string reason =
            error.empty() ? fmt::format("peer '{}' closed connection", peer_desc) : fmt::format("protocol error on connection from '{}': {}", peer_desc, error);

        if (error.empty()) {
            PUBSUB_LOG(logger_, FwLogLevel::Info, "InboundConnectionManager::on_data_ready: {}", reason);
        } else {
            PUBSUB_LOG(logger_, FwLogLevel::Error, "InboundConnectionManager::on_data_ready: {}", reason);
        }

        teardown_connection(id, reason, DeliverLostEventFlag{DeliverLostEventFlag::DeliverLostEvent});
        return;
    }

    if (pause_reads) {
        // Read-side backpressure: deregister EPOLLIN on this socket. The
        // kernel TCP receive window will then close as the kernel buffer
        // fills, propagating backpressure to the peer. We preserve EPOLLOUT
        // if a send is currently in flight so writability events still come
        // through, and always keep EPOLLERR for error detection.
        const int fd = connection.get_fd();
        epoll_event event{};
        event.events = EPOLLERR;
        if (connection.has_sends_to_write()) {
            event.events |= EPOLLOUT;
        }
        event.data.fd = fd;
        if (::epoll_ctl(epoll_fd_, EPOLL_CTL_MOD, fd, &event) == -1) {
            PUBSUB_LOG(logger_, FwLogLevel::Error,
                       "InboundConnectionManager::on_data_ready: epoll_ctl MOD (pause) failed "
                       "for connection from '{}': {}",
                       peer_desc, StringUtils::get_errno_string());
        } else {
            // Reading stops and starts routinely while a thread catches up with its peer, so each stop is said at Debug.
            // The stops for a raw-bytes buffer are also counted, for report_reading_stops() to report together.
            if (!connection.handler()->counts_messages_waiting()) {
                connection.reading_stops().stopped(std::chrono::steady_clock::now());
            }
            PUBSUB_LOG(logger_, FwLogLevel::Debug,
                       "InboundConnectionManager::on_data_ready: read backpressure engaged on "
                       "connection {} from '{}' -- EPOLLIN deregistered",
                       id.get_value(), peer_desc);
        }
    } else if (connection.handler()->has_pending_send()) {
        // flush_wbio() left unsent ciphertext (e.g. EAGAIN during TLS handshake).
        // Arm EPOLLOUT so continue_send() is triggered when the socket drains.
        // Without this, any later send waits in the connection's queue and is never
        // started, because EPOLLOUT never fires.
        const int fd = connection.get_fd();
        epoll_event event{};
        event.events = EPOLLOUT | EPOLLERR;
        if (wants_reads(connection)) {
            event.events |= EPOLLIN;
        }
        event.data.fd = fd;
        if (::epoll_ctl(epoll_fd_, EPOLL_CTL_MOD, fd, &event) == -1) {
            PUBSUB_LOG(logger_, FwLogLevel::Error,
                       "InboundConnectionManager::on_data_ready: epoll_ctl MOD (arm EPOLLOUT) failed "
                       "for connection from '{}': {}",
                       peer_desc, StringUtils::get_errno_string());
        }
    }
}

void InboundConnectionManager::on_write_ready(InboundConnection& connection) {
    const ConnectionID id = connection.id();

    auto [ok, error] = connection.handler()->continue_send();
    if (!ok) {
        const std::string reason = error.empty() ? fmt::format("peer '{}' closed connection", connection.peer_description())
                                                 : fmt::format("send error on connection from '{}': {}", connection.peer_description(), error);
        const FwLogLevel log_level = error.empty() ? FwLogLevel::Info : FwLogLevel::Error;
        PUBSUB_LOG(logger_, log_level, "InboundConnectionManager::on_write_ready: {}", reason);
        teardown_connection(id, reason, DeliverLostEventFlag{DeliverLostEventFlag::DeliverLostEvent});
        return;
    }

    if (connection.handler()->has_pending_send()) {
        return;
    }
    // The send in progress is written. The sends that waited behind it are started next, in order.
    if (!start_waiting_sends(connection)) {
        return;
    }
    if (!connection.handler()->has_pending_send()) {
        // Nothing left to write: stop watching for room to write. Incoming data is watched for only
        // if reads are not paused, by the handler for a full buffer or by the application.
        rearm(connection);
        deliver_owed_writable_notification(connection);
    }
}

void InboundConnectionManager::teardown_connection(ConnectionID id, const std::string& reason, DeliverLostEventFlag deliver_lost_event) {
    auto it = connections_.find(id);
    if (it == connections_.end()) {
        return;
    }

    InboundConnection& connection = *it->second;
    const ThreadID target_thread_id = connection.target_thread_id();

    PUBSUB_LOG(logger_, FwLogLevel::Info, "InboundConnectionManager::teardown_connection: connection {} from '{}': {}", id.get_value(),
               connection.peer_description(), reason);

    // Free any in-flight outbound slab chunk via the handler.
    if (connection.handler()->has_pending_send()) {
        connection.handler()->deallocate_pending_send();
    }

    // Return the chunks of the sends still waiting for this connection; they will never be written.
    connection.waiting_sends().release_all();
    connection.gathered_sends().release_all();

    // Deregister from epoll and fd map.
    const int fd = connection.get_fd();
    if (fd != -1) {
        ::epoll_ctl(epoll_fd_, EPOLL_CTL_DEL, fd, nullptr);
        connections_by_fd_.erase(fd);
    }

    // Deliver ConnectionLost if requested.
    if (deliver_lost_event == DeliverLostEventFlag::DeliverLostEvent) {
        auto* thread = thread_lookup_.get_fast_path_thread(target_thread_id);
        if (thread != nullptr) {
            thread->enqueue(EventMessage::create_connection_lost_event(id, reason));
        }
    }

#ifdef PUBSUB_ITC_FW_THREAD_CHECKS
    connections_owner_.check();
#endif
    connections_.erase(it);
}

void InboundConnectionManager::check_for_inactive_connections() {
    const auto now = std::chrono::steady_clock::now();

    // Phase 1: identify connections that have exceeded the idle timeout, and those whose peers have stopped reading.
    // Collect into a vector first to avoid iterator invalidation when
    // teardown_connection() modifies connections_.
    std::vector<ConnectionID> idle_connections;
    std::vector<ConnectionID> connections_taking_nothing;
    for (const auto& [id, connection] : connections_) {
        if (connection->idle_timeout_exempt()) {
            continue;
        }
        const auto elapsed = now - connection->last_activity_time();
        if (elapsed > config_.socket_maximum_inactivity_interval_) {
            idle_connections.push_back(id);
        } else if (config_.peer_taking_nothing_maximum.count() > 0 && connection->peer_has_taken_nothing_for(now) >= config_.peer_taking_nothing_maximum) {
            connections_taking_nothing.push_back(id);
        }
    }

    // Phase 2: tear down each idle connection.
    for (const ConnectionID& id : idle_connections) {
        auto it = connections_.find(id);
        if (it == connections_.end()) {
            continue; // already torn down by a concurrent event in this loop
        }
        const std::string reason = fmt::format("connection from '{}' closed: no data received for {}s", it->second->peer_description(),
                                               std::chrono::duration_cast<std::chrono::seconds>(config_.socket_maximum_inactivity_interval_).count());

        PUBSUB_LOG(logger_, FwLogLevel::Info, "InboundConnectionManager::check_for_inactive_connections: {}", reason);

        teardown_connection(id, reason, DeliverLostEventFlag{DeliverLostEventFlag::DeliverLostEvent});
    }
    for (const ConnectionID& id : connections_taking_nothing) {
        auto it = connections_.find(id);
        if (it == connections_.end()) {
            continue;
        }
        const std::string reason = fmt::format("connection from '{}' closed: it has taken nothing sent to it for {} ms, and more is waiting to be sent",
                                               it->second->peer_description(), config_.peer_taking_nothing_maximum.count());

        PUBSUB_LOG(logger_, FwLogLevel::Warning, "InboundConnectionManager::check_for_inactive_connections: {}", reason);

        teardown_connection(id, reason, DeliverLostEventFlag{DeliverLostEventFlag::DeliverLostEvent});
    }
}

void InboundConnectionManager::report_reading_stops() {
    const auto now = std::chrono::steady_clock::now();
    for (const auto& [id, connection] : connections_) {
        ReadingStops& reading_stops = connection->reading_stops();
        const int64_t stops = reading_stops.take_stops_to_report();
        if (stops > 0) {
            PUBSUB_LOG(logger_, FwLogLevel::Info,
                       "InboundConnectionManager: connection {} from '{}' is sending faster than its application takes it: reading was stopped {} "
                       "time(s) since the last housekeeping tick",
                       id.get_value(), connection->peer_description(), stops);
        }
        const auto long_stop = reading_stops.long_stop(now, longest_usual_stop);
        if (long_stop.has_value()) {
            PUBSUB_LOG(logger_, FwLogLevel::Warning,
                       "InboundConnectionManager: connection {} from '{}' has not been read for {} ms, because its application is not using what it "
                       "was sent",
                       id.get_value(), connection->peer_description(), std::chrono::duration_cast<std::chrono::milliseconds>(*long_stop).count());
        }
    }
}

bool InboundConnectionManager::process_writable_notification_command(const ReactorControlCommand& command) {
    const ConnectionID cid = command.connection_id_;

    auto it = connections_.find(cid);
    if (it == connections_.end()) {
        return false;
    }

    InboundConnection& connection = *it->second;
    // A request that names no thread comes from the connection's owner, which is then the thread told.
    // One that names a thread comes from a thread pacing its sends on a connection another thread owns.
    const ThreadID thread_to_tell = command.requesting_thread_id_.get_value() == 0 ? connection.target_thread_id() : command.requesting_thread_id_;
    connection.want_writable_notification(thread_to_tell);
    deliver_owed_writable_notification(connection);
    return true;
}

void InboundConnectionManager::deliver_owed_writable_notification(InboundConnection& connection) {
    // Not while anything is left to write: the application asked so as to be paced by its peer, and
    // telling it now would let it build a queue the peer is not reading.
    if (connection.handler()->has_pending_send() || !connection.waiting_sends().empty() || !connection.gathered_sends().empty() ||
        !connection.take_writable_notification_wanted()) {
        return;
    }
    auto* thread = thread_lookup_.get_fast_path_thread(connection.writable_notification_thread_id());
    if (thread != nullptr) {
        thread->enqueue(EventMessage::create_connection_writable_event(connection.id()));
    }
}

SendDisposition InboundConnectionManager::process_send_pdu_command(const ReactorControlCommand& command) {
    auto it = connections_.find(command.connection_id_);
    if (it == connections_.end()) {
        return SendDisposition::NoSuchConnection;
    }
    const WaitingSend send{command.allocator_, command.slab_id_, command.pdu_chunk_ptr_, static_cast<uint32_t>(sizeof(PduHeader)) + command.pdu_byte_count_};
    InboundConnection& connection = *it->second;
    // Gathered, to be written with the others asked for on this connection in this pass, when nothing is in progress or
    // waiting; otherwise it waits behind them, as before (docs/framework/gathering_sends.md).
    if (connection.handler()->writes_gathered() && !connection.handler()->has_pending_send() && connection.waiting_sends().empty()) {
        gather(connection, send);
        return SendDisposition::Started;
    }
    return send_or_wait(connection, send);
}

void InboundConnectionManager::gather(InboundConnection& connection, const WaitingSend& send) {
    GatheredSends& gathered = connection.gathered_sends();
    if (gathered.empty()) {
        gathered_connections_.push_back(connection.id().get_value());
    }
    gathered.add(send);
    if (gathered.full()) {
        write_gathered_now(connection);
    }
}

bool InboundConnectionManager::has_sends_to_write() const {
    for (const auto& [id, connection] : connections_) {
        if (connection->has_sends_to_write() || !connection->gathered_sends().empty()) {
            return true;
        }
    }
    return false;
}

void InboundConnectionManager::write_gathered_sends() {
    for (const int id : gathered_connections_) {
        auto it = connections_.find(ConnectionID{id});
        // A connection closed during the pass has given back its gathered chunks already.
        if (it != connections_.end() && !it->second->gathered_sends().empty()) {
            write_gathered_now(*it->second);
        }
    }
    gathered_connections_.clear();
}

void InboundConnectionManager::write_gathered_now(InboundConnection& connection) {
    const gathered_writing::Step step =
        gathered_writing::write_gathered(connection, config_.connection_waiting_sends_maximum, config_.connection_waiting_bytes_maximum);
    static_cast<void>(after_gathered_write(connection, step));
}

bool InboundConnectionManager::after_gathered_write(InboundConnection& connection, const gathered_writing::Step& step) {
    if (step.short_of_memory && connection.gathered_sends().first_shortage_of_memory()) {
        PUBSUB_LOG(logger_, FwLogLevel::Warning,
                   "InboundConnectionManager: the kernel is short of memory for sends on connection {} from '{}' (ENOBUFS or ENOMEM) -- nothing was "
                   "written, and the sends wait until the socket has room; said once for the connection",
                   connection.id().get_value(), connection.peer_description());
    }
    if (step.result == gathered_writing::Result::failed) {
        const std::string reason = step.error.empty() ? fmt::format("peer '{}' closed connection", connection.peer_description())
                                                      : fmt::format("send error on connection from '{}': {}", connection.peer_description(), step.error);
        const FwLogLevel log_level = step.error.empty() ? FwLogLevel::Info : FwLogLevel::Error;
        PUBSUB_LOG(logger_, log_level, "InboundConnectionManager: {}", reason);
        teardown_connection(connection.id(), reason, DeliverLostEventFlag{DeliverLostEventFlag::DeliverLostEvent});
        return false;
    }
    if (step.result == gathered_writing::Result::must_wait) {
        rearm(connection);
    } else {
        // Everything is written: an application waiting to be told it may send more is told now.
        deliver_owed_writable_notification(connection);
    }
    return true;
}

SendDisposition InboundConnectionManager::process_send_raw_command(const ReactorControlCommand& command) {
    auto it = connections_.find(command.connection_id_);
    if (it == connections_.end()) {
        return SendDisposition::NoSuchConnection;
    }
    const WaitingSend send{command.allocator_, command.slab_id_, command.raw_chunk_ptr_, command.raw_byte_count_};
    return send_or_wait(*it->second, send);
}

SendDisposition InboundConnectionManager::send_or_wait(InboundConnection& connection, const WaitingSend& send) {
    // A send asked for while the connection is still writing an earlier one waits behind it, and so
    // does one asked for while others are already waiting, so that they are written in the order asked.
    if (!connection.handler()->has_pending_send() && connection.waiting_sends().empty()) {
        static_cast<void>(start_send(connection, send));
        return SendDisposition::Started;
    }
    if (connection.waiting_sends().add(send, config_.connection_waiting_sends_maximum, config_.connection_waiting_bytes_maximum)) {
        return SendDisposition::Waiting;
    }

    // The peer is not reading what is sent to it. Its connection is closed rather than allowed to hold
    // memory without limit; the application is told it was lost, and its peer can connect again.
    send.allocator->deallocate(send.slab_id, send.chunk);
    const std::string reason = fmt::format("connection from '{}' closed: it is not reading what is sent to it -- {} sends of {} bytes in all are "
                                           "waiting to be written, the most allowed",
                                           connection.peer_description(), connection.waiting_sends().size(), connection.waiting_sends().bytes());
    PUBSUB_LOG(logger_, FwLogLevel::Warning, "InboundConnectionManager::send_or_wait: {}", reason);
    teardown_connection(connection.id(), reason, DeliverLostEventFlag{DeliverLostEventFlag::DeliverLostEvent});
    return SendDisposition::Waiting;
}

bool InboundConnectionManager::start_send(InboundConnection& connection, const WaitingSend& send) {
    // The handler takes the chunk from here, and returns it to its allocator once the bytes are
    // written or the connection is closed.
    auto [ok, error] = connection.handler()->send_prebuilt(send.allocator, send.slab_id, send.chunk, send.byte_count);
    if (!ok) {
        const std::string reason = error.empty() ? fmt::format("peer '{}' closed connection", connection.peer_description())
                                                 : fmt::format("send error on connection from '{}': {}", connection.peer_description(), error);
        const FwLogLevel log_level = error.empty() ? FwLogLevel::Info : FwLogLevel::Error;
        PUBSUB_LOG(logger_, log_level, "InboundConnectionManager::start_send: {}", reason);
        teardown_connection(connection.id(), reason, DeliverLostEventFlag{DeliverLostEventFlag::DeliverLostEvent});
        return false;
    }
    if (connection.handler()->has_pending_send()) {
        // Not all of it could be written: watch for room to write the rest.
        rearm(connection);
    }
    return true;
}

bool InboundConnectionManager::start_waiting_sends(InboundConnection& connection) {
    if (connection.handler()->writes_gathered()) {
        // Several at a time, with one system call each (docs/framework/gathering_sends.md, section 3.4).
        return after_gathered_write(connection, gathered_writing::write_waiting(connection));
    }
    WaitingSendQueue& waiting = connection.waiting_sends();
    while (!waiting.empty() && !connection.handler()->has_pending_send()) {
        const WaitingSend next = waiting.front();
        waiting.pop_front();
        if (!start_send(connection, next)) {
            return false;
        }
    }
    return true;
}

bool InboundConnectionManager::process_commit_raw_bytes(ConnectionID id, int64_t bytes_consumed) {
    auto it = connections_.find(id);
    if (it == connections_.end()) {
        return false;
    }
    InboundConnection& connection = *it->second;
    const bool resume_reads = connection.handler()->commit_bytes(bytes_consumed);

    if (resume_reads) {
        const auto reported_stop_lasted = connection.reading_stops().started_again(std::chrono::steady_clock::now());
        if (reported_stop_lasted.has_value()) {
            PUBSUB_LOG(logger_, FwLogLevel::Info,
                       "InboundConnectionManager::process_commit_raw_bytes: the application is using what connection {} from '{}' sent again, "
                       "after {} ms",
                       id.get_value(), connection.peer_description(), std::chrono::duration_cast<std::chrono::milliseconds>(*reported_stop_lasted).count());
        }
    }

    if (resume_reads && !connection.reading_paused_by_application()) {
        // Read-side backpressure released: re-register EPOLLIN, unless the application has paused
        // reading too. Preserve EPOLLOUT if a send is currently in flight, and always keep EPOLLERR.
        const int fd = connection.get_fd();
        epoll_event event{};
        event.events = EPOLLIN | EPOLLERR;
        if (connection.has_sends_to_write()) {
            event.events |= EPOLLOUT;
        }
        event.data.fd = fd;
        if (::epoll_ctl(epoll_fd_, EPOLL_CTL_MOD, fd, &event) == -1) {
            PUBSUB_LOG(logger_, FwLogLevel::Error,
                       "InboundConnectionManager::process_commit_raw_bytes: epoll_ctl MOD "
                       "(resume) failed for connection {} from '{}': {}",
                       id.get_value(), connection.peer_description(), StringUtils::get_errno_string());
        } else {
            PUBSUB_LOG(logger_, FwLogLevel::Debug,
                       "InboundConnectionManager::process_commit_raw_bytes: read backpressure "
                       "released on connection {} from '{}' -- EPOLLIN re-registered",
                       id.get_value(), connection.peer_description());
            // Bytes may have accumulated in the kernel TCP receive buffer while
            // EPOLLIN was deregistered. Level-triggered epoll only fires when NEW
            // data arrives after re-registration, so pre-existing bytes would
            // never be delivered without this eager read. If the buffer is empty,
            // recv returns EAGAIN and on_data_ready is a cheap no-op.
            on_data_ready(connection);
        }
    }
    return true;
}

bool InboundConnectionManager::process_disconnect_command(ConnectionID id) {
    if (connections_.count(id) == 0) {
        return false;
    }
    teardown_connection(id, "disconnect requested by application thread", DeliverLostEventFlag{DeliverLostEventFlag::DeliverLostEvent});
    return true;
}

InboundConnection* InboundConnectionManager::find_by_fd(int fd) const {
    auto it = connections_by_fd_.find(fd);
    return (it != connections_by_fd_.end()) ? it->second : nullptr;
}

InboundConnection* InboundConnectionManager::find_by_id(ConnectionID id) const {
    auto it = connections_.find(id);
    return (it != connections_.end()) ? it->second.get() : nullptr;
}

InboundListener* InboundConnectionManager::find_listener_by_fd(int fd) {
    auto it = inbound_listeners_.find(fd);
    return (it != inbound_listeners_.end()) ? &it->second : nullptr;
}

uint16_t InboundConnectionManager::get_listener_port(int index) const {
    if (index < 0 || index >= static_cast<int>(listener_fds_in_registration_order_.size())) {
        throw PreconditionAssertion("InboundConnectionManager::get_listener_port: index out of range", __FILE__, __LINE__);
    }
    const int listen_fd = listener_fds_in_registration_order_[static_cast<size_t>(index)];
    sockaddr_storage address{};
    socklen_t length = sizeof(address);
    if (::getsockname(listen_fd, reinterpret_cast<sockaddr*>(&address), &length) == -1) {
        return 0;
    }
    if (address.ss_family == AF_INET) {
        return ntohs(reinterpret_cast<const sockaddr_in*>(&address)->sin_port);
    }
    if (address.ss_family == AF_INET6) {
        return ntohs(reinterpret_cast<const sockaddr_in6*>(&address)->sin6_port);
    }
    return 0;
}

bool InboundConnectionManager::wants_reads(const InboundConnection& connection) {
    return !connection.handler()->is_reads_paused() && !connection.reading_paused_by_application();
}

void InboundConnectionManager::rearm(InboundConnection& connection) {
    epoll_event event{};
    event.events = EPOLLERR;
    if (wants_reads(connection)) {
        event.events |= EPOLLIN;
    }
    // Watched for room while a message is part written, or while sends wait with none part written, which happens when
    // the socket had no room for any of a gathered write.
    if (connection.handler()->has_pending_send() || !connection.waiting_sends().empty()) {
        event.events |= EPOLLOUT;
    }
    event.data.fd = connection.get_fd();
    if (::epoll_ctl(epoll_fd_, EPOLL_CTL_MOD, connection.get_fd(), &event) == -1) {
        PUBSUB_LOG(logger_, FwLogLevel::Error, "InboundConnectionManager::rearm: epoll_ctl MOD failed for connection {} from '{}': {}",
                   connection.id().get_value(), connection.peer_description(), StringUtils::get_errno_string());
    }
}

bool InboundConnectionManager::pause_reading(ConnectionID id) {
    const auto it = connections_.find(id);
    if (it == connections_.end()) {
        return false;
    }
    it->second->pause_reading_by_application();
    rearm(*it->second);
    return true;
}

bool InboundConnectionManager::deliver_raw_bytes_again(ConnectionID id) {
    const auto it = connections_.find(id);
    if (it == connections_.end()) {
        return false;
    }
    if (it->second->handler() != nullptr) {
        it->second->handler()->deliver_uncommitted_bytes_again();
    }
    return true;
}

bool InboundConnectionManager::resume_reading(ConnectionID id) {
    const auto it = connections_.find(id);
    if (it == connections_.end()) {
        return false;
    }
    it->second->resume_reading_by_application();
    rearm(*it->second);
    return true;
}

bool InboundConnectionManager::limit_messages_waiting(ConnectionID id, std::shared_ptr<MessagesWaitingLimit> limit) {
    const auto it = connections_.find(id);
    if (it == connections_.end()) {
        return false;
    }
    if (!it->second->handler()->limit_messages_waiting(std::move(limit))) {
        PUBSUB_LOG(logger_, FwLogLevel::Error,
                   "InboundConnectionManager::limit_messages_waiting: connection {} from '{}' carries no messages to count -- no limit is set", id.get_value(),
                   it->second->peer_description());
    }
    return true;
}

bool InboundConnectionManager::read_again(ConnectionID id) {
    const auto it = connections_.find(id);
    if (it == connections_.end()) {
        return false;
    }
    rearm(*it->second);
    return true;
}

} // namespaces

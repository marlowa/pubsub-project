// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include <asm-generic/socket.h>
#include <sys/epoll.h>
#include <sys/socket.h>

#include <fmt/format.h>

#include <pubsub_itc_fw/ConnectionID.hpp>
#include <pubsub_itc_fw/ExpandableSlabAllocator.hpp>
#include <pubsub_itc_fw/GatheredWriting.hpp>
#include <pubsub_itc_fw/MessagesWaitingLimit.hpp>
#include <pubsub_itc_fw/NetworkEndpointConfiguration.hpp>
#include <pubsub_itc_fw/OutboundConnection.hpp>
#include <pubsub_itc_fw/QuillLogger.hpp>
#include <pubsub_itc_fw/ReactorConfiguration.hpp>
#include <pubsub_itc_fw/ReactorControlCommand.hpp>
#include <pubsub_itc_fw/ServiceEndpoints.hpp>
#include <pubsub_itc_fw/ServiceRegistry.hpp>
#include <pubsub_itc_fw/ThreadLookupInterface.hpp>

#include <pubsub_itc_fw/ApplicationThread.hpp>
#include <pubsub_itc_fw/EventMessage.hpp>
#include <pubsub_itc_fw/FwLogLevel.hpp>
#include <pubsub_itc_fw/InetAddress.hpp>
#include <pubsub_itc_fw/LoggingMacros.hpp>
#include <pubsub_itc_fw/MillisecondClock.hpp>
#include <pubsub_itc_fw/OutboundConnectionManager.hpp>
#include <pubsub_itc_fw/PduHeader.hpp>
#include <pubsub_itc_fw/StringUtils.hpp>
#include <pubsub_itc_fw/TcpConnector.hpp>
#include <pubsub_itc_fw/WaitingSendQueue.hpp>

namespace pubsub_itc_fw {

OutboundConnectionManager::OutboundConnectionManager(int epoll_fd, const ReactorConfiguration& config, ExpandableSlabAllocator& inbound_allocator,
                                                     const ServiceRegistry& service_registry, ThreadLookupInterface& thread_lookup, QuillLogger& logger)
    : epoll_fd_(epoll_fd)
    , config_(config)
    , inbound_allocator_(inbound_allocator)
    , service_registry_(service_registry)
    , thread_lookup_(thread_lookup)
    , logger_(logger) {
    gathered_connections_.reserve(gathered_connections_reserved);
}

void OutboundConnectionManager::process_connect_command(const ReactorControlCommand& command, ConnectionID id) {
    // connect_to_service resolved and validated the service id (fail-fast on an
    // unknown name), so mapping the id back to its name and endpoints is always
    // valid here.
    const std::string& service_name = service_registry_.service_name(command.service_id_);
    const ServiceEndpoints endpoints = service_registry_.endpoints(command.service_id_);

    const NetworkEndpointConfiguration& primary = endpoints.primary;

    auto [address, address_error] = InetAddress::create(primary.host, primary.port);
    if (!address) {
        schedule_retry(service_name, command.requesting_thread_id_);
        return;
    }

    auto connector = std::make_unique<TcpConnector>();
    auto [connected_immediately, connect_error] = connector->connect(*address);

    if (!connect_error.empty()) {
        schedule_retry(service_name, command.requesting_thread_id_);
        return;
    }

    const int fd = connector->get_fd();

    auto* target_thread = thread_lookup_.get_fast_path_thread(command.requesting_thread_id_);
    if (target_thread == nullptr) {
        PUBSUB_LOG_STR(logger_, FwLogLevel::Error, "OutboundConnectionManager::process_connect_command: requesting thread not found");
        return;
    }

    auto connection = std::make_unique<OutboundConnection>(id, command.requesting_thread_id_, service_name, endpoints, std::move(connector), inbound_allocator_,
                                                           *target_thread, logger_);

    OutboundConnection* connection_pointer = connection.get();
#ifdef PUBSUB_ITC_FW_THREAD_CHECKS
    connections_owner_.check();
#endif
    connections_[id] = std::move(connection);
    connections_by_fd_[fd] = connection_pointer;

    if (connected_immediately) {
        on_connect_ready(*connection_pointer);
    } else {
        epoll_event event{};
        event.events = EPOLLOUT | EPOLLERR;
        event.data.fd = fd;
        if (::epoll_ctl(epoll_fd_, EPOLL_CTL_ADD, fd, &event) == -1) {
            PUBSUB_LOG(logger_, FwLogLevel::Error, "OutboundConnectionManager::process_connect_command: epoll_ctl ADD failed for fd {}", fd);
            teardown_connection(id, "epoll_ctl failed during connect", DeliverLostEventFlag{DeliverLostEventFlag::SuppressLostEvent});
            target_thread->enqueue(EventMessage::create_connection_failed_event("epoll_ctl failed during connect"));
        }
    }
}

// Calls itself at most once: when the connection to the secondary address completes at once. The connection is then
// marked as trying the secondary, so the call does not try another address.
void OutboundConnectionManager::on_connect_ready(OutboundConnection& connection) { // NOLINT(misc-no-recursion)
    auto [connected, error] = connection.connector()->finish_connect();

    if (!connected) {
        if (!error.empty()) {
            if (retry_contexts_.find(connection.service_name()) == retry_contexts_.end()) {
                const bool runtime_failure = ever_established_services_.count(connection.service_name()) > 0;
                PUBSUB_LOG(logger_, runtime_failure ? FwLogLevel::Warning : FwLogLevel::Info,
                           "OutboundConnectionManager::on_connect_ready: finish_connect failed for "
                           "service '{}': {}",
                           connection.service_name(), error);
            }

            const NetworkEndpointConfiguration& secondary = connection.endpoints().secondary;
            if (!connection.is_trying_secondary() && secondary.port != 0) {
                PUBSUB_LOG(logger_, FwLogLevel::Info,
                           "OutboundConnectionManager::on_connect_ready: retrying service '{}' on "
                           "secondary {}:{}",
                           connection.service_name(), secondary.host, secondary.port);

                auto [address, address_error] = InetAddress::create(secondary.host, secondary.port);
                if (!address) {
                    PUBSUB_LOG(logger_, FwLogLevel::Error,
                               "OutboundConnectionManager::on_connect_ready: failed to resolve "
                               "secondary {}:{} -- {}",
                               secondary.host, secondary.port, address_error);
                    teardown_connection(connection.id(), address_error, DeliverLostEventFlag{DeliverLostEventFlag::SuppressLostEvent});
                    auto* thread = thread_lookup_.get_fast_path_thread(connection.requesting_thread_id());
                    if (thread != nullptr) {
                        thread->enqueue(EventMessage::create_connection_failed_event(address_error));
                    }
                    return;
                }

                const int old_fd = connection.get_fd();
                ::epoll_ctl(epoll_fd_, EPOLL_CTL_DEL, old_fd, nullptr);
                connections_by_fd_.erase(old_fd);

                auto new_connector = std::make_unique<TcpConnector>();
                auto [connected_immediately, connect_error] = new_connector->connect(*address);

                if (!connect_error.empty()) {
                    PUBSUB_LOG(logger_, FwLogLevel::Error,
                               "OutboundConnectionManager::on_connect_ready: secondary connect() "
                               "failed for service '{}': {}",
                               connection.service_name(), connect_error);
                    teardown_connection(connection.id(), connect_error, DeliverLostEventFlag{DeliverLostEventFlag::SuppressLostEvent});
                    auto* thread = thread_lookup_.get_fast_path_thread(connection.requesting_thread_id());
                    if (thread != nullptr) {
                        thread->enqueue(EventMessage::create_connection_failed_event(connect_error));
                    }
                    return;
                }

                const int new_fd = new_connector->get_fd();
                connection.retry_with_secondary(std::move(new_connector));
                connections_by_fd_[new_fd] = &connection;

                if (connected_immediately) {
                    on_connect_ready(connection);
                } else {
                    epoll_event event{};
                    event.events = EPOLLOUT | EPOLLERR;
                    event.data.fd = new_fd;
                    ::epoll_ctl(epoll_fd_, EPOLL_CTL_ADD, new_fd, &event);
                }
                return;
            }

            // Save the service name and requesting thread before teardown
            // destroys connection -- accessing connection after teardown_connection is
            // use-after-free since teardown erases connection from the connections_ map.
            const std::string service_name = connection.service_name();
            const ThreadID requesting_thread_id = connection.requesting_thread_id();

            teardown_connection(connection.id(), error, DeliverLostEventFlag{DeliverLostEventFlag::SuppressLostEvent});
            schedule_retry(service_name, requesting_thread_id);
        }
        // else still in progress -- wait for next EPOLLOUT
        return;
    }

    const int fd = connection.get_fd();

    auto socket = connection.connector()->get_connected_socket();
    connection.on_connected(std::move(socket));

    if (config_.socket_send_buffer_size > 0) {
        ::setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &config_.socket_send_buffer_size, sizeof(config_.socket_send_buffer_size));
    }
    if (config_.socket_receive_buffer_size > 0) {
        ::setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &config_.socket_receive_buffer_size, sizeof(config_.socket_receive_buffer_size));
    }

    if (connection.is_tls()) {
        auto [ok, handshake_error] = connection.protocol_handler()->start_outbound_handshake();
        if (!ok) {
            // A copy, not a reference: teardown_connection destroys the connection, and the name is used after it.
            // NOLINTNEXTLINE(performance-unnecessary-copy-initialization)
            const std::string service_name = connection.service_name();
            const ThreadID requesting_thread_id = connection.requesting_thread_id();
            const ConnectionID connection_id = connection.id();
            PUBSUB_LOG(logger_, FwLogLevel::Error, "OutboundConnectionManager::on_connect_ready: TLS handshake initiation failed for service '{}': {}",
                       service_name, handshake_error);
            teardown_connection(connection_id, handshake_error, DeliverLostEventFlag{DeliverLostEventFlag::SuppressLostEvent});
            schedule_retry(service_name, requesting_thread_id);
            return;
        }

        uint32_t epoll_events = EPOLLIN | EPOLLERR;
        if (connection.protocol_handler()->has_pending_send()) {
            epoll_events |= EPOLLOUT;
        }
        epoll_event event{};
        event.events = epoll_events;
        event.data.fd = fd;
        ::epoll_ctl(epoll_fd_, EPOLL_CTL_MOD, fd, &event);

        PUBSUB_LOG(logger_, FwLogLevel::Info, "OutboundConnectionManager::on_connect_ready: TLS handshake initiated for service '{}'",
                   connection.service_name());
        // ConnectionEstablished is delivered from on_data_ready() once the handshake completes.
    } else {
        epoll_event event{};
        event.events = EPOLLIN | EPOLLERR;
        event.data.fd = fd;
        ::epoll_ctl(epoll_fd_, EPOLL_CTL_MOD, fd, &event);

        {
            auto context_iterator = retry_contexts_.find(connection.service_name());
            if (context_iterator != retry_contexts_.end()) {
                const auto elapsed_s =
                    std::chrono::duration_cast<std::chrono::seconds>(std::chrono::steady_clock::now() - context_iterator->second.first_fail_time).count();
                const bool runtime_reconnect = ever_established_services_.count(connection.service_name()) > 0;
                PUBSUB_LOG(logger_, runtime_reconnect ? departure_level() : FwLogLevel::Info, "OutboundConnectionManager: service '{}' reconnected after {}s",
                           connection.service_name(), elapsed_s);
                retry_contexts_.erase(context_iterator);
            } else {
                PUBSUB_LOG(logger_, FwLogLevel::Info, "OutboundConnectionManager::on_connect_ready: connection {} to service '{}' established",
                           connection.id().get_value(), connection.service_name());
            }
            ever_established_services_.insert(connection.service_name());
        }

        auto* thread = thread_lookup_.get_fast_path_thread(connection.requesting_thread_id());
        if (thread != nullptr) {
            thread->enqueue(EventMessage::create_connection_established_event(ConnectionID{connection.id().get_value(), connection.service_name()}));
        }

        // Sends asked for before the connection was established waited for it, and go now, in order.
        if (start_waiting_sends(connection)) {
            deliver_owed_writable_notification(connection);
        }
    }
}

void OutboundConnectionManager::on_data_ready(OutboundConnection& connection) {
    const ConnectionID id = connection.id();
    // Not copied here: this runs each time data arrives, and copying a name of more than 15 characters uses the heap. Each
    // failure below copies it before the teardown, which destroys the connection that holds it.
    const std::string& service_name = connection.service_name();
    const ThreadID requesting_thread_id = connection.requesting_thread_id();

    if (connection.is_tls()) {
        const bool was_established = connection.is_established();

        auto [ok, error, pause_reads] = connection.protocol_handler()->on_data_ready();
        if (!ok) {
            const std::string reason = error.empty() ? fmt::format("peer closed TLS connection on service '{}'", service_name)
                                                     : fmt::format("TLS error on service '{}': {}", service_name, error);
            PUBSUB_LOG(logger_, FwLogLevel::Warning, "OutboundConnectionManager::on_data_ready: {}", reason);
            const std::string retry_service_name = service_name;
            teardown_connection(id, reason,
                                was_established ? DeliverLostEventFlag{DeliverLostEventFlag::DeliverLostEvent}
                                                : DeliverLostEventFlag{DeliverLostEventFlag::SuppressLostEvent});
            schedule_retry(retry_service_name, requesting_thread_id);
            return;
        }

        if (!was_established && connection.protocol_handler()->is_handshake_complete()) {
            connection.mark_as_established();
            {
                auto context_iterator = retry_contexts_.find(service_name);
                if (context_iterator != retry_contexts_.end()) {
                    const auto elapsed_s =
                        std::chrono::duration_cast<std::chrono::seconds>(std::chrono::steady_clock::now() - context_iterator->second.first_fail_time).count();
                    const bool runtime_reconnect = ever_established_services_.count(service_name) > 0;
                    PUBSUB_LOG(logger_, runtime_reconnect ? FwLogLevel::Warning : FwLogLevel::Info,
                               "OutboundConnectionManager: service '{}' reconnected (TLS) after {}s", service_name, elapsed_s);
                    retry_contexts_.erase(context_iterator);
                } else {
                    PUBSUB_LOG(logger_, FwLogLevel::Info,
                               "OutboundConnectionManager::on_data_ready: TLS handshake complete, connection {} to service '{}' established", id.get_value(),
                               service_name);
                }
                ever_established_services_.insert(service_name);
            }
            auto* thread = thread_lookup_.get_fast_path_thread(connection.requesting_thread_id());
            if (thread != nullptr) {
                thread->enqueue(EventMessage::create_connection_established_event(ConnectionID{id.get_value(), service_name}));
            }

            // Sends asked for during the handshake waited for it, and go now, in order.
            if (!start_waiting_sends(connection)) {
                return;
            }
            deliver_owed_writable_notification(connection);
        }

        const bool needs_epoll_mod = pause_reads || connection.protocol_handler()->has_pending_send();
        if (needs_epoll_mod) {
            const int connection_fd = connection.get_fd();
            epoll_event event{};
            event.events = EPOLLERR;
            if (!pause_reads && !connection.reading_paused_by_application()) {
                event.events |= EPOLLIN;
            }
            if (connection.protocol_handler()->has_pending_send()) {
                event.events |= EPOLLOUT;
            }
            event.data.fd = connection_fd;
            ::epoll_ctl(epoll_fd_, EPOLL_CTL_MOD, connection_fd, &event);
        }
        return;
    }

    // PDU path
    auto [ok, error] = connection.parser()->receive();
    if (ok && connection.parser()->stopped_for_messages_waiting()) {
        // The limit's worth of this connection's messages are waiting in the thread's queue: stop watching the socket for
        // incoming data until the thread asks for reading again.
        rearm(connection);
        return;
    }
    if (!ok) {
        const std::string reason = error.empty() ? fmt::format("peer closed connection on service '{}'", service_name)
                                                 : fmt::format("parse error on service '{}': {}", service_name, error);

        PUBSUB_LOG(logger_, error.empty() ? departure_level() : FwLogLevel::Warning, "OutboundConnectionManager::on_data_ready: {}", reason);

        const std::string retry_service_name = service_name;
        teardown_connection(id, reason, DeliverLostEventFlag{DeliverLostEventFlag::DeliverLostEvent});
        schedule_retry(retry_service_name, requesting_thread_id);
    }
}

void OutboundConnectionManager::handle_socket_error(OutboundConnection& connection) {
    // Snapshot before the teardown, which erases the OutboundConnection from connections_ and so
    // takes the service name and the thread the retry has to be issued for with it.
    // A copy, not a reference: teardown_connection destroys the connection, and the name is used after it.
    // NOLINTNEXTLINE(performance-unnecessary-copy-initialization)
    const std::string service_name = connection.service_name();
    const ThreadID requesting_thread_id = connection.requesting_thread_id();
    const ConnectionID id = connection.id();

    int error = 0;
    socklen_t error_length = sizeof(error);
    ::getsockopt(connection.get_fd(), SOL_SOCKET, SO_ERROR, &error, &error_length);
    const std::string reason =
        fmt::format("socket error on connection {} to service '{}': {}", id.get_value(), service_name, StringUtils::get_error_string(error));

    PUBSUB_LOG(logger_, departure_level(), "OutboundConnectionManager::handle_socket_error: {}", reason);
    teardown_connection(id, reason, DeliverLostEventFlag{DeliverLostEventFlag::DeliverLostEvent});
    schedule_retry(service_name, requesting_thread_id);
}

void OutboundConnectionManager::on_write_ready(OutboundConnection& connection) {
    if (connection.is_tls()) {
        auto [ok, error] = connection.protocol_handler()->continue_send();
        if (!ok) {
            // A copy, not a reference: teardown_connection destroys the connection, and the name is used after it.
            // NOLINTNEXTLINE(performance-unnecessary-copy-initialization)
            const std::string service_name = connection.service_name();
            const ThreadID requesting_thread_id = connection.requesting_thread_id();
            const ConnectionID id = connection.id();
            const bool was_established = connection.is_established();
            const std::string reason = fmt::format("TLS send error on service '{}': {}", service_name, error);
            PUBSUB_LOG(logger_, FwLogLevel::Error, "OutboundConnectionManager::on_write_ready: {}", reason);
            teardown_connection(id, reason,
                                was_established ? DeliverLostEventFlag{DeliverLostEventFlag::DeliverLostEvent}
                                                : DeliverLostEventFlag{DeliverLostEventFlag::SuppressLostEvent});
            schedule_retry(service_name, requesting_thread_id);
            return;
        }

        if (connection.protocol_handler()->has_pending_send()) {
            return;
        }
        // The send in progress is written; the sends that waited behind it are started next, in order.
        // Before the handshake completes there is nothing of the application's to start.
        if (connection.is_established() && !start_waiting_sends(connection)) {
            return;
        }
        if (!connection.protocol_handler()->has_pending_send()) {
            // Stop watching for room to write. Set here rather than through rearm(), which leaves a
            // connection still in its handshake alone: a connection left watched for room to write
            // with nothing to write would wake the reactor continuously.
            const int fd = connection.get_fd();
            epoll_event event{};
            event.events = EPOLLERR;
            if (wants_reads(connection)) {
                event.events |= EPOLLIN;
            }
            event.data.fd = fd;
            ::epoll_ctl(epoll_fd_, EPOLL_CTL_MOD, fd, &event);
            deliver_owed_writable_notification(connection);
        }
        return;
    }

    // PDU path. A message may be part written; or, since sends are gathered, nothing may be in progress while sends wait,
    // because the socket had no room for any of them.
    if (connection.has_pending_send()) {
        auto [ok, error] = connection.framer()->continue_send();
        if (!ok) {
            // A copy, not a reference: teardown_connection destroys the connection, and the name is used after it.
            // NOLINTNEXTLINE(performance-unnecessary-copy-initialization)
            const std::string service_name = connection.service_name();
            const ThreadID requesting_thread_id = connection.requesting_thread_id();
            const ConnectionID id = connection.id();
            const std::string reason = fmt::format("send error on service '{}': {}", service_name, error);
            PUBSUB_LOG(logger_, FwLogLevel::Error, "OutboundConnectionManager::on_write_ready: {}", reason);
            teardown_connection(id, reason, DeliverLostEventFlag{DeliverLostEventFlag::DeliverLostEvent});
            schedule_retry(service_name, requesting_thread_id);
            return;
        }

        if (connection.framer()->has_pending_data()) {
            return;
        }
        connection.current_allocator()->deallocate(connection.current_slab_id(), connection.current_chunk_ptr());
        connection.clear_pending_send();
    }

    // The send in progress is written; the sends that waited behind it are started next, in order.
    if (!start_waiting_sends(connection)) {
        return;
    }
    if (!connection.has_pending_send()) {
        rearm(connection);
        deliver_owed_writable_notification(connection);
    }
}

bool OutboundConnectionManager::process_writable_notification_command(const ReactorControlCommand& command) {
    const ConnectionID cid = command.connection_id_;

    auto it = connections_.find(cid);
    if (it == connections_.end()) {
        return false;
    }

    OutboundConnection& connection = *it->second;
    // A request that names no thread comes from the connection's owner, which is then the thread told.
    // One that names a thread comes from a thread pacing its sends on a connection another thread owns.
    const ThreadID thread_to_tell = command.requesting_thread_id_.get_value() == 0 ? connection.requesting_thread_id() : command.requesting_thread_id_;
    connection.want_writable_notification(thread_to_tell);
    deliver_owed_writable_notification(connection);
    return true;
}

void OutboundConnectionManager::deliver_owed_writable_notification(OutboundConnection& connection) {
    // Not before the connection is established, nor while anything is left to write: the application
    // asked so as to be paced by its peer, and telling it now would let it build a queue the peer is
    // not reading.
    if (!connection.is_established() || connection.has_pending_send() || !connection.waiting_sends().empty() || !connection.gathered_sends().empty() ||
        !connection.take_writable_notification_wanted()) {
        return;
    }
    auto* thread = thread_lookup_.get_fast_path_thread(connection.writable_notification_thread_id());
    if (thread != nullptr) {
        thread->enqueue(EventMessage::create_connection_writable_event(ConnectionID{connection.id().get_value(), connection.service_name()}));
    }
}

SendDisposition OutboundConnectionManager::process_send_pdu_command(const ReactorControlCommand& command) {
    auto it = connections_.find(command.connection_id_);
    if (it == connections_.end()) {
        return SendDisposition::NoSuchConnection;
    }
    const WaitingSend send{command.allocator_, command.slab_id_, command.pdu_chunk_ptr_, static_cast<uint32_t>(sizeof(PduHeader)) + command.pdu_byte_count_};
    OutboundConnection& connection = *it->second;
    // Gathered, to be written with the others asked for on this connection in this pass, when nothing is in progress or
    // waiting; otherwise it waits behind them, as before. A TLS connection writes each message on its own
    // (docs/framework/gathering_sends.md, section 3.5).
    if (!connection.is_tls() && connection.is_established() && !connection.has_pending_send() && connection.waiting_sends().empty()) {
        gather(connection, send);
        return SendDisposition::Started;
    }
    return send_or_wait(connection, send);
}

void OutboundConnectionManager::gather(OutboundConnection& connection, const WaitingSend& send) {
    GatheredSends& gathered = connection.gathered_sends();
    if (gathered.empty()) {
        gathered_connections_.push_back(connection.id().get_value());
    }
    gathered.add(send);
    if (gathered.full()) {
        write_gathered_now(connection);
    }
}

bool OutboundConnectionManager::has_sends_to_write() const {
    for (const auto& [id, connection] : connections_) {
        if (connection->has_sends_to_write() || !connection->gathered_sends().empty()) {
            return true;
        }
    }
    return false;
}

void OutboundConnectionManager::write_gathered_sends() {
    for (const int id : gathered_connections_) {
        auto it = connections_.find(ConnectionID{id});
        // A connection closed during the pass has given back its gathered chunks already.
        if (it != connections_.end() && !it->second->gathered_sends().empty()) {
            write_gathered_now(*it->second);
        }
    }
    gathered_connections_.clear();
}

void OutboundConnectionManager::write_gathered_now(OutboundConnection& connection) {
    const gathered_writing::Step step =
        gathered_writing::write_gathered(connection, config_.connection_waiting_sends_maximum, config_.connection_waiting_bytes_maximum);
    static_cast<void>(after_gathered_write(connection, step));
}

bool OutboundConnectionManager::after_gathered_write(OutboundConnection& connection, const gathered_writing::Step& step) {
    if (step.short_of_memory && connection.gathered_sends().first_shortage_of_memory()) {
        PUBSUB_LOG(logger_, FwLogLevel::Warning,
                   "OutboundConnectionManager: the kernel is short of memory for sends on connection {} to '{}' (ENOBUFS or ENOMEM) -- nothing was "
                   "written, and the sends wait until the socket has room; said once for the connection",
                   connection.id().get_value(), connection.service_name());
    }
    if (step.result == gathered_writing::Result::failed) {
        // A copy, not a reference: teardown_connection destroys the connection, and the name is used after it.
        // NOLINTNEXTLINE(performance-unnecessary-copy-initialization)
        const std::string service_name = connection.service_name();
        const ThreadID requesting_thread_id = connection.requesting_thread_id();
        const std::string reason = fmt::format("send error to '{}': {}", service_name, step.error.empty() ? "the peer closed its end" : step.error);
        PUBSUB_LOG(logger_, FwLogLevel::Error, "OutboundConnectionManager: {}", reason);
        teardown_connection(connection.id(), reason, DeliverLostEventFlag{DeliverLostEventFlag::DeliverLostEvent});
        schedule_retry(service_name, requesting_thread_id);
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

SendDisposition OutboundConnectionManager::process_send_raw_command(const ReactorControlCommand& command) {
    auto it = connections_.find(command.connection_id_);
    if (it == connections_.end() || !it->second->is_tls()) {
        // A plain TCP outbound connection carries framed messages, not raw bytes.
        return SendDisposition::NoSuchConnection;
    }
    const WaitingSend send{command.allocator_, command.slab_id_, command.raw_chunk_ptr_, command.raw_byte_count_};
    return send_or_wait(*it->second, send);
}

SendDisposition OutboundConnectionManager::send_or_wait(OutboundConnection& connection, const WaitingSend& send) {
    // A send waits if the connection is not yet established, if it is still writing an earlier send,
    // or if others are already waiting, so that they are written in the order asked.
    if (connection.is_established() && !connection.has_pending_send() && connection.waiting_sends().empty()) {
        static_cast<void>(start_send(connection, send));
        return SendDisposition::Started;
    }
    if (connection.waiting_sends().add(send, config_.connection_waiting_sends_maximum, config_.connection_waiting_bytes_maximum)) {
        return SendDisposition::Waiting;
    }

    // The peer is not reading what is sent to it, or the connection has not been established in all
    // the time these sends took to be asked for. It is closed rather than allowed to hold memory
    // without limit, the application is told it was lost, and a reconnection is scheduled.
    send.allocator->deallocate(send.slab_id, send.chunk);
    const std::string service_name = connection.service_name();
    const ThreadID requesting_thread_id = connection.requesting_thread_id();
    const std::string reason = fmt::format("connection {} to service '{}' closed: it is not reading what is sent to it -- {} sends of {} bytes in all "
                                           "are waiting to be written, the most allowed",
                                           connection.id().get_value(), service_name, connection.waiting_sends().size(), connection.waiting_sends().bytes());
    PUBSUB_LOG(logger_, FwLogLevel::Warning, "OutboundConnectionManager::send_or_wait: {}", reason);
    teardown_connection(connection.id(), reason, DeliverLostEventFlag{DeliverLostEventFlag::DeliverLostEvent});
    schedule_retry(service_name, requesting_thread_id);
    return SendDisposition::Waiting;
}

bool OutboundConnectionManager::start_send(OutboundConnection& connection, const WaitingSend& send) {
    // Not copied here, for the reason on_data_ready gives.
    const std::string& service_name = connection.service_name();
    const ThreadID requesting_thread_id = connection.requesting_thread_id();
    const ConnectionID connection_id = connection.id();

    if (connection.is_tls()) {
        // The TLS handler encrypts the bytes into its own buffer and returns the chunk at once.
        auto [ok, send_error] = connection.protocol_handler()->send_prebuilt(send.allocator, send.slab_id, send.chunk, send.byte_count);
        if (!ok) {
            PUBSUB_LOG(logger_, FwLogLevel::Error, "OutboundConnectionManager::start_send: TLS send error on service '{}': {}", service_name, send_error);
            const std::string retry_service_name = service_name;
            teardown_connection(connection_id, send_error, DeliverLostEventFlag{DeliverLostEventFlag::DeliverLostEvent});
            schedule_retry(retry_service_name, requesting_thread_id);
            return false;
        }
        if (connection.protocol_handler()->has_pending_send()) {
            rearm(connection);
        }
        return true;
    }

    auto [ok, send_error] = connection.framer()->send_prebuilt(static_cast<const uint8_t*>(send.chunk), send.byte_count);
    if (!ok) {
        PUBSUB_LOG(logger_, FwLogLevel::Error, "OutboundConnectionManager::start_send: send error to '{}': {}", service_name, send_error);
        send.allocator->deallocate(send.slab_id, send.chunk);
        const std::string retry_service_name = service_name;
        teardown_connection(connection_id, send_error, DeliverLostEventFlag{DeliverLostEventFlag::DeliverLostEvent});
        schedule_retry(retry_service_name, requesting_thread_id);
        return false;
    }
    if (connection.framer()->has_pending_data()) {
        // Not all of it could be written. The connection keeps the chunk until the rest is, and is
        // watched for room to write it.
        connection.set_pending_send(send.allocator, send.slab_id, send.chunk, send.byte_count);
        rearm(connection);
    } else {
        send.allocator->deallocate(send.slab_id, send.chunk);
    }
    return true;
}

bool OutboundConnectionManager::start_waiting_sends(OutboundConnection& connection) {
    if (!connection.is_tls()) {
        // Several at a time, with one system call each (docs/framework/gathering_sends.md, section 3.4).
        return after_gathered_write(connection, gathered_writing::write_waiting(connection));
    }
    WaitingSendQueue& waiting = connection.waiting_sends();
    while (!waiting.empty() && !connection.has_pending_send()) {
        const WaitingSend next = waiting.front();
        waiting.pop_front();
        if (!start_send(connection, next)) {
            return false;
        }
    }
    return true;
}

bool OutboundConnectionManager::process_commit_raw_bytes(ConnectionID id, int64_t bytes_consumed) {
    auto it = connections_.find(id);
    if (it == connections_.end()) {
        return false;
    }

    const OutboundConnection& connection = *it->second;
    if (!connection.is_tls() || connection.protocol_handler() == nullptr) {
        // PDU connections have no MirroredBuffer; this is a no-op but we own the ID.
        return true;
    }

    const bool resume_reads = connection.protocol_handler()->commit_bytes(bytes_consumed);
    if (resume_reads && !connection.reading_paused_by_application()) {
        const int connection_fd = connection.get_fd();
        epoll_event event{};
        event.events = EPOLLIN | EPOLLERR;
        if (connection.protocol_handler()->has_pending_send()) {
            event.events |= EPOLLOUT;
        }
        event.data.fd = connection_fd;
        ::epoll_ctl(epoll_fd_, EPOLL_CTL_MOD, connection_fd, &event);
    }
    return true;
}

bool OutboundConnectionManager::process_disconnect_command(ConnectionID id) {
    if (connections_.count(id) == 0) {
        return false;
    }
    teardown_connection(id, "disconnect requested by application thread", DeliverLostEventFlag{DeliverLostEventFlag::DeliverLostEvent});
    return true;
}

bool OutboundConnectionManager::process_close_and_reconnect_command(ConnectionID id, const std::string& reason) {
    auto it = connections_.find(id);
    if (it == connections_.end()) {
        return false;
    }
    // Copied before the teardown, which destroys the connection that holds them.
    const std::string service_name = it->second->service_name();
    const ThreadID requesting_thread_id = it->second->requesting_thread_id();
    teardown_connection(id, reason, DeliverLostEventFlag{DeliverLostEventFlag::DeliverLostEvent});
    schedule_retry(service_name, requesting_thread_id);
    return true;
}

void OutboundConnectionManager::schedule_retry(const std::string& service_name, ThreadID requesting_thread_id) {
    ReactorControlCommand retry_command{ReactorControlCommand::CommandTag::Connect};
    retry_command.requesting_thread_id_ = requesting_thread_id;
    // service_name is an already-registered service (it came from a resolved
    // connect), so this resolves to a valid ServiceID.
    retry_command.service_id_ = service_registry_.resolve(service_name);
    const auto now = std::chrono::steady_clock::now();
    pending_retries_[service_name] = PendingRetry(retry_command, now + config_.connect_retry_interval_);

    if (retry_contexts_.find(service_name) == retry_contexts_.end()) {
        // First failure for this service -- log once and create context.
        retry_contexts_[service_name] = RetryContext{now, now};
        const bool runtime_failure = ever_established_services_.count(service_name) > 0;
        const FwLogLevel level = runtime_failure ? departure_level() : FwLogLevel::Info;
        const auto warning_min = std::chrono::duration_cast<std::chrono::minutes>(config_.connect_retry_warning_interval_).count();
        if (warning_min > 0) {
            PUBSUB_LOG(logger_, level,
                       "OutboundConnectionManager: service '{}' failed to connect; "
                       "retrying every {}ms (next reminder in {}min if still down)",
                       service_name, config_.connect_retry_interval_.count(), warning_min);
        } else {
            PUBSUB_LOG(logger_, level,
                       "OutboundConnectionManager: service '{}' failed to connect; "
                       "retrying every {}ms",
                       service_name, config_.connect_retry_interval_.count());
        }
    }
    // Subsequent retries are silent -- handled by periodic reminder in retry_failed_connections().
}

void OutboundConnectionManager::retry_failed_connections(const std::function<ConnectionID()>& next_id_fn) {
    if (pending_retries_.empty()) {
        return;
    }

    const auto now = std::chrono::steady_clock::now();

    // Collect due retries first to avoid modifying the map while iterating.
    std::vector<std::string> due;
    for (const auto& [service_name, retry] : pending_retries_) {
        if (now >= retry.retry_after) {
            due.push_back(service_name);
        }
    }

    for (const std::string& service_name : due) {
        auto it = pending_retries_.find(service_name);
        if (it == pending_retries_.end()) {
            continue;
        }
        const ReactorControlCommand command = it->second.command;
        pending_retries_.erase(it);

        // Emit periodic "still failing" reminder if the warning interval has elapsed.
        auto context_iterator = retry_contexts_.find(service_name);
        if (context_iterator != retry_contexts_.end() && config_.connect_retry_warning_interval_.count() > 0) {
            if (now - context_iterator->second.last_warning_time >= config_.connect_retry_warning_interval_) {
                const auto total_s = std::chrono::duration_cast<std::chrono::seconds>(now - context_iterator->second.first_fail_time).count();
                PUBSUB_LOG(logger_, departure_level(),
                           "OutboundConnectionManager: service '{}' still not connected "
                           "({} seconds disconnected); still retrying every {}ms",
                           service_name, total_s, config_.connect_retry_interval_.count());
                context_iterator->second.last_warning_time = now;
            }
        }

        process_connect_command(command, next_id_fn());
    }
}

bool OutboundConnectionManager::connect_now(ServiceID service_id, const std::function<ConnectionID()>& next_id_fn) {
    if (!service_id.is_valid()) {
        return false;
    }
    const std::string& service_name = service_registry_.service_name(service_id);
    auto it = pending_retries_.find(service_name);
    if (it == pending_retries_.end()) {
        return false;
    }
    const ReactorControlCommand command = it->second.command;
    pending_retries_.erase(it);
    PUBSUB_LOG(logger_, FwLogLevel::Info, "OutboundConnectionManager: service '{}' -- trying to connect again now, at the application's request", service_name);
    process_connect_command(command, next_id_fn());
    return true;
}

void OutboundConnectionManager::check_for_timed_out_connections() {
    const auto now = MillisecondClock::now();

    // Phase 1: identify timed-out connecting connections.
    std::vector<ConnectionID> timed_out;
    for (const auto& [id, connection] : connections_) {
        if (connection->is_connecting()) {
            const auto elapsed = now - connection->connect_started_at();
            if (elapsed > config_.connect_timeout) {
                timed_out.push_back(id);
            }
        }
    }

    // Phase 2: tear down each timed-out connection.
    for (const ConnectionID& id : timed_out) {
        auto it = connections_.find(id);
        if (it == connections_.end()) {
            continue;
        }
        const std::string service_name = it->second->service_name();
        const ThreadID requesting_thread_id = it->second->requesting_thread_id();
        const std::string reason = fmt::format("connect timeout after {}ms for service '{}'",
                                               std::chrono::duration_cast<std::chrono::milliseconds>(config_.connect_timeout).count(), service_name);

        PUBSUB_LOG(logger_, FwLogLevel::Warning, "OutboundConnectionManager::check_for_timed_out_connections: {}", reason);

        teardown_connection(id, reason, DeliverLostEventFlag{DeliverLostEventFlag::SuppressLostEvent});

        auto* thread = thread_lookup_.get_fast_path_thread(requesting_thread_id);
        if (thread != nullptr) {
            thread->enqueue(EventMessage::create_connection_failed_event(reason));
        }

        schedule_retry(service_name, requesting_thread_id);
    }
}

OutboundConnection* OutboundConnectionManager::find_by_fd(int fd) const {
    auto it = connections_by_fd_.find(fd);
    return (it != connections_by_fd_.end()) ? it->second : nullptr;
}

OutboundConnection* OutboundConnectionManager::find_by_id(ConnectionID id) const {
    auto it = connections_.find(id);
    return (it != connections_.end()) ? it->second.get() : nullptr;
}

void OutboundConnectionManager::teardown_connection(ConnectionID id, const std::string& reason, DeliverLostEventFlag deliver_lost_event) {
    auto it = connections_.find(id);
    if (it == connections_.end()) {
        return;
    }

    OutboundConnection& connection = *it->second;

    if (retry_contexts_.find(connection.service_name()) == retry_contexts_.end()) {
        PUBSUB_LOG(logger_, FwLogLevel::Info, "OutboundConnectionManager::teardown_connection: connection {} service '{}': {}", id.get_value(),
                   connection.service_name(), reason);
    }

    // Free any in-flight outbound data.
    if (connection.has_pending_send()) {
        if (connection.is_tls()) {
            // TLS: the slab was freed in send_prebuilt(); only the ciphertext buffer needs clearing.
            connection.protocol_handler()->deallocate_pending_send();
        } else {
            connection.current_allocator()->deallocate(connection.current_slab_id(), connection.current_chunk_ptr());
            connection.clear_pending_send();
        }
    }

    // Return the chunks of the sends still waiting for this connection; they will never be written.
    // None of them has been handed to the framer or the TLS handler yet.
    connection.waiting_sends().release_all();
    connection.gathered_sends().release_all();

    // Deregister from epoll and remove from fd map.
    const int fd = connection.get_fd();
    if (fd != -1) {
        ::epoll_ctl(epoll_fd_, EPOLL_CTL_DEL, fd, nullptr);
        connections_by_fd_.erase(fd);
    } else {
        // finish_connect() called cancel() before teardown, closing the fd and
        // making get_fd() return -1. Epoll auto-removed the closed fd, but the
        // connections_by_fd_ entry still points to this (about-to-be-freed)
        // connection. Scan to remove it before the memory is freed.
        for (auto it2 = connections_by_fd_.begin(); it2 != connections_by_fd_.end(); ++it2) {
            if (it2->second == &connection) {
                connections_by_fd_.erase(it2);
                break;
            }
        }
    }

    // Deliver ConnectionLost if requested and the connection was established.
    if (deliver_lost_event == DeliverLostEventFlag::DeliverLostEvent && connection.is_established()) {
        auto* thread = thread_lookup_.get_fast_path_thread(connection.requesting_thread_id());
        if (thread != nullptr) {
            thread->enqueue(EventMessage::create_connection_lost_event(id, reason));
        }
    }

#ifdef PUBSUB_ITC_FW_THREAD_CHECKS
    connections_owner_.check();
#endif
    connections_.erase(it);
}

bool OutboundConnectionManager::wants_reads(const OutboundConnection& connection) {
    const bool paused_by_handler = connection.protocol_handler() != nullptr && connection.protocol_handler()->is_reads_paused();
    // A connection carrying PDUs without TLS reads with its own parser, which stops when its limit on the messages
    // waiting in the thread's queue is reached.
    const bool paused_by_parser = connection.parser() != nullptr && connection.parser()->stopped_for_messages_waiting();
    return !paused_by_handler && !paused_by_parser && !connection.reading_paused_by_application();
}

void OutboundConnectionManager::rearm(OutboundConnection& connection) {
    if (!connection.is_established()) {
        // Before it is established a connection is watched for the connect completing, not for
        // data; the application's pause takes effect when it is.
        return;
    }
    epoll_event event{};
    event.events = EPOLLERR;
    if (wants_reads(connection)) {
        event.events |= EPOLLIN;
    }
    // Watched for room while a message is part written, or while sends wait with none part written, which happens when
    // the socket had no room for any of a gathered write.
    if (connection.has_pending_send() || !connection.waiting_sends().empty()) {
        event.events |= EPOLLOUT;
    }
    event.data.fd = connection.get_fd();
    if (::epoll_ctl(epoll_fd_, EPOLL_CTL_MOD, connection.get_fd(), &event) == -1) {
        PUBSUB_LOG(logger_, FwLogLevel::Error, "OutboundConnectionManager::rearm: epoll_ctl MOD failed for connection {} to '{}': {}",
                   connection.id().get_value(), connection.service_name(), StringUtils::get_errno_string());
    }
}

bool OutboundConnectionManager::pause_reading(ConnectionID id) {
    const auto it = connections_.find(id);
    if (it == connections_.end()) {
        return false;
    }
    it->second->pause_reading_by_application();
    rearm(*it->second);
    return true;
}

bool OutboundConnectionManager::deliver_raw_bytes_again(ConnectionID id) {
    const auto it = connections_.find(id);
    if (it == connections_.end()) {
        return false;
    }
    if (it->second->protocol_handler() != nullptr) {
        it->second->protocol_handler()->deliver_uncommitted_bytes_again();
    }
    return true;
}

bool OutboundConnectionManager::resume_reading(ConnectionID id) {
    const auto it = connections_.find(id);
    if (it == connections_.end()) {
        return false;
    }
    it->second->resume_reading_by_application();
    rearm(*it->second);
    return true;
}

bool OutboundConnectionManager::limit_messages_waiting(ConnectionID id, std::shared_ptr<MessagesWaitingLimit> limit) {
    const auto it = connections_.find(id);
    if (it == connections_.end()) {
        return false;
    }
    const OutboundConnection& connection = *it->second; // NOLINT(misc-const-correctness)
    if (connection.parser() != nullptr) {
        connection.parser()->set_messages_waiting_limit(std::move(limit));
    } else if (connection.protocol_handler() == nullptr || !connection.protocol_handler()->limit_messages_waiting(std::move(limit))) {
        PUBSUB_LOG(logger_, FwLogLevel::Error,
                   "OutboundConnectionManager::limit_messages_waiting: connection {} to '{}' carries no messages to count -- no limit is set", id.get_value(),
                   connection.service_name());
    }
    return true;
}

bool OutboundConnectionManager::read_again(ConnectionID id) {
    const auto it = connections_.find(id);
    if (it == connections_.end()) {
        return false;
    }
    rearm(*it->second);
    return true;
}

} // namespaces

// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <chrono>
#include <cstddef>
#include <memory>
#include <string>
#include <tuple>
#include <utility> // for std::move

#include <linux/sockios.h>
#include <sys/ioctl.h>

#include <pubsub_itc_fw/IdleTimeoutFlag.hpp>
#include <pubsub_itc_fw/PduFramer.hpp>
#include <pubsub_itc_fw/WaitingSendQueue.hpp>

#include <pubsub_itc_fw/ConnectionID.hpp>
#include <pubsub_itc_fw/InboundConnection.hpp>
#include <pubsub_itc_fw/PreconditionAssertion.hpp>
#include <pubsub_itc_fw/ProtocolHandlerInterface.hpp>
#include <pubsub_itc_fw/TcpSocket.hpp>
#include <pubsub_itc_fw/ThreadID.hpp>

namespace pubsub_itc_fw {

InboundConnection::InboundConnection(const ConnectionID& id, std::unique_ptr<TcpSocket> socket, ThreadID target_thread_id,
                                     std::unique_ptr<ProtocolHandlerInterface> handler, std::string peer_description, IdleTimeoutFlag idle_timeout)
    : id_(id)
    , peer_description_(std::move(peer_description))
    , target_thread_id_(target_thread_id)
    , socket_(std::move(socket))
    , handler_(std::move(handler))
    , last_activity_time_(std::chrono::steady_clock::now())
    , idle_timeout_(idle_timeout) {
    if (socket_ == nullptr) {
        throw PreconditionAssertion("InboundConnection: socket must not be null", __FILE__, __LINE__);
    }
    if (handler_ == nullptr) {
        throw PreconditionAssertion("InboundConnection: handler must not be null", __FILE__, __LINE__);
    }
}

int InboundConnection::get_fd() const {
    return socket_ ? socket_->get_file_descriptor() : -1;
}

std::tuple<bool, std::string, bool> InboundConnection::handle_read() {
    last_activity_time_ = std::chrono::steady_clock::now();
    return handler_->on_data_ready();
}

std::chrono::steady_clock::duration InboundConnection::peer_has_taken_nothing_for(std::chrono::steady_clock::time_point now) {
    int unacknowledged_bytes = 0;
    // A socket that cannot be asked has failed, and the reactor is told of that through epoll.
    if (!has_sends_to_write() || ::ioctl(get_fd(), SIOCOUTQ, &unacknowledged_bytes) == -1) {
        unacknowledged_bytes_.reset();
        return std::chrono::steady_clock::duration::zero();
    }
    if (unacknowledged_bytes_ != unacknowledged_bytes) {
        unacknowledged_bytes_ = unacknowledged_bytes;
        unacknowledged_bytes_same_since_ = now;
    }
    return now - unacknowledged_bytes_same_since_;
}

PduFramer::GatheredOutcome InboundConnection::write_gathered(const WaitingSend* sends, size_t count) {
    if (handler_ == nullptr || !handler_->writes_gathered() || handler_->has_pending_send()) {
        throw PreconditionAssertion("InboundConnection::write_gathered: needs a handler that writes framework messages, with nothing in progress", __FILE__,
                                    __LINE__);
    }
    return handler_->send_gathered(sends, count);
}

} // namespaces

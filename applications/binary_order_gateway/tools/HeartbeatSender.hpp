#pragma once

// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <sys/socket.h>
#include <sys/time.h>

#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <mutex>
#include <thread>
#include <utility>

#include <binary_session.hpp>

namespace binary_order_gateway {

/**
 * @brief Sends the gateway a Heartbeat once in each heartbeat interval, on a thread of its own, for as long as it exists.
 *
 * The gateway ends the session of a member from which nothing has arrived for more than twice the interval the member gave in its Logon.
 * A Heartbeat is sent whether or not anything else has been: the protocol allows it, and the client then need not keep track.
 */
class HeartbeatSender {
  public:
    ~HeartbeatSender() {
        {
            const std::lock_guard<std::mutex> guard(mutex_);
            stopping_ = true;
        }
        wake_.notify_one();
        thread_.join();
    }

    /// @p send sends one Heartbeat on every session the client has. It is called on this object's thread.
    HeartbeatSender(int interval_seconds, std::function<void(const pubsub_itc_fw_app::Heartbeat&)> send)
        : interval_(interval_seconds), send_(std::move(send)), thread_([this] { run(); }) {}

    HeartbeatSender(const HeartbeatSender&) = delete;
    HeartbeatSender& operator=(const HeartbeatSender&) = delete;

  private:
    void run() {
        std::unique_lock<std::mutex> lock(mutex_);
        while (!wake_.wait_for(lock, interval_, [this] { return stopping_; })) {
            lock.unlock();
            pubsub_itc_fw_app::Heartbeat heartbeat{};
            heartbeat.heartbeat_number = ++heartbeats_sent_;
            send_(heartbeat);
            lock.lock();
        }
    }

    std::chrono::seconds interval_;
    std::function<void(const pubsub_itc_fw_app::Heartbeat&)> send_;
    int64_t heartbeats_sent_{0};
    std::mutex mutex_;
    std::condition_variable wake_;
    bool stopping_{false};
    std::thread thread_; // last, so that everything it uses exists before it starts
};

/// How long the gateway may send nothing before it is taken to have gone: more than twice the interval, as the gateway judges a member.
inline int seconds_before_silent(int heartbeat_interval_seconds) {
    return 2 * heartbeat_interval_seconds + 1;
}

/// Makes a read from the gateway fail, with errno EAGAIN, once nothing has arrived for @p seconds.
inline void limit_wait_for_gateway(int socket_fd, int seconds) {
    timeval limit{};
    limit.tv_sec = seconds;
    ::setsockopt(socket_fd, SOL_SOCKET, SO_RCVTIMEO, &limit, sizeof(limit));
}

} // namespaces

// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

/**
 * @file RawBytesProtocolHandlerIntegrationTest.cpp
 * @brief Integration tests for RawBytesProtocolHandler and InboundConnectionManager.
 *
 * Test protocol framing used throughout:
 *   [ uint32_t length (big-endian) ][ payload bytes ]
 *
 * This is deliberately distinct from the framework's PduHeader to make clear
 * that RawBytesProtocolHandler places no constraints on byte stream structure.
 *
 * All connector-side sockets are raw POSIX sockets (::socket / ::connect /
 * ::send / ::recv / ::close). This models the realistic FIX gateway scenario
 * where the connecting client has no knowledge of the framework, and avoids
 * any confusion between framework SendPdu/SendRaw command routing and the
 * raw byte stream that RawBytesProtocolHandler is designed to handle.
 *
 * The listener side uses the full reactor + ApplicationThread machinery,
 * including commit_raw_bytes() and send_raw(), which is the production code
 * path that needs coverage.
 *
 * MirroredBuffer commit contract:
 *   RawBytesProtocolHandler calls on_raw_socket_message() every time new
 *   bytes arrive on the socket. Each call receives a view of ALL currently
 *   unprocessed bytes starting from the tail -- not just the newly arrived
 *   bytes. The tail only advances when the reactor processes a CommitRawBytes
 *   command, which happens asynchronously. Between two on_raw_socket_message()
 *   calls, if the tail has not yet advanced, payload() points to the same
 *   start address and payload_size() may be larger (old bytes + new bytes).
 *
 *   Each EventMessage carries the MirroredBuffer tail position at enqueue time
 *   via tail_position(). The application thread compares this against its last
 *   seen tail to detect unambiguously whether the tail advanced between
 *   deliveries. When it has, bytes_decoded_ is reset to 0 so decoding starts
 *   fresh from the new tail position. This replaces the fragile
 *   available < last_available_ heuristic which breaks when new data arrives
 *   simultaneously with a commit being processed.
 *
 *   Commit policy: only commit when the entire current window has been
 *   consumed (bytes_decoded_ == available). If a partial message remains,
 *   do not commit -- wait for the next EPOLLIN which delivers the partial
 *   bytes together with whatever new bytes arrive. A rogue client that sends
 *   a partial message and goes silent will eventually fill the buffer and be
 *   disconnected by the framework's backpressure mechanism.
 *
 * Tests in this file:
 *
 *   RawByteRoundTrip
 *     Happy-path: raw socket sends one framed message, listener replies via
 *     send_raw(), raw socket reads and verifies the reply.
 *
 *   FragmentedDelivery
 *     The raw socket sends the 4-byte length prefix and the payload bytes in
 *     two separate ::send() calls with a short sleep between them. The listener
 *     must return without acting on the first callback (incomplete message),
 *     then decode correctly when the full message has accumulated.
 *
 *   BurstDelivery
 *     The raw socket sends five framed messages back-to-back before the listener
 *     has had a chance to process any. The listener decodes and commits all
 *     messages, verifying ordering and correct tail advancement.
 *
 *   PeerDisconnect
 *     The raw socket connects and then closes without sending data. The listener
 *     must detect recv==0 and deliver ConnectionLost.
 *
 *   MultipleConnectionsAccepted
 *     Verifies that FrameworkPdu listeners now accept multiple concurrent
 *     connections. The old one-connection-per-listener rule has been removed.
 *     Both connections receive ConnectionEstablished with no interference.
 *
 *   IdleTimeout
 *     The listener is configured with a very short idle timeout. The raw socket
 *     connects and sends nothing. After the interval the reactor must tear down
 *     the connection and deliver ConnectionLost.
 *
 *   LargeReplyContinueSend
 *     The listener replies with a 512 KB frame while the raw socket has a tiny
 *     SO_RCVBUF (4096 bytes), forcing the outbound write to block. The reactor
 *     must call RawBytesProtocolHandler::continue_send() on EPOLLOUT until the
 *     frame drains. The raw socket then reads all bytes and verifies the length.
 *     Covers RawBytesProtocolHandler::continue_send().
 *
 *   TeardownWhilePendingSendFreesChunk
 *     The listener replies with a large frame (tiny SO_RCVBUF), then the raw
 *     socket closes immediately without reading. The reactor detects EPOLLERR or
 *     peer-closed, calls teardown_connection while has_pending_send() is true,
 *     which calls RawBytesProtocolHandler::deallocate_pending_send() to free
 *     the in-flight slab chunk. Covers deallocate_pending_send().
 *
 *   BytesNotCommittedAreDeliveredAgainWhenAsked
 *     The raw socket sends two framed messages in one write and then nothing
 *     more. The listener handles only the first, commits it, and asks for its
 *     bytes again with deliver_raw_bytes_again(). The second message must then
 *     arrive, alone, in an event of its own, though no byte was read after the
 *     first event. Covers RawBytesProtocolHandler::deliver_uncommitted_bytes_again().
 */

#include <arpa/inet.h>
#include <asm-generic/socket.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/poll.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/types.h>
#include <unistd.h>

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <functional>
#include <memory>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <gtest/gtest.h>

#include <pubsub_itc_fw/AllocatorConfiguration.hpp>
#include <pubsub_itc_fw/ApplicationThread.hpp>
#include <pubsub_itc_fw/ApplicationThreadConfiguration.hpp>
#include <pubsub_itc_fw/ConnectionID.hpp>
#include <pubsub_itc_fw/EventMessage.hpp>
#include <pubsub_itc_fw/NetworkEndpointConfiguration.hpp>
#include <pubsub_itc_fw/ProtocolType.hpp>
#include <pubsub_itc_fw/QueueConfiguration.hpp>
#include <pubsub_itc_fw/QuillLogger.hpp>
#include <pubsub_itc_fw/Reactor.hpp>
#include <pubsub_itc_fw/ReactorConfiguration.hpp>
#include <pubsub_itc_fw/ReactorControlCommand.hpp>
#include <pubsub_itc_fw/ServiceRegistry.hpp>
#include <pubsub_itc_fw/ThreadID.hpp>

#include <pubsub_itc_fw/tests_common/LoggerWithSink.hpp>
#include <pubsub_itc_fw/tests_common/TestConfigurations.hpp>

using pubsub_itc_fw::tests_common::LoggerWithSink;
using pubsub_itc_fw::tests_common::make_allocator_config;
using pubsub_itc_fw::tests_common::make_queue_config;
namespace pubsub_itc_fw::tests {

// Test protocol constants

static const std::string request_payload = "HELLO_RAW_SERVER";
static const std::string response_payload = "HELLO_RAW_CLIENT";

static constexpr int64_t raw_buffer_capacity = 65'536;
static constexpr size_t length_prefix_size = sizeof(uint32_t);

// Raw POSIX socket helpers

namespace {

std::string make_framed(const std::string& payload) {
    const uint32_t length_be = htonl(static_cast<uint32_t>(payload.size()));
    std::string frame(length_prefix_size + payload.size(), '\0');
    std::memcpy(frame.data(), &length_be, length_prefix_size);
    std::memcpy(frame.data() + length_prefix_size, payload.data(), payload.size());
    return frame;
}

bool send_all(int socket_fd, const void* bytes_to_send, size_t size) {
    const auto* ptr = static_cast<const char*>(bytes_to_send);
    size_t remaining = size;
    while (remaining > 0) {
        const ssize_t sent = ::send(socket_fd, ptr, remaining, 0);
        if (sent <= 0) {
            return false;
        }
        ptr += sent;
        remaining -= static_cast<size_t>(sent);
    }
    return true;
}

bool recv_all(int socket_fd, void* destination, size_t size) {
    auto* ptr = static_cast<char*>(destination);
    size_t remaining = size;
    while (remaining > 0) {
        const ssize_t received = ::recv(socket_fd, ptr, remaining, 0);
        if (received <= 0) {
            return false;
        }
        ptr += received;
        remaining -= static_cast<size_t>(received);
    }
    return true;
}

std::string recv_framed(int socket_fd) {
    uint32_t length_be = 0;
    if (!recv_all(socket_fd, &length_be, sizeof(length_be))) {
        return {};
    }
    const uint32_t payload_length = ntohl(length_be);
    std::string payload(payload_length, '\0');
    if (!recv_all(socket_fd, payload.data(), payload_length)) {
        return {};
    }
    return payload;
}

int connect_raw_socket(uint16_t port) {
    const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    if (fd == -1) {
        return -1;
    }
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_port = htons(port);
    address.sin_addr.s_addr = inet_addr("127.0.0.1");
    if (::connect(fd, reinterpret_cast<sockaddr*>(&address), sizeof(address)) != 0) {
        ::close(fd);
        return -1;
    }
    // Apply a receive timeout so a dead listener side can never hang a blocking
    // ::recv in the test. The timeout is generous (matches the wait_for default)
    // so it only fires when something has gone wrong.
    timeval timeout{};
    timeout.tv_sec = 5;
    timeout.tv_usec = 0;
    ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
    return fd;
}

// Test protocol decode helpers

std::string try_decode_framed(const uint8_t* data, int available, int64_t& bytes_consumed) {
    bytes_consumed = 0;
    if (available < static_cast<int>(length_prefix_size)) {
        return {};
    }
    uint32_t length_be = 0;
    std::memcpy(&length_be, data, length_prefix_size);
    const uint32_t payload_length = ntohl(length_be);
    const auto total = static_cast<int64_t>(length_prefix_size + payload_length);
    if (available < static_cast<int>(total)) {
        return {};
    }
    std::string payload(reinterpret_cast<const char*>(data + length_prefix_size), payload_length);
    bytes_consumed = total;
    return payload;
}

int decode_all_framed(const uint8_t* data, int available, std::vector<std::string>& results, int64_t& total_consumed) {
    int count = 0;
    total_consumed = 0;
    int remaining = available;
    const uint8_t* ptr = data;
    while (remaining > 0) {
        int64_t consumed = 0;
        std::string payload = try_decode_framed(ptr, remaining, consumed);
        if (consumed == 0) {
            break;
        }
        results.push_back(std::move(payload));
        ptr += consumed;
        remaining -= static_cast<int>(consumed);
        total_consumed += consumed;
        ++count;
    }
    return count;
}

// Application thread helpers

ReactorConfiguration make_reactor_config() {
    ReactorConfiguration configuration{};
    configuration.inactivity_check_interval_ = std::chrono::milliseconds(100);
    configuration.init_phase_timeout_ = std::chrono::milliseconds(5000);
    configuration.shutdown_timeout_ = std::chrono::milliseconds(1000);
    configuration.connect_timeout = std::chrono::milliseconds(2000);
    return configuration;
}

ReactorConfiguration make_short_idle_reactor_config() {
    ReactorConfiguration configuration = make_reactor_config();
    configuration.socket_maximum_inactivity_interval_ = std::chrono::milliseconds(300);
    configuration.inactivity_check_interval_ = std::chrono::milliseconds(50);
    return configuration;
}

} // un-named namespace

// Listener thread: decodes one complete message then replies via send_raw().
// Used by RawByteRoundTrip and FragmentedDelivery.
class RawListenerThread : public ApplicationThread {
  public:
    RawListenerThread(ConstructorToken token, QuillLogger& logger, Reactor& reactor)
        : ApplicationThread(token, logger, reactor, "RawListenerThread", ThreadID{2}, make_queue_config(), make_allocator_config("RawListenerPool"),
                            ApplicationThreadConfiguration{}) {}

    std::atomic<bool> connection_established{false};
    std::atomic<bool> message_received{false};
    std::atomic<bool> reply_sent{false};
    std::atomic<bool> connection_lost{false};
    std::atomic<int> callback_count{0};

    std::string received_payload;
    ConnectionID connection_id{};

  protected:
    void on_connection_established(ConnectionID id) override {
        connection_id = id;
        connection_established.store(true, std::memory_order_release);
    }

    void on_connection_lost(const ConnectionID& /*id*/, const std::string& /*reason*/) override {
        connection_lost.store(true, std::memory_order_release);
        shutdown("peer disconnected");
    }

    void on_raw_socket_message(const EventMessage& message) override {
        callback_count.fetch_add(1, std::memory_order_relaxed);

        const uint8_t* data = message.payload();
        const int available = message.payload_size();

        if (data == nullptr || available <= 0) {
            return;
        }

        // If available shrank, the reactor processed our commit and the tail
        // advanced -- reset decode tracking.
        if (available < last_available_) {
            bytes_decoded_ = 0;
        }
        last_available_ = available;

        const int unprocessed = available - bytes_decoded_;
        if (unprocessed <= 0) {
            return;
        }

        int64_t bytes_consumed = 0;
        const std::string payload = try_decode_framed(data + bytes_decoded_, unprocessed, bytes_consumed);
        if (bytes_consumed == 0) {
            return; // incomplete -- wait for more data
        }

        received_payload = payload;
        message_received.store(true, std::memory_order_release);

        bytes_decoded_ += static_cast<int>(bytes_consumed);
        commit_raw_bytes(connection_id, static_cast<int64_t>(bytes_decoded_));

        const std::string reply = make_framed(response_payload);
        send_raw(connection_id, reply.data(), static_cast<uint32_t>(reply.size()));
        reply_sent.store(true, std::memory_order_release);
    }

    void on_itc_message([[maybe_unused]] const EventMessage& message) override {}

  private:
    int bytes_decoded_{0};
    int last_available_{0};
};

// Listener thread: handles only the first message of what it is given, commits it, and asks for the rest again
// (deliver_raw_bytes_again). Used by BytesNotCommittedAreDeliveredAgainWhenAsked.
class StopsAfterOneMessageThread : public ApplicationThread {
  public:
    StopsAfterOneMessageThread(ConstructorToken token, QuillLogger& logger, Reactor& reactor)
        : ApplicationThread(token, logger, reactor, "StopsAfterOneMessageThread", ThreadID{2}, make_queue_config(), make_allocator_config("StopsAfterOnePool"),
                            ApplicationThreadConfiguration{}) {}

    std::atomic<bool> connection_established{false};
    std::atomic<bool> second_event_seen{false};
    std::atomic<bool> first_event_held_both{false};
    std::string first_message;
    std::string second_event_message;
    int64_t second_event_size{0};
    ConnectionID connection_id{};

  protected:
    void on_connection_established(ConnectionID id) override {
        connection_id = id;
        connection_established.store(true, std::memory_order_release);
    }

    void on_raw_socket_message(const EventMessage& message) override {
        const uint8_t* data = message.payload();
        const int available = message.payload_size();
        if (data == nullptr || available <= 0) {
            return;
        }
        ++events_;
        if (events_ == 1) {
            int64_t first_size = 0;
            first_message = try_decode_framed(data, available, first_size);
            if (first_size == 0) {
                return;
            }
            int64_t second_size = 0;
            static_cast<void>(try_decode_framed(data + first_size, available - static_cast<int>(first_size), second_size));
            first_event_held_both.store(second_size > 0, std::memory_order_release);
            commit_raw_bytes(connection_id, first_size);
            deliver_raw_bytes_again(connection_id);
            return;
        }
        int64_t consumed = 0;
        second_event_message = try_decode_framed(data, available, consumed);
        second_event_size = available;
        commit_raw_bytes(connection_id, consumed);
        second_event_seen.store(true, std::memory_order_release);
    }

    void on_itc_message([[maybe_unused]] const EventMessage& message) override {}

  private:
    int events_{0};
};

// Listener thread: decodes multiple messages from a burst.
// Used by BurstDelivery.
class BurstListenerThread : public ApplicationThread {
  public:
    BurstListenerThread(ConstructorToken token, QuillLogger& logger, Reactor& reactor, int expected_count)
        : ApplicationThread(token, logger, reactor, "BurstListenerThread", ThreadID{2}, make_queue_config(), make_allocator_config("BurstListenerPool"),
                            ApplicationThreadConfiguration{})
        , expected_count_(expected_count) {}

    std::atomic<bool> connection_established{false};
    std::atomic<bool> all_received{false};
    std::atomic<bool> connection_lost{false};

    std::vector<std::string> received_payloads;
    ConnectionID connection_id{};

  protected:
    void on_connection_established(ConnectionID id) override {
        connection_id = id;
        connection_established.store(true, std::memory_order_release);
    }

    void on_connection_lost(const ConnectionID& /*id*/, const std::string& /*reason*/) override {
        connection_lost.store(true, std::memory_order_release);
        shutdown("peer disconnected");
    }

    void on_raw_socket_message(const EventMessage& message) override {
        const uint8_t* data = message.payload();
        const int available = message.payload_size();
        const int64_t tail = message.tail_position();

        if (data == nullptr || available <= 0) {
            return;
        }

        // Positions are counted in the whole stream of bytes received, which is what the tail is: the
        // stream position of the first byte in this delivery's window. Decoding carries on from wherever
        // it has reached, whatever window it is given. A delivery made before the reactor acted on an
        // earlier commit still holds bytes already decoded, and they are not decoded again (BUG-0165).
        if (decoded_through_ < 0) {
            decoded_through_ = tail;
            committed_through_ = tail;
        }
        const int64_t window_end = tail + available;
        const int64_t start = decoded_through_ > tail ? decoded_through_ : tail;
        if (start < window_end) {
            int64_t total_consumed = 0;
            decode_all_framed(data + (start - tail), static_cast<int>(window_end - start), received_payloads, total_consumed);
            decoded_through_ = start + total_consumed;
        }
        // Only commit when the entire current window is decoded. If partial bytes remain, leave them in
        // the buffer -- the next delivery brings them with new bytes. A rogue client sending a partial
        // message and going silent will eventually fill the buffer and be disconnected by the framework.
        if (decoded_through_ == window_end && decoded_through_ > committed_through_) {
            commit_raw_bytes(connection_id, decoded_through_ - committed_through_);
            committed_through_ = decoded_through_;
        }

        if (static_cast<int>(received_payloads.size()) >= expected_count_) {
            all_received.store(true, std::memory_order_release);
        }
    }

    void on_itc_message([[maybe_unused]] const EventMessage& message) override {}

  private:
    int expected_count_;
    // Stream positions: decoded up to here, and committed up to here. -1 before the first delivery.
    int64_t decoded_through_{-1};
    int64_t committed_through_{-1};
};

// Listener thread: tracks connection events only, does not consume bytes.
// Used by PeerDisconnect, MultipleConnectionsAccepted, and IdleTimeout.
class PassiveListenerThread : public ApplicationThread {
  public:
    PassiveListenerThread(ConstructorToken token, QuillLogger& logger, Reactor& reactor)
        : ApplicationThread(token, logger, reactor, "PassiveListenerThread", ThreadID{2}, make_queue_config(), make_allocator_config("PassiveListenerPool"),
                            ApplicationThreadConfiguration{}) {}

    std::atomic<bool> connection_established{false};
    std::atomic<bool> connection_lost{false};
    std::atomic<int> connection_established_count{0};

    ConnectionID connection_id{};

  protected:
    void on_connection_established(ConnectionID id) override {
        connection_id = id;
        connection_established_count.fetch_add(1, std::memory_order_relaxed);
        connection_established.store(true, std::memory_order_release);
    }

    void on_connection_lost(const ConnectionID& /*id*/, const std::string& /*reason*/) override {
        connection_lost.store(true, std::memory_order_release);
        shutdown("connection lost");
    }

    void on_raw_socket_message([[maybe_unused]] const EventMessage& message) override {}
    void on_itc_message([[maybe_unused]] const EventMessage& message) override {}
};

// Test fixture
class RawBytesProtocolHandlerIntegrationTest : public ::testing::Test {
  protected:
    void SetUp() override {
        logger_ = std::make_unique<LoggerWithSink>();
    }

    void TearDown() override {
        current_reactor_ = nullptr;
        logger_.reset();
    }

    /**
     * @brief Sets the reactor that wait_for() consults for liveness.
     *
     * Each test calls this immediately after constructing its reactor so that
     * wait_for() can abort early if the reactor dies (e.g. due to an unhandled
     * exception in the event loop). Without this, a failing reactor would leave
     * every subsequent wait_for() to burn its full timeout, and any blocking
     * client-side ::recv would hang the test indefinitely.
     */
    void set_current_reactor(Reactor& reactor) {
        current_reactor_ = &reactor;
    }

    /**
     * @brief Polls a predicate until it returns true, the reactor dies, or the
     * timeout expires.
     *
     * Returns true only if the predicate became true. Returns false on timeout
     * or on reactor death. On reactor death, reactor_died_ is set so the caller
     * can produce a useful failure message including get_shutdown_reason().
     */
    bool wait_for(const std::function<bool()>& pred, int timeout_ms = 5000) {
        reactor_died_ = false;
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
        while (!pred()) {
            if (current_reactor_ != nullptr && current_reactor_->is_finished()) {
                reactor_died_ = true;
                return false;
            }
            if (std::chrono::steady_clock::now() > deadline) {
                return false;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        return true;
    }

    /**
     * @brief Returns a description of why the most recent wait_for() failed.
     *
     * Names the reactor's shutdown reason if the reactor died during the wait,
     * otherwise reports the wait as a plain timeout. Intended for use as the
     * trailing message on an EXPECT_TRUE(wait_for(...)) so a regression in any
     * reactor code path produces an immediately actionable failure.
     */
    [[nodiscard]] std::string last_wait_failure_description() const {
        if (reactor_died_ && current_reactor_ != nullptr) {
            return "reactor terminated during wait; shutdown reason: " + current_reactor_->get_shutdown_reason();
        }
        return "predicate did not become true within timeout";
    }

    uint16_t start_listener_reactor(Reactor& reactor) {
        EXPECT_TRUE(wait_for([&]() { return reactor.is_initialized(); })) << "Listener reactor did not initialise within timeout";
        const uint16_t port = reactor.get_inbound_listener_port(0);
        EXPECT_NE(port, 0U) << "OS did not assign a valid listening port";
        return port;
    }

    static void shutdown_and_join(Reactor& reactor, std::thread& reactor_thread, const std::string& reason = "test complete") {
        reactor.shutdown(reason);
        if (reactor_thread.joinable()) {
            reactor_thread.join();
        }
    }

    std::unique_ptr<LoggerWithSink> logger_;
    Reactor* current_reactor_{nullptr};
    bool reactor_died_{false};
};

// Test: happy-path round-trip
TEST_F(RawBytesProtocolHandlerIntegrationTest, RawByteRoundTrip) {
    const ServiceRegistry listener_registry;
    auto listener_reactor = std::make_unique<Reactor>(make_reactor_config(), listener_registry, logger_->logger);
    set_current_reactor(*listener_reactor);

    listener_reactor->register_inbound_listener(NetworkEndpointConfiguration{"127.0.0.1", 0}, ThreadID{2}, ProtocolType{ProtocolType::RawBytes},
                                                raw_buffer_capacity);

    auto listener_thread = ApplicationThread::create<RawListenerThread>(logger_->logger, *listener_reactor);
    listener_reactor->register_thread(listener_thread);

    std::thread listener_reactor_thread([&]() { listener_reactor->run(); });
    const uint16_t listen_port = start_listener_reactor(*listener_reactor);

    const int socket_fd = connect_raw_socket(listen_port);
    ASSERT_NE(socket_fd, -1) << "Failed to connect raw socket";

    EXPECT_TRUE(wait_for([&]() { return listener_thread->connection_established.load(std::memory_order_acquire); }))
        << "Listener: ConnectionEstablished not received: " << last_wait_failure_description();

    const std::string frame = make_framed(request_payload);
    ASSERT_TRUE(send_all(socket_fd, frame.data(), frame.size())) << "Failed to send framed request";

    EXPECT_TRUE(wait_for([&]() { return listener_thread->reply_sent.load(std::memory_order_acquire); }))
        << "Listener: reply not sent: " << last_wait_failure_description();

    const std::string reply = recv_framed(socket_fd);
    EXPECT_EQ(reply, response_payload);
    EXPECT_EQ(listener_thread->received_payload, request_payload);

    ::close(socket_fd);

    EXPECT_TRUE(wait_for([&]() { return listener_thread->connection_lost.load(std::memory_order_acquire); }))
        << "Listener: ConnectionLost not received after socket close: " << last_wait_failure_description();

    shutdown_and_join(*listener_reactor, listener_reactor_thread);
}

// Test: fragmented delivery
TEST_F(RawBytesProtocolHandlerIntegrationTest, FragmentedDelivery) {
    const ServiceRegistry listener_registry;
    auto listener_reactor = std::make_unique<Reactor>(make_reactor_config(), listener_registry, logger_->logger);
    set_current_reactor(*listener_reactor);

    listener_reactor->register_inbound_listener(NetworkEndpointConfiguration{"127.0.0.1", 0}, ThreadID{2}, ProtocolType{ProtocolType::RawBytes},
                                                raw_buffer_capacity);

    auto listener_thread = ApplicationThread::create<RawListenerThread>(logger_->logger, *listener_reactor);
    listener_reactor->register_thread(listener_thread);

    std::thread listener_reactor_thread([&]() { listener_reactor->run(); });
    const uint16_t listen_port = start_listener_reactor(*listener_reactor);

    const int socket_fd = connect_raw_socket(listen_port);
    ASSERT_NE(socket_fd, -1) << "Failed to connect raw socket";

    const int one = 1;
    ::setsockopt(socket_fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));

    EXPECT_TRUE(wait_for([&]() { return listener_thread->connection_established.load(std::memory_order_acquire); }))
        << "Listener: ConnectionEstablished not received: " << last_wait_failure_description();

    const uint32_t length_be = htonl(static_cast<uint32_t>(request_payload.size()));
    ASSERT_TRUE(send_all(socket_fd, &length_be, sizeof(length_be))) << "Failed to send length prefix";

    std::this_thread::sleep_for(std::chrono::milliseconds(20));

    ASSERT_TRUE(send_all(socket_fd, request_payload.data(), request_payload.size())) << "Failed to send payload";

    EXPECT_TRUE(wait_for([&]() { return listener_thread->message_received.load(std::memory_order_acquire); }))
        << "Listener: complete message not received after fragmented send: " << last_wait_failure_description();

    EXPECT_TRUE(wait_for([&]() { return listener_thread->reply_sent.load(std::memory_order_acquire); }))
        << "Listener: reply not sent: " << last_wait_failure_description();

    const std::string reply = recv_framed(socket_fd);
    EXPECT_EQ(reply, response_payload);
    EXPECT_EQ(listener_thread->received_payload, request_payload);

    ::close(socket_fd);

    EXPECT_TRUE(wait_for([&]() { return listener_thread->connection_lost.load(std::memory_order_acquire); }))
        << "Listener: ConnectionLost not received: " << last_wait_failure_description();

    shutdown_and_join(*listener_reactor, listener_reactor_thread);
}

// Test: burst delivery
TEST_F(RawBytesProtocolHandlerIntegrationTest, BurstDelivery) {
    const std::vector<std::string> burst_payloads = {"MESSAGE_ONE", "MESSAGE_TWO", "MESSAGE_THREE", "MESSAGE_FOUR", "MESSAGE_FIVE"};
    const int expected_count = static_cast<int>(burst_payloads.size());

    const ServiceRegistry listener_registry;
    auto listener_reactor = std::make_unique<Reactor>(make_reactor_config(), listener_registry, logger_->logger);
    set_current_reactor(*listener_reactor);

    listener_reactor->register_inbound_listener(NetworkEndpointConfiguration{"127.0.0.1", 0}, ThreadID{2}, ProtocolType{ProtocolType::RawBytes},
                                                raw_buffer_capacity);

    auto listener_thread = ApplicationThread::create<BurstListenerThread>(logger_->logger, *listener_reactor, expected_count);
    listener_reactor->register_thread(listener_thread);

    std::thread listener_reactor_thread([&]() { listener_reactor->run(); });
    const uint16_t listen_port = start_listener_reactor(*listener_reactor);

    const int socket_fd = connect_raw_socket(listen_port);
    ASSERT_NE(socket_fd, -1) << "Failed to connect raw socket";

    EXPECT_TRUE(wait_for([&]() { return listener_thread->connection_established.load(std::memory_order_acquire); }))
        << "Listener: ConnectionEstablished not received: " << last_wait_failure_description();

    for (const auto& payload : burst_payloads) {
        const std::string frame = make_framed(payload);
        ASSERT_TRUE(send_all(socket_fd, frame.data(), frame.size())) << "Failed to send burst message: " << payload;
    }

    EXPECT_TRUE(wait_for([&]() { return listener_thread->all_received.load(std::memory_order_acquire); }))
        << "Listener: did not receive all burst messages within timeout: " << last_wait_failure_description();

    ASSERT_EQ(static_cast<int>(listener_thread->received_payloads.size()), expected_count);
    for (int i = 0; i < expected_count; ++i) {
        EXPECT_EQ(listener_thread->received_payloads[i], burst_payloads[i]) << "Mismatch at burst message index " << i;
    }

    ::close(socket_fd);
    shutdown_and_join(*listener_reactor, listener_reactor_thread);
}

// Test: peer disconnect detected by listener (exercises recv==0 path)
TEST_F(RawBytesProtocolHandlerIntegrationTest, PeerDisconnect) {
    const ServiceRegistry listener_registry;
    auto listener_reactor = std::make_unique<Reactor>(make_reactor_config(), listener_registry, logger_->logger);
    set_current_reactor(*listener_reactor);

    listener_reactor->register_inbound_listener(NetworkEndpointConfiguration{"127.0.0.1", 0}, ThreadID{2}, ProtocolType{ProtocolType::RawBytes},
                                                raw_buffer_capacity);

    auto listener_thread = ApplicationThread::create<PassiveListenerThread>(logger_->logger, *listener_reactor);
    listener_reactor->register_thread(listener_thread);

    std::thread listener_reactor_thread([&]() { listener_reactor->run(); });
    const uint16_t listen_port = start_listener_reactor(*listener_reactor);

    const int socket_fd = connect_raw_socket(listen_port);
    ASSERT_NE(socket_fd, -1) << "Failed to connect raw socket";

    EXPECT_TRUE(wait_for([&]() { return listener_thread->connection_established.load(std::memory_order_acquire); }))
        << "Listener: ConnectionEstablished not received: " << last_wait_failure_description();

    ::close(socket_fd);

    EXPECT_TRUE(wait_for([&]() { return listener_thread->connection_lost.load(std::memory_order_acquire); }))
        << "Listener: ConnectionLost not received after peer closed socket: " << last_wait_failure_description();

    shutdown_and_join(*listener_reactor, listener_reactor_thread);
}

// Test: FrameworkPdu listener accepts multiple concurrent connections.
//
// Previously the framework enforced a one-connection-per-listener rule for
// FrameworkPdu listeners. This has been removed -- all listeners now accept
// any number of concurrent connections. This test verifies the new behaviour
// by connecting two clients to a FrameworkPdu listener and confirming that
// both receive ConnectionEstablished and that the first is not disturbed by
// the second.
TEST_F(RawBytesProtocolHandlerIntegrationTest, MultipleConnectionsAccepted) {
    const ServiceRegistry listener_registry;
    auto listener_reactor = std::make_unique<Reactor>(make_reactor_config(), listener_registry, logger_->logger);
    set_current_reactor(*listener_reactor);

    // FrameworkPdu listener -- multiple connections now accepted.
    listener_reactor->register_inbound_listener(NetworkEndpointConfiguration{"127.0.0.1", 0}, ThreadID{2});

    auto listener_thread = ApplicationThread::create<PassiveListenerThread>(logger_->logger, *listener_reactor);
    listener_reactor->register_thread(listener_thread);

    std::thread listener_reactor_thread([&]() { listener_reactor->run(); });
    const uint16_t listen_port = start_listener_reactor(*listener_reactor);

    const int first_fd = connect_raw_socket(listen_port);
    ASSERT_NE(first_fd, -1) << "First socket failed to connect";

    EXPECT_TRUE(wait_for([&]() { return listener_thread->connection_established_count.load(std::memory_order_acquire) >= 1; }))
        << "Listener: ConnectionEstablished not received for first connection: " << last_wait_failure_description();

    const int second_fd = connect_raw_socket(listen_port);
    ASSERT_NE(second_fd, -1) << "Second socket failed to connect";

    EXPECT_TRUE(wait_for([&]() { return listener_thread->connection_established_count.load(std::memory_order_acquire) >= 2; }))
        << "Listener: second ConnectionEstablished not received -- multiple connections not accepted: " << last_wait_failure_description();

    EXPECT_FALSE(listener_thread->connection_lost.load(std::memory_order_acquire)) << "A connection was lost unexpectedly while both clients were connected";

    ::close(second_fd);
    ::close(first_fd);

    shutdown_and_join(*listener_reactor, listener_reactor_thread);
}

// Test: idle timeout teardown
TEST_F(RawBytesProtocolHandlerIntegrationTest, IdleTimeout) {
    const ServiceRegistry listener_registry;
    auto listener_reactor = std::make_unique<Reactor>(make_short_idle_reactor_config(), listener_registry, logger_->logger);
    set_current_reactor(*listener_reactor);

    listener_reactor->register_inbound_listener(NetworkEndpointConfiguration{"127.0.0.1", 0}, ThreadID{2}, ProtocolType{ProtocolType::RawBytes},
                                                raw_buffer_capacity);

    auto listener_thread = ApplicationThread::create<PassiveListenerThread>(logger_->logger, *listener_reactor);
    listener_reactor->register_thread(listener_thread);

    std::thread listener_reactor_thread([&]() { listener_reactor->run(); });
    const uint16_t listen_port = start_listener_reactor(*listener_reactor);

    const int socket_fd = connect_raw_socket(listen_port);
    ASSERT_NE(socket_fd, -1) << "Failed to connect raw socket";

    EXPECT_TRUE(wait_for([&]() { return listener_thread->connection_established.load(std::memory_order_acquire); }))
        << "Listener: ConnectionEstablished not received: " << last_wait_failure_description();

    EXPECT_TRUE(wait_for([&]() { return listener_thread->connection_lost.load(std::memory_order_acquire); }, 2000))
        << "Listener: ConnectionLost not received after idle timeout: " << last_wait_failure_description();

    ::close(socket_fd);
    shutdown_and_join(*listener_reactor, listener_reactor_thread);
}

// Listener thread: on receiving any message sends a large reply
// (512 KB) to force a partial send. Used by LargeReplyContinueSend
// and TeardownWhilePendingSendFreesChunk.

static constexpr size_t large_reply_payload_size = 512 * 1024;
static constexpr int tiny_rcvbuf_size = 4096;

class LargeReplyListenerThread : public ApplicationThread {
  public:
    LargeReplyListenerThread(ConstructorToken token, QuillLogger& logger, Reactor& reactor)
        : ApplicationThread(token, logger, reactor, "LargeReplyListenerThread", ThreadID{2}, make_queue_config(),
                            make_allocator_config("LargeReplyListenerPool"), make_thread_config()) {}

  private:
    static ApplicationThreadConfiguration make_thread_config() {
        ApplicationThreadConfiguration configuration{};
        configuration.outbound_slab_size = 2 * 1024 * 1024;
        return configuration;
    }

  public:
    std::atomic<bool> connection_established{false};
    std::atomic<bool> reply_sent{false};
    std::atomic<bool> connection_lost{false};

    ConnectionID connection_id{};

  protected:
    void on_connection_established(ConnectionID id) override {
        connection_id = id;
        connection_established.store(true, std::memory_order_release);
    }

    void on_connection_lost(const ConnectionID& /*id*/, const std::string& /*reason*/) override {
        connection_lost.store(true, std::memory_order_release);
        shutdown("peer disconnected");
    }

    void on_raw_socket_message(const EventMessage& message) override {
        // Commit the incoming bytes immediately so the buffer stays clear.
        commit_raw_bytes(connection_id, message.payload_size());

        if (reply_sent.load(std::memory_order_acquire)) {
            return;
        }

        // Send a 512 KB reply -- large enough to overflow a 4096-byte SO_RCVBUF
        // and force framer_->has_pending_data() to be true, exercising
        // continue_send() on EPOLLOUT and deallocate_pending_send() on teardown.
        large_reply_.assign(large_reply_payload_size, 'Z');
        send_raw(connection_id, large_reply_.data(), static_cast<uint32_t>(large_reply_.size()));
        reply_sent.store(true, std::memory_order_release);
    }

    void on_itc_message([[maybe_unused]] const EventMessage& message) override {}

  private:
    std::string large_reply_;
};

// Test: large reply forces partial send, exercising continue_send().
TEST_F(RawBytesProtocolHandlerIntegrationTest, LargeReplyContinueSend) {
    const ServiceRegistry listener_registry;

    // Small send buffer on the listener's accepted socket forces the 512 KB
    // reply to block, guaranteeing continue_send() is called on EPOLLOUT.
    ReactorConfiguration listener_configuration = make_reactor_config();
    listener_configuration.socket_send_buffer_size = tiny_rcvbuf_size;

    auto listener_reactor = std::make_unique<Reactor>(listener_configuration, listener_registry, logger_->logger);
    set_current_reactor(*listener_reactor);

    listener_reactor->register_inbound_listener(NetworkEndpointConfiguration{"127.0.0.1", 0}, ThreadID{2}, ProtocolType{ProtocolType::RawBytes},
                                                raw_buffer_capacity);

    auto listener_thread = ApplicationThread::create<LargeReplyListenerThread>(logger_->logger, *listener_reactor);
    listener_reactor->register_thread(listener_thread);

    std::thread listener_reactor_thread([&]() { listener_reactor->run(); });
    const uint16_t listen_port = start_listener_reactor(*listener_reactor);

    const int socket_fd = connect_raw_socket(listen_port);
    ASSERT_NE(socket_fd, -1) << "Failed to connect raw socket";

    EXPECT_TRUE(wait_for([&]() { return listener_thread->connection_established.load(std::memory_order_acquire); }))
        << "Listener: ConnectionEstablished not received: " << last_wait_failure_description();

    // Send a small trigger message so the listener fires its large reply.
    const std::string trigger = make_framed(request_payload);
    ASSERT_TRUE(send_all(socket_fd, trigger.data(), trigger.size())) << "Failed to send trigger message";

    EXPECT_TRUE(wait_for([&]() { return listener_thread->reply_sent.load(std::memory_order_acquire); }))
        << "Listener: large reply not sent: " << last_wait_failure_description();

    // Drain all the reply bytes -- this unblocks EPOLLOUT and drives continue_send().
    std::vector<uint8_t> drain_buffer(65'536);
    size_t total_received = 0;
    while (total_received < large_reply_payload_size) {
        const ssize_t n = ::recv(socket_fd, drain_buffer.data(), drain_buffer.size(), 0);
        if (n <= 0) {
            break;
        }
        total_received += static_cast<size_t>(n);
    }
    EXPECT_EQ(total_received, large_reply_payload_size) << "Did not receive the full large reply";

    ::close(socket_fd);

    EXPECT_TRUE(wait_for([&]() { return listener_thread->connection_lost.load(std::memory_order_acquire); }))
        << "Listener: ConnectionLost not received: " << last_wait_failure_description();

    shutdown_and_join(*listener_reactor, listener_reactor_thread);
}

// Test: peer closes while partial send is in flight, exercising
// deallocate_pending_send() via teardown_connection.
TEST_F(RawBytesProtocolHandlerIntegrationTest, TeardownWhilePendingSendFreesChunk) {
    const ServiceRegistry listener_registry;

    ReactorConfiguration listener_configuration = make_reactor_config();
    listener_configuration.socket_send_buffer_size = tiny_rcvbuf_size;

    auto listener_reactor = std::make_unique<Reactor>(listener_configuration, listener_registry, logger_->logger);
    set_current_reactor(*listener_reactor);

    listener_reactor->register_inbound_listener(NetworkEndpointConfiguration{"127.0.0.1", 0}, ThreadID{2}, ProtocolType{ProtocolType::RawBytes},
                                                raw_buffer_capacity);

    auto listener_thread = ApplicationThread::create<LargeReplyListenerThread>(logger_->logger, *listener_reactor);
    listener_reactor->register_thread(listener_thread);

    std::thread listener_reactor_thread([&]() { listener_reactor->run(); });
    const uint16_t listen_port = start_listener_reactor(*listener_reactor);

    const int socket_fd = connect_raw_socket(listen_port);
    ASSERT_NE(socket_fd, -1) << "Failed to connect raw socket";

    EXPECT_TRUE(wait_for([&]() { return listener_thread->connection_established.load(std::memory_order_acquire); }))
        << "Listener: ConnectionEstablished not received: " << last_wait_failure_description();

    // Trigger the large reply.
    const std::string trigger = make_framed(request_payload);
    ASSERT_TRUE(send_all(socket_fd, trigger.data(), trigger.size())) << "Failed to send trigger message";

    EXPECT_TRUE(wait_for([&]() { return listener_thread->reply_sent.load(std::memory_order_acquire); }))
        << "Listener: large reply not sent: " << last_wait_failure_description();

    // Close immediately without draining -- the listener's partial send is still
    // in flight. The reactor detects the peer-closed condition, calls
    // teardown_connection, which calls deallocate_pending_send() to free the
    // in-flight slab chunk (the uncovered function).
    ::close(socket_fd);

    EXPECT_TRUE(wait_for([&]() { return listener_thread->connection_lost.load(std::memory_order_acquire); }))
        << "Listener: ConnectionLost not received after peer closed: " << last_wait_failure_description();

    shutdown_and_join(*listener_reactor, listener_reactor_thread);
}

// A burst of sends to a connection whose socket is full must all be delivered, in order. When a send
// cannot be written at once, the reactor keeps it in a waiting slot until the socket drains. It must
// not then take a further send for that connection and keep that one in the same slot, which would
// lose the send already waiting there. This is how a FIX member lost 3,271 consecutive execution
// reports in a burst of 21,000, seen as a jump in its message numbering (docs/bug_list.md, BUG-0117).
class NumberedBurstListenerThread : public ApplicationThread {
  public:
    static constexpr int message_count = 5000;
    static constexpr size_t message_size = 100;

    NumberedBurstListenerThread(ConstructorToken token, QuillLogger& logger, Reactor& reactor)
        : ApplicationThread(token, logger, reactor, "NumberedBurstListenerThread", ThreadID{2}, make_queue_config(),
                            make_allocator_config("NumberedBurstListenerPool"), make_thread_config()) {}

    std::atomic<bool> connection_established{false};
    std::atomic<bool> burst_sent{false};
    ConnectionID connection_id{};

  private:
    static ApplicationThreadConfiguration make_thread_config() {
        ApplicationThreadConfiguration configuration{};
        configuration.outbound_slab_size = 2 * 1024 * 1024;
        return configuration;
    }

  protected:
    void on_connection_established(ConnectionID id) override {
        connection_id = id;
        connection_established.store(true, std::memory_order_release);
    }

    void on_connection_lost(const ConnectionID& /*id*/, const std::string& /*reason*/) override {
        shutdown("peer disconnected");
    }

    void on_raw_socket_message(const EventMessage& message) override {
        commit_raw_bytes(connection_id, message.payload_size());
        if (burst_sent.load(std::memory_order_acquire)) {
            return;
        }
        // Each message starts with its number, so the receiver can tell which, if any, are missing.
        std::array<uint8_t, message_size> buffer{};
        for (int64_t number = 0; number < message_count; ++number) {
            buffer.fill(static_cast<uint8_t>(number));
            std::memcpy(buffer.data(), &number, sizeof(number));
            send_raw(connection_id, buffer.data(), static_cast<uint32_t>(buffer.size()));
        }
        burst_sent.store(true, std::memory_order_release);
    }

    void on_itc_message([[maybe_unused]] const EventMessage& message) override {}
};

TEST_F(RawBytesProtocolHandlerIntegrationTest, EverySendOfABurstToAFullSocketIsDeliveredInOrder) {
    const ServiceRegistry listener_registry;
    // A small send buffer on the accepted socket, so the burst fills it almost at once.
    ReactorConfiguration listener_configuration = make_reactor_config();
    listener_configuration.socket_send_buffer_size = tiny_rcvbuf_size;
    auto listener_reactor = std::make_unique<Reactor>(listener_configuration, listener_registry, logger_->logger);
    set_current_reactor(*listener_reactor);
    listener_reactor->register_inbound_listener(NetworkEndpointConfiguration{"127.0.0.1", 0}, ThreadID{2}, ProtocolType{ProtocolType::RawBytes},
                                                raw_buffer_capacity);
    auto listener_thread = ApplicationThread::create<NumberedBurstListenerThread>(logger_->logger, *listener_reactor);
    listener_reactor->register_thread(listener_thread);
    std::thread listener_reactor_thread([&]() { listener_reactor->run(); });
    const uint16_t listen_port = start_listener_reactor(*listener_reactor);

    const int socket_fd = connect_raw_socket(listen_port);
    ASSERT_NE(socket_fd, -1) << "Failed to connect raw socket";
    EXPECT_TRUE(wait_for([&]() { return listener_thread->connection_established.load(std::memory_order_acquire); }))
        << "Listener: ConnectionEstablished not received: " << last_wait_failure_description();

    const std::string trigger = make_framed(request_payload);
    ASSERT_TRUE(send_all(socket_fd, trigger.data(), trigger.size())) << "Failed to send trigger message";
    EXPECT_TRUE(wait_for([&]() { return listener_thread->burst_sent.load(std::memory_order_acquire); }))
        << "Listener: burst not sent: " << last_wait_failure_description();
    // Not reading for a while, so the reactor meets many sends while the socket is full.
    std::this_thread::sleep_for(std::chrono::milliseconds(200));

    // Read until every byte has arrived, or nothing has arrived for two seconds.
    constexpr size_t expected_bytes = NumberedBurstListenerThread::message_count * NumberedBurstListenerThread::message_size;
    std::vector<uint8_t> received;
    received.reserve(expected_bytes);
    std::vector<uint8_t> chunk(65'536);
    while (received.size() < expected_bytes) {
        pollfd waiting{socket_fd, POLLIN, 0};
        if (::poll(&waiting, 1, 2000) <= 0) {
            break;
        }
        const ssize_t n = ::recv(socket_fd, chunk.data(), chunk.size(), 0);
        if (n <= 0) {
            break;
        }
        received.insert(received.end(), chunk.begin(), chunk.begin() + n);
    }
    ::close(socket_fd);
    shutdown_and_join(*listener_reactor, listener_reactor_thread);

    EXPECT_EQ(received.size(), expected_bytes) << "sends were lost: " << (expected_bytes - received.size()) / NumberedBurstListenerThread::message_size
                                               << " message(s) missing";
    // Each message, in order, carries the next number.
    for (size_t index = 0; index + NumberedBurstListenerThread::message_size <= received.size(); index += NumberedBurstListenerThread::message_size) {
        int64_t number = 0;
        std::memcpy(&number, received.data() + index, sizeof(number));
        ASSERT_EQ(number, static_cast<int64_t>(index / NumberedBurstListenerThread::message_size))
            << "message " << index / NumberedBurstListenerThread::message_size << " carries number " << number << ": the ones between are missing";
    }
}

// Test: a thread that stops part-way is handed the rest when it asks, with nothing new read.
TEST_F(RawBytesProtocolHandlerIntegrationTest, BytesNotCommittedAreDeliveredAgainWhenAsked) {
    const ServiceRegistry listener_registry;
    auto listener_reactor = std::make_unique<Reactor>(make_reactor_config(), listener_registry, logger_->logger);
    set_current_reactor(*listener_reactor);

    listener_reactor->register_inbound_listener(NetworkEndpointConfiguration{"127.0.0.1", 0}, ThreadID{2}, ProtocolType{ProtocolType::RawBytes},
                                                raw_buffer_capacity);

    auto listener_thread = ApplicationThread::create<StopsAfterOneMessageThread>(logger_->logger, *listener_reactor);
    listener_reactor->register_thread(listener_thread);

    std::thread listener_reactor_thread([&]() { listener_reactor->run(); });
    const uint16_t listen_port = start_listener_reactor(*listener_reactor);

    const int socket_fd = connect_raw_socket(listen_port);
    ASSERT_NE(socket_fd, -1) << "Failed to connect raw socket";
    EXPECT_TRUE(wait_for([&]() { return listener_thread->connection_established.load(std::memory_order_acquire); }))
        << "Listener: ConnectionEstablished not received: " << last_wait_failure_description();

    const std::string first = make_framed(request_payload);
    const std::string second = make_framed(response_payload);
    const std::string both = first + second;
    ASSERT_TRUE(send_all(socket_fd, both.data(), both.size())) << "Failed to send the two framed messages";

    EXPECT_TRUE(wait_for([&]() { return listener_thread->second_event_seen.load(std::memory_order_acquire); }))
        << "Listener: the bytes it did not commit were not delivered again: " << last_wait_failure_description();
    ASSERT_TRUE(listener_thread->first_event_held_both.load(std::memory_order_acquire))
        << "The two messages arrived in separate reads, so a second event could have come from a read: the test proves nothing";
    EXPECT_EQ(listener_thread->first_message, request_payload);
    EXPECT_EQ(listener_thread->second_event_message, response_payload);
    EXPECT_EQ(listener_thread->second_event_size, static_cast<int64_t>(second.size())) << "the event delivered again starts after what was committed";

    ::close(socket_fd);
    shutdown_and_join(*listener_reactor, listener_reactor_thread);
}

} // namespaces

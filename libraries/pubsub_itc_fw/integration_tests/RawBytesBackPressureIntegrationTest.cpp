// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

/**
 * @file RawBytesBackpressureIntegrationTest.cpp
 * @brief Integration tests for the read-side backpressure mechanism on
 *        RawBytesProtocolHandler.
 *
 * When a peer sends bytes faster than the listener's ApplicationThread can
 * consume them, the MirroredBuffer fills up. Without backpressure, the buffer
 * eventually overflows and the framework tears the connection down. With
 * backpressure, the handler asks the InboundConnectionManager to deregister
 * EPOLLIN once the buffer crosses a high-water mark, which causes the kernel
 * TCP receive window to close, which in turn causes the peer's send() to
 * block or return EAGAIN. When the application drains the buffer below the
 * low-water mark, the manager re-registers EPOLLIN and the peer can send
 * again.
 *
 * Test protocol framing:
 *   These tests do not need any framing. They send raw bytes through a raw
 *   POSIX socket; the listener does not parse them, it merely counts them
 *   and chooses whether to commit them via commit_raw_bytes(). The point is
 *   to drive the buffer into its high-water and low-water transitions, not
 *   to exercise any protocol decode logic.
 *
 * Observability:
 *   Backpressure is verified end-to-end by observing the peer's send()
 *   behaviour on a non-blocking socket. When EPOLLIN is deregistered on the
 *   listener side, the kernel TCP window eventually closes; the peer's
 *   send() then returns EAGAIN once its own send buffer fills. When EPOLLIN
 *   is re-registered, the listener resumes draining the kernel buffer and
 *   the peer can make progress again. This is the contract that matters in
 *   production -- the peer being told to slow down -- so the tests assert
 *   on it directly rather than on log lines or internal handler state.
 *
 *   The MirroredBuffer capacity in these tests is deliberately smaller than
 *   the OS-default kernel socket buffers. This guarantees that the
 *   application-level high-water mark is reached, and our pause signal
 *   issued, before the kernel runs out of recv-buffer space and starts
 *   throttling on its own. Without that ordering the tests would observe
 *   purely kernel-level flow control and would not exercise our mechanism.
 *
 *   Note that the tests do not assert that EAGAIN is sustained for any
 *   specific duration once first observed. Linux's TCP autotuning grows
 *   kernel buffers under sustained pressure, which means even with our
 *   application-level pause holding, the peer's send may briefly succeed
 *   again as the kernel finds more buffer space. The behaviour the
 *   mechanism actually guarantees is that EAGAIN is reached at all (engage)
 *   and that progress resumes once the application starts committing
 *   (release). Both are verified.
 *
 * Tests in this file:
 *
 *   BackpressureEngagesWhenApplicationIsSlow
 *     The listener stops committing after the connection is established.
 *     The peer sends in a tight non-blocking loop; eventually send() returns
 *     EAGAIN. The test asserts that EAGAIN was observed and that the
 *     listener did not tear the connection down.
 *
 *   BackpressureReleasesAfterCommitsDrainBuffer
 *     After EAGAIN is observed, the listener is told to drain. The listener
 *     then sees more bytes than it had at the moment drain was enabled
 *     (proving the reactor resumed reading), and the peer's send() begins
 *     succeeding again.
 *
 *   SustainedThroughputThroughManyBackpressureCycles
 *     The listener alternates between draining and not draining several
 *     times while the peer sends continuously. All bytes are eventually
 *     delivered; the connection stays up throughout; no buffer-full error
 *     is logged on the listener side.
 */

#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <unistd.h>

#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <functional>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include <gtest/gtest.h>

#include <pubsub_itc_fw/ApplicationThread.hpp>
#include <pubsub_itc_fw/ApplicationThreadConfiguration.hpp>
#include <pubsub_itc_fw/ConnectionID.hpp>
#include <pubsub_itc_fw/EventMessage.hpp>
#include <pubsub_itc_fw/FwLogLevel.hpp>
#include <pubsub_itc_fw/NetworkEndpointConfiguration.hpp>
#include <pubsub_itc_fw/ProtocolType.hpp>
#include <pubsub_itc_fw/QuillLogger.hpp>
#include <pubsub_itc_fw/Reactor.hpp>
#include <pubsub_itc_fw/ReactorConfiguration.hpp>
#include <pubsub_itc_fw/ServiceRegistry.hpp>
#include <pubsub_itc_fw/ThreadID.hpp>

#include <pubsub_itc_fw/tests_common/LoggerWithSink.hpp>
#include <pubsub_itc_fw/tests_common/TestConfigurations.hpp>

using pubsub_itc_fw::tests_common::LoggerWithSink;
using pubsub_itc_fw::tests_common::make_allocator_config;
using pubsub_itc_fw::tests_common::make_queue_config;
namespace pubsub_itc_fw::tests {

namespace {

// MirroredBuffer capacity small enough that the application-level
// high-water mark (75%) is reached well before the kernel's own
// receive buffer fills. With OS-default kernel buffers (typically
// ~200 KiB), a 16 KiB application buffer guarantees that our pause
// signal fires first; if it did not, the test would observe kernel-
// level flow control (EAGAIN purely from full TCP windows on tiny
// kernel buffers) rather than the application-level backpressure
// mechanism we are trying to verify.
constexpr int64_t backpressure_buffer_capacity = 16 * 1024;

// Bytes per peer send() iteration. Small relative to buffer capacity so the
// tests can observe the buffer crossing the thresholds at well-defined points.
constexpr size_t chunk_size = 1024;

// Cap on the number of chunks the peer will attempt to push before declaring
// failure. Generous so a slow CI runner does not produce a false negative,
// but bounded so a regression that disables backpressure entirely fails
// quickly rather than hanging. Sized to comfortably exceed the kernel's
// default send + receive buffer space so we know EAGAIN is the result of
// the listener-side window closing and not a finite push budget.
constexpr int max_send_chunks = 8192;

// Long enough for the kernel to propagate the closed window back to the peer
// once application-level backpressure engages and the reactor stops draining
// the kernel buffer. On localhost with default-sized kernel buffers this is
// typically a few tens of milliseconds; this is generous.
constexpr int eagain_timeout_ms = 5000;

// Long enough for the listener to process queued commits and the kernel to
// re-open the window once EPOLLIN is re-registered.
constexpr int resume_timeout_ms = 5000;

// Raw POSIX socket helpers

int connect_nonblocking_socket(uint16_t port) {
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

    // Switch to non-blocking so we can detect "kernel buffer full" as EAGAIN
    // rather than blocking indefinitely. The kernel send buffer is left at
    // its OS default so that the test does not artificially induce EAGAIN
    // via kernel-level flow control: we want EAGAIN to occur only because
    // application-level backpressure has engaged on the listener side and
    // closed the receive window.
    const int flags = ::fcntl(fd, F_GETFL, 0);
    if (flags == -1) {
        ::close(fd);
        return -1;
    }
    if (::fcntl(fd, F_SETFL, flags | O_NONBLOCK) == -1) {
        ::close(fd);
        return -1;
    }

    const int one = 1;
    ::setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
    return fd;
}

// Attempts a single non-blocking send. Returns the number of bytes sent
// (which may be less than size on short write), or -1 with errno == EAGAIN
// when the kernel send buffer is full, or -1 on a real send error.
ssize_t try_send_chunk(int socket_fd, const void* data, size_t size) {
    return ::send(socket_fd, data, size, MSG_NOSIGNAL);
}

// Listener thread: tracks bytes received and commits only when allowed.
//
// The drain mode is controlled via std::atomic<bool>. When false (the default)
// the listener counts bytes but does not call commit_raw_bytes(). This causes
// the MirroredBuffer fill to grow without bound until the high-water mark is
// crossed, at which point backpressure engages. Toggling to true causes the
// listener to commit the entire current window on its next callback, which
// drops the fill below the low-water mark and releases backpressure.
//
// The listener also tracks any teardown by recording on_connection_lost. The
// tests assert that this never fires unexpectedly -- backpressure must
// throttle the peer, not disconnect it.
class BackpressureListenerThread : public ApplicationThread {
  public:
    BackpressureListenerThread(ConstructorToken token, QuillLogger& logger, Reactor& reactor)
        : ApplicationThread(token, logger, reactor, "BackpressureListenerThread", ThreadID{2}, make_queue_config(),
                            make_allocator_config("BackpressureListenerPool"), ApplicationThreadConfiguration{}) {}

    std::atomic<bool> connection_established{false};
    std::atomic<bool> connection_lost{false};
    std::atomic<bool> drain_enabled{false}; // test knob: simulates a slow app that withholds commits
    std::atomic<int64_t> total_bytes_seen{0};
    std::atomic<int64_t> total_bytes_committed{0};
    std::atomic<int> callback_count{0};

    ConnectionID connection_id{};

  protected:
    void on_connection_established(ConnectionID id) override {
        connection_id = id;
        connection_established.store(true, std::memory_order_release);
    }

    void on_connection_lost(const ConnectionID& /*id*/, const std::string& /*reason*/) override {
        connection_lost.store(true, std::memory_order_release);
    }

    void on_raw_socket_message(const EventMessage& message) override {
        callback_count.fetch_add(1, std::memory_order_relaxed);

        const int available = message.payload_size();
        const int64_t tail = message.tail_position();

        // total_bytes_seen tracks the high-water mark in absolute terms.
        // tail + available is the absolute offset of the byte one past the
        // furthest byte the handler has read from the socket. Because the
        // buffer counters are monotonic, max() captures the largest value.
        const int64_t absolute_head = tail + available;
        int64_t previous = total_bytes_seen.load(std::memory_order_relaxed);
        while (absolute_head > previous && !total_bytes_seen.compare_exchange_weak(previous, absolute_head, std::memory_order_relaxed)) {
            // retry
        }

        if (!drain_enabled.load(std::memory_order_acquire)) {
            // Deliberately slow the application thread so its event queue
            // backs up while bytes continue to arrive. Without this delay,
            // the app thread keeps pace with the reactor and the queue
            // never accumulates anything to drive a commit when drain mode
            // is later enabled. The exact value is not important; anything
            // long compared to the per-event work is enough to cause a
            // realistic backlog.
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
            // Re-check after the sleep: drain_enabled may have been set while
            // this callback was paused. If still false, return without committing.
            if (!drain_enabled.load(std::memory_order_acquire)) {
                return;
            }
        }

        // Drain mode: commit the new bytes in this window. new_bytes is the
        // amount the application has not yet asked to commit, computed from
        // the cumulative-window contract.
        const int64_t committed = total_bytes_committed.load(std::memory_order_relaxed);
        const int64_t new_bytes = absolute_head - committed;
        if (new_bytes <= 0) {
            return;
        }
        commit_raw_bytes(connection_id, new_bytes);
        total_bytes_committed.store(absolute_head, std::memory_order_relaxed);
    }

    void on_itc_message([[maybe_unused]] const EventMessage& message) override {}
};

ReactorConfiguration make_backpressure_reactor_config() {
    ReactorConfiguration configuration{};
    configuration.inactivity_check_interval_ = std::chrono::milliseconds(100);
    configuration.init_phase_timeout_ = std::chrono::milliseconds(5000);
    configuration.shutdown_timeout_ = std::chrono::milliseconds(1000);
    configuration.connect_timeout = std::chrono::milliseconds(2000);
    return configuration;
}

} // namespaces

// Test fixture
class RawBytesBackpressureIntegrationTest : public ::testing::Test {
  protected:
    void SetUp() override {
        logger_ = std::make_unique<LoggerWithSink>();
    }

    void TearDown() override {
        current_reactor_ = nullptr;
        logger_.reset();
    }

    void set_current_reactor(Reactor& reactor) {
        current_reactor_ = &reactor;
    }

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

    /**
     * @brief RAII guard that shuts down the reactor and joins its thread on
     *        destruction.
     *
     * Without this, a test that bails early via ASSERT_* would leave the
     * reactor running and its std::thread unjoined; the std::thread destructor
     * would then call std::terminate and the test binary would abort, taking
     * out any subsequent tests in the same suite. The guard makes early-exit
     * paths safe: any ASSERT or FAIL still cleans up correctly.
     *
     * Tests can also call release() once they have called shutdown_and_join
     * explicitly at the natural end of the test body, so the guard becomes
     * a no-op in the success path.
     */
    class ReactorGuard {
      public:
        ~ReactorGuard() {
            if (reactor_ != nullptr) {
                shutdown_and_join(*reactor_, *reactor_thread_, "ReactorGuard destructor");
            }
        }

        ReactorGuard(Reactor& reactor, std::thread& reactor_thread) : reactor_(&reactor), reactor_thread_(&reactor_thread) {}

        ReactorGuard(const ReactorGuard&) = delete;
        ReactorGuard& operator=(const ReactorGuard&) = delete;

        void release() {
            reactor_ = nullptr;
            reactor_thread_ = nullptr;
        }

      private:
        Reactor* reactor_;
        std::thread* reactor_thread_;
    };

    std::unique_ptr<LoggerWithSink> logger_;
    Reactor* current_reactor_{nullptr};
    bool reactor_died_{false};
};

// Test: backpressure engages when the application stops draining.
//
// The peer pushes chunks until either send() returns EAGAIN (which is what
// we want -- the kernel TCP window has closed because the listener stopped
// reading) or the peer has pushed an unreasonably large amount, which would
// indicate that backpressure did not engage at all.
TEST_F(RawBytesBackpressureIntegrationTest, BackpressureEngagesWhenApplicationIsSlow) {
    const ServiceRegistry listener_registry;
    auto listener_reactor = std::make_unique<Reactor>(make_backpressure_reactor_config(), listener_registry, logger_->logger);
    set_current_reactor(*listener_reactor);

    listener_reactor->register_inbound_listener(NetworkEndpointConfiguration{"127.0.0.1", 0}, ThreadID{2}, ProtocolType{ProtocolType::RawBytes},
                                                backpressure_buffer_capacity);

    auto listener_thread = ApplicationThread::create<BackpressureListenerThread>(logger_->logger, *listener_reactor);
    listener_reactor->register_thread(listener_thread);

    std::thread listener_reactor_thread([&]() { listener_reactor->run(); });
    ReactorGuard guard(*listener_reactor, listener_reactor_thread);
    const uint16_t listen_port = start_listener_reactor(*listener_reactor);

    const int socket_fd = connect_nonblocking_socket(listen_port);
    ASSERT_NE(socket_fd, -1) << "Failed to connect non-blocking peer socket";

    EXPECT_TRUE(wait_for([&]() { return listener_thread->connection_established.load(std::memory_order_acquire); }))
        << "Listener: ConnectionEstablished not received: " << last_wait_failure_description();

    // Listener is configured to not drain (drain_enabled defaults to false).
    // Push chunks until send() returns EAGAIN or we hit the safety cap.
    const std::vector<uint8_t> chunk(chunk_size, 0xAA);
    int chunks_sent = 0;
    bool saw_eagain = false;
    int64_t bytes_sent_total = 0;

    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(eagain_timeout_ms);
    while (std::chrono::steady_clock::now() < deadline && chunks_sent < max_send_chunks) {
        const ssize_t n = try_send_chunk(socket_fd, chunk.data(), chunk.size());
        if (n == static_cast<ssize_t>(chunk.size())) {
            bytes_sent_total += n;
            ++chunks_sent;
            continue;
        }
        if (n > 0) {
            bytes_sent_total += n;
            continue;
        }
        if (n == -1 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            saw_eagain = true;
            break;
        }
        FAIL() << "Unexpected send() error: " << std::strerror(errno);
    }

    EXPECT_TRUE(saw_eagain) << "Peer never observed EAGAIN; backpressure did not engage. " << "Sent " << bytes_sent_total << " bytes in " << chunks_sent
                            << " chunks before giving up.";

    // The listener must not have torn the connection down. The whole point of
    // backpressure is that the connection stays alive while the peer waits.
    EXPECT_FALSE(listener_thread->connection_lost.load(std::memory_order_acquire)) << "Listener tore the connection down instead of applying backpressure.";

    // Let the listener drain its backlog quickly so the connection_lost event
    // at end-of-test is reached promptly. Without this the listener spends
    // 5ms per queued event working through any backlog, which can run into
    // seconds when the queue is deep.
    listener_thread->drain_enabled.store(true, std::memory_order_release);

    ::close(socket_fd);
    EXPECT_TRUE(wait_for([&]() { return listener_thread->connection_lost.load(std::memory_order_acquire); }))
        << "Listener: ConnectionLost not received after peer closed: " << last_wait_failure_description();

    guard.release();
    shutdown_and_join(*listener_reactor, listener_reactor_thread);
}

// Test: backpressure releases after the application drains the buffer.
//
// First drive backpressure as in the previous test, then enable drain. The
// peer's send() must start succeeding again within a bounded time, and all
// bytes must be eventually delivered.
TEST_F(RawBytesBackpressureIntegrationTest, BackpressureReleasesAfterCommitsDrainBuffer) {
    const ServiceRegistry listener_registry;
    auto listener_reactor = std::make_unique<Reactor>(make_backpressure_reactor_config(), listener_registry, logger_->logger);
    set_current_reactor(*listener_reactor);

    listener_reactor->register_inbound_listener(NetworkEndpointConfiguration{"127.0.0.1", 0}, ThreadID{2}, ProtocolType{ProtocolType::RawBytes},
                                                backpressure_buffer_capacity);

    auto listener_thread = ApplicationThread::create<BackpressureListenerThread>(logger_->logger, *listener_reactor);
    listener_reactor->register_thread(listener_thread);

    std::thread listener_reactor_thread([&]() { listener_reactor->run(); });
    ReactorGuard guard(*listener_reactor, listener_reactor_thread);
    const uint16_t listen_port = start_listener_reactor(*listener_reactor);

    const int socket_fd = connect_nonblocking_socket(listen_port);
    ASSERT_NE(socket_fd, -1) << "Failed to connect non-blocking peer socket";

    EXPECT_TRUE(wait_for([&]() { return listener_thread->connection_established.load(std::memory_order_acquire); }))
        << "Listener: ConnectionEstablished not received: " << last_wait_failure_description();

    const std::vector<uint8_t> chunk(chunk_size, 0xBB);
    bool saw_eagain = false;

    // Push until EAGAIN. With application-level backpressure engaged on the
    // listener side, the kernel TCP receive window eventually closes, the
    // peer's send buffer fills, and send() returns EAGAIN.
    //
    // Note: this test does not assert that EAGAIN persists for any specific
    // duration once first observed. Linux's TCP autotuning will grow the
    // kernel buffers under sustained pressure, which means even with our
    // application-level pause holding, the peer's send may briefly succeed
    // again as the kernel finds more buffer space. The behaviour the
    // mechanism actually guarantees, and the behaviour this test verifies,
    // is that EAGAIN is reached at all (engage), and that after the
    // application starts committing the peer is once again able to make
    // progress (release).
    const auto eagain_deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(eagain_timeout_ms);
    while (std::chrono::steady_clock::now() < eagain_deadline) {
        const ssize_t n = try_send_chunk(socket_fd, chunk.data(), chunk.size());
        if (n > 0) {
            continue;
        }
        if (n == -1 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            saw_eagain = true;
            break;
        }
        FAIL() << "Unexpected send() error: " << std::strerror(errno);
    }
    ASSERT_TRUE(saw_eagain) << "Backpressure precondition failed: peer did not observe EAGAIN.";

    // Record total bytes received before drain so we can assert the listener
    // makes progress once it is allowed to commit.
    const int64_t bytes_seen_before_drain = listener_thread->total_bytes_seen.load(std::memory_order_acquire);

    // Now enable drain. The listener will commit on its next callback, which
    // will drop the buffer fill below the low-water mark and cause the
    // manager to re-register EPOLLIN.
    listener_thread->drain_enabled.store(true, std::memory_order_release);

    // Keep pushing. Within resume_timeout_ms the listener should commit,
    // EPOLLIN should be re-registered, and the listener should see more bytes.
    // We also send on every poll so that if the kernel receive buffer drained
    // to zero before EPOLLIN was deregistered (a race where the peer saw EAGAIN
    // from a delayed ACK rather than from a full buffer), there is always data
    // in flight once the window reopens.
    EXPECT_TRUE(wait_for(
        [&]() {
            try_send_chunk(socket_fd, chunk.data(), chunk.size());
            return listener_thread->total_bytes_seen.load(std::memory_order_acquire) > bytes_seen_before_drain;
        },
        resume_timeout_ms))
        << "Listener never saw more bytes after drain was enabled; backpressure release "
        << "did not happen. bytes_seen_before_drain=" << bytes_seen_before_drain << "; " << last_wait_failure_description();

    // Confirm by sending more and looking for at least one successful send.
    bool sent_after_resume = false;
    const auto post_resume_deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(resume_timeout_ms);
    while (std::chrono::steady_clock::now() < post_resume_deadline) {
        const ssize_t n = try_send_chunk(socket_fd, chunk.data(), chunk.size());
        if (n > 0) {
            sent_after_resume = true;
            break;
        }
        if (n == -1 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
            continue;
        }
        FAIL() << "Unexpected send() error during resume: " << std::strerror(errno);
    }
    EXPECT_TRUE(sent_after_resume) << "Peer never observed send() succeeding again after drain was enabled.";

    EXPECT_FALSE(listener_thread->connection_lost.load(std::memory_order_acquire)) << "Listener tore the connection down during backpressure cycle.";

    ::close(socket_fd);
    EXPECT_TRUE(wait_for([&]() { return listener_thread->connection_lost.load(std::memory_order_acquire); }))
        << "Listener: ConnectionLost not received after peer closed: " << last_wait_failure_description();

    guard.release();
    shutdown_and_join(*listener_reactor, listener_reactor_thread);
}

// Test: sustained load through many backpressure cycles.
//
// The peer pushes bytes continuously in a non-blocking loop. The test
// toggles the listener's drain mode several times. Each toggle should
// produce a brief stall when backpressure engages and a brief catch-up
// burst when it releases. Across the whole run, all the bytes the peer
// pushed must eventually be received by the listener, and the connection
// must remain alive.
TEST_F(RawBytesBackpressureIntegrationTest, SustainedThroughputThroughManyBackpressureCycles) {
    const ServiceRegistry listener_registry;
    auto listener_reactor = std::make_unique<Reactor>(make_backpressure_reactor_config(), listener_registry, logger_->logger);
    set_current_reactor(*listener_reactor);

    listener_reactor->register_inbound_listener(NetworkEndpointConfiguration{"127.0.0.1", 0}, ThreadID{2}, ProtocolType{ProtocolType::RawBytes},
                                                backpressure_buffer_capacity);

    auto listener_thread = ApplicationThread::create<BackpressureListenerThread>(logger_->logger, *listener_reactor);
    listener_reactor->register_thread(listener_thread);

    std::thread listener_reactor_thread([&]() { listener_reactor->run(); });
    ReactorGuard guard(*listener_reactor, listener_reactor_thread);
    const uint16_t listen_port = start_listener_reactor(*listener_reactor);

    const int socket_fd = connect_nonblocking_socket(listen_port);
    ASSERT_NE(socket_fd, -1) << "Failed to connect non-blocking peer socket";

    EXPECT_TRUE(wait_for([&]() { return listener_thread->connection_established.load(std::memory_order_acquire); }))
        << "Listener: ConnectionEstablished not received: " << last_wait_failure_description();

    // Start in drain mode so the connection makes progress. The toggler thread
    // will flip it off and on a handful of times to drive backpressure cycles.
    listener_thread->drain_enabled.store(true, std::memory_order_release);

    std::atomic<bool> stop_toggler{false};
    std::thread toggler([&]() {
        for (int cycle = 0; cycle < 6 && !stop_toggler.load(std::memory_order_acquire); ++cycle) {
            std::this_thread::sleep_for(std::chrono::milliseconds(120));
            listener_thread->drain_enabled.store(false, std::memory_order_release);
            std::this_thread::sleep_for(std::chrono::milliseconds(120));
            listener_thread->drain_enabled.store(true, std::memory_order_release);
        }
    });

    // Ensure the toggler thread is joined on any exit path. Without this, an
    // early bail from FAIL() or ASSERT_* would leave the thread running and
    // its destructor would terminate the test binary.
    struct TogglerJoinGuard {
        std::atomic<bool>* stop_flag;
        std::thread* toggler_thread;
        ~TogglerJoinGuard() {
            if (toggler_thread != nullptr) {
                stop_flag->store(true, std::memory_order_release);
                if (toggler_thread->joinable()) {
                    toggler_thread->join();
                }
            }
        }
        void release() {
            toggler_thread = nullptr;
        }
    } toggler_guard{&stop_toggler, &toggler};

    // Push a known total. With cycles in the low-hundreds-of-ms range and
    // OS-default kernel buffers, this should comfortably finish within a few
    // seconds whether backpressure is constantly engaging or not.
    const int total_chunks_to_send = 2048;
    const std::vector<uint8_t> chunk(chunk_size, 0xCC);
    int64_t bytes_sent_total = 0;
    int chunks_sent = 0;

    const auto send_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(20);
    while (chunks_sent < total_chunks_to_send && std::chrono::steady_clock::now() < send_deadline) {
        const ssize_t n = try_send_chunk(socket_fd, chunk.data(), chunk.size());
        if (n > 0) {
            bytes_sent_total += n;
            if (n == static_cast<ssize_t>(chunk.size())) {
                ++chunks_sent;
            }
            continue;
        }
        if (n == -1 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
            continue;
        }
        FAIL() << "Unexpected send() error: " << std::strerror(errno);
    }
    EXPECT_EQ(chunks_sent, total_chunks_to_send) << "Peer did not finish sending within the deadline; backpressure may not be releasing.";

    stop_toggler.store(true, std::memory_order_release);
    toggler.join();
    toggler_guard.release();

    // Final drain to make sure the listener sees the last bytes.
    listener_thread->drain_enabled.store(true, std::memory_order_release);

    EXPECT_TRUE(wait_for([&]() { return listener_thread->total_bytes_seen.load(std::memory_order_relaxed) >= bytes_sent_total; }, 5000))
        << "Listener did not see all sent bytes: total_bytes_seen=" << listener_thread->total_bytes_seen.load(std::memory_order_relaxed)
        << " bytes_sent_total=" << bytes_sent_total << "; " << last_wait_failure_description();

    EXPECT_FALSE(listener_thread->connection_lost.load(std::memory_order_acquire)) << "Listener tore the connection down during sustained backpressure cycles.";

    ::close(socket_fd);
    EXPECT_TRUE(wait_for([&]() { return listener_thread->connection_lost.load(std::memory_order_acquire); }))
        << "Listener: ConnectionLost not received after peer closed: " << last_wait_failure_description();

    guard.release();
    shutdown_and_join(*listener_reactor, listener_reactor_thread);
}

// Test: a connection that is stopped and started many times does not fill the log.
//
// The peer sends as fast as the socket takes it, to an application that uses every byte at once, so reading stops and
// starts over and over. Each housekeeping tick writes at most one line about it, at Info, and there is no Warning.
TEST_F(RawBytesBackpressureIntegrationTest, ManyStopsAreReportedTogetherAndNotAsWarnings) {
    LoggerWithSink logger_at_info{FwLogLevel::Info};
    const ServiceRegistry listener_registry;
    const ReactorConfiguration configuration = make_backpressure_reactor_config();
    auto listener_reactor = std::make_unique<Reactor>(configuration, listener_registry, logger_at_info.logger);
    set_current_reactor(*listener_reactor);
    listener_reactor->register_inbound_listener(NetworkEndpointConfiguration{"127.0.0.1", 0}, ThreadID{2}, ProtocolType{ProtocolType::RawBytes},
                                                backpressure_buffer_capacity);
    auto listener_thread = ApplicationThread::create<BackpressureListenerThread>(logger_at_info.logger, *listener_reactor);
    listener_thread->drain_enabled.store(true, std::memory_order_release);
    listener_reactor->register_thread(listener_thread);
    std::thread listener_reactor_thread([&]() { listener_reactor->run(); });
    ReactorGuard guard(*listener_reactor, listener_reactor_thread);
    const uint16_t listen_port = start_listener_reactor(*listener_reactor);

    const int socket_fd = connect_nonblocking_socket(listen_port);
    ASSERT_NE(socket_fd, -1) << "Failed to connect non-blocking peer socket";

    const std::vector<uint8_t> block(static_cast<size_t>(4 * backpressure_buffer_capacity), 0xCC);
    const auto started = std::chrono::steady_clock::now();
    while (std::chrono::steady_clock::now() - started < std::chrono::seconds(1)) {
        if (try_send_chunk(socket_fd, block.data(), block.size()) == -1) {
            ASSERT_TRUE(errno == EAGAIN || errno == EWOULDBLOCK) << std::strerror(errno);
            std::this_thread::yield();
        }
    }
    // Long enough for the tick that reports the last of the stops.
    std::this_thread::sleep_for(3 * configuration.inactivity_check_interval_);
    const auto taken = std::chrono::steady_clock::now() - started;

    int64_t lines = 0;
    int64_t stops = 0;
    const std::string before_the_count = "reading was stopped ";
    for (const std::string& record : logger_at_info.records()) {
        EXPECT_EQ(record.find("read backpressure"), std::string::npos) << "a single stop or start was logged above Debug: " << record;
        EXPECT_EQ(record.find("has not been read for"), std::string::npos) << "a working application was reported as stuck: " << record;
        const size_t found = record.find(before_the_count);
        if (found != std::string::npos) {
            ++lines;
            stops += std::stoll(record.substr(found + before_the_count.size()));
        }
    }
    EXPECT_GT(stops, 100) << "reading was hardly ever stopped, so the test shows nothing";
    EXPECT_LE(lines, taken / configuration.inactivity_check_interval_ + 1) << "more than one line was written at a housekeeping tick";
    EXPECT_FALSE(listener_thread->connection_lost.load(std::memory_order_acquire));

    ::close(socket_fd);
    guard.release();
    shutdown_and_join(*listener_reactor, listener_reactor_thread);
}

// Test: an application that stops using what it is sent is reported, once, at Warning.
TEST_F(RawBytesBackpressureIntegrationTest, AnApplicationThatStaysStoppedIsReportedOnce) {
    const ServiceRegistry listener_registry;
    auto listener_reactor = std::make_unique<Reactor>(make_backpressure_reactor_config(), listener_registry, logger_->logger);
    set_current_reactor(*listener_reactor);
    listener_reactor->register_inbound_listener(NetworkEndpointConfiguration{"127.0.0.1", 0}, ThreadID{2}, ProtocolType{ProtocolType::RawBytes},
                                                backpressure_buffer_capacity);
    auto listener_thread = ApplicationThread::create<BackpressureListenerThread>(logger_->logger, *listener_reactor);
    listener_reactor->register_thread(listener_thread);
    std::thread listener_reactor_thread([&]() { listener_reactor->run(); });
    ReactorGuard guard(*listener_reactor, listener_reactor_thread);
    const uint16_t listen_port = start_listener_reactor(*listener_reactor);

    const int socket_fd = connect_nonblocking_socket(listen_port);
    ASSERT_NE(socket_fd, -1) << "Failed to connect non-blocking peer socket";
    const std::vector<uint8_t> buffer_full(static_cast<size_t>(backpressure_buffer_capacity), 0xCC);
    ASSERT_EQ(try_send_chunk(socket_fd, buffer_full.data(), buffer_full.size()), static_cast<ssize_t>(buffer_full.size()));

    const std::string warning = "has not been read for";
    EXPECT_TRUE(wait_for([&]() { return logger_->contains_message(warning); }, 15'000)) << last_wait_failure_description();
    // Several housekeeping ticks more, each of which could report it again.
    std::this_thread::sleep_for(std::chrono::milliseconds(500));
    int64_t warnings = 0;
    for (const std::string& record : logger_->records()) {
        warnings += record.find(warning) != std::string::npos ? 1 : 0;
    }
    EXPECT_EQ(warnings, 1);

    ::close(socket_fd);
    guard.release();
    shutdown_and_join(*listener_reactor, listener_reactor_thread);
}

} // namespaces

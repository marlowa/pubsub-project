// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

/**
 * @file OutboundConnectionTest.cpp
 * @brief Integration and unit tests for outbound connection error paths.
 *
 * Tests in this file:
 *
 *   ConnectTimeout
 *     The connector is given a service whose primary endpoint is a port that
 *     is not listening (connection attempt will hang until timeout). A very
 *     short connect_timeout is configured. The reactor must detect the timeout
 *     via check_for_timed_out_connections(), tear down the connection, and
 *     deliver ConnectionFailed to the requesting thread. Covers the timeout
 *     branch in OutboundConnectionManager::check_for_timed_out_connections().
 *
 *   SecondaryEndpointRetry
 *     The service is registered with a bad primary endpoint (a port that
 *     immediately refuses the connection) and a good secondary endpoint (a
 *     real listening socket). The reactor must detect the primary failure in
 *     on_connect_ready(), retry the secondary, and ultimately deliver
 *     ConnectionEstablished to the requesting thread. Covers the secondary
 *     retry branch in OutboundConnectionManager::on_connect_ready().
 *
 *   UnknownServiceFails
 *     The connector requests a service name that is not in the ServiceRegistry.
 *     ConnectionFailed must be delivered immediately. Covers the unknown-service
 *     error branch in OutboundConnectionManager::process_connect_command().
 *
 *   ConstructorRejectsNullConnector
 *     Verifies that constructing an OutboundConnection with a null connector
 *     throws PreconditionAssertion.
 *
 *   OnConnectedRejectsNullSocket
 *     Verifies that on_connected() with a null socket throws PreconditionAssertion.
 *
 *   OnConnectedRejectsWhenNotConnecting
 *     Verifies that calling on_connected() a second time (when already in the
 *     established phase) throws PreconditionAssertion.
 *
 *   RetryWithSecondaryRejectsNullConnector
 *     Verifies that retry_with_secondary() with a null connector throws
 *     PreconditionAssertion.
 *
 *   SetAndClearPendingSend
 *     Verifies the set_pending_send() / clear_pending_send() / has_pending_send()
 *     state management and accessor correctness.
 *
 *   SetPendingSendRejectsNullAllocator
 *     Verifies that set_pending_send() with a null allocator throws
 *     PreconditionAssertion.
 *
 *   SetPendingSendRejectsNullChunkPtr
 *     Verifies that set_pending_send() with a null chunk_ptr throws
 *     PreconditionAssertion.
 *
 *   TeardownWithPendingSendFreesChunk
 *     Establishes a real outbound connection via loopback, injects pending-send
 *     state directly via set_pending_send(), then calls teardown_connection()
 *     via the Reactor::outbound_manager() test seam. Verifies the chunk is
 *     freed, covering the connection.has_pending_send() branch in
 *     OutboundConnectionManager::teardown_connection (lines 451-452).
 *
 *   ASendThatWaitsIsStartedWhenTheOneBeforeItIsWritten
 *     Establishes a real outbound connection, sends a large PDU to fill the
 *     kernel send buffer so has_pending_data() is true, then calls
 *     process_send_pdu_command() with a second PDU while the first is still
 *     being written -- the second waits in the connection's queue. Drains the
 *     peer socket and drives on_write_ready(); once the first send is written,
 *     on_write_ready() must start the second, leaving the queue empty.
 *
 *   OnWriteReadySendErrorTeardownsConnection
 *     Establishes a real outbound connection, shrinks both ends' socket buffers
 *     so a 1MB PDU is certain to be left partially sent, then shuts down our own
 *     end of the socket so the next write returns EPIPE. Driving on_write_ready()
 *     then makes framer()->continue_send() fail, which must tear the connection
 *     down and schedule a retry. Covers the !ok branch of on_write_ready()'s PDU
 *     path -- lines that two identical clean runs of the suite previously
 *     disagreed about, because they were only ever reached by accident.
 */

#include <arpa/inet.h>
#include <asm-generic/socket.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <sys/epoll.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <sys/un.h>
#include <unistd.h>

#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <functional>
#include <memory>
#include <optional>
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
#include <pubsub_itc_fw/ExpandableSlabAllocator.hpp>
#include <pubsub_itc_fw/NetworkEndpointConfiguration.hpp>
#include <pubsub_itc_fw/OutboundConnection.hpp>
#include <pubsub_itc_fw/OutboundConnectionManager.hpp>
#include <pubsub_itc_fw/PduHeader.hpp>
#include <pubsub_itc_fw/PreconditionAssertion.hpp>
#include <pubsub_itc_fw/PubSubItcException.hpp>
#include <pubsub_itc_fw/QueueConfiguration.hpp>
#include <pubsub_itc_fw/QuillLogger.hpp>
#include <pubsub_itc_fw/Reactor.hpp>
#include <pubsub_itc_fw/ReactorConfiguration.hpp>
#include <pubsub_itc_fw/ReactorControlCommand.hpp>
#include <pubsub_itc_fw/ServiceEndpoints.hpp>
#include <pubsub_itc_fw/ServiceRegistry.hpp>
#include <pubsub_itc_fw/TcpConnector.hpp>
#include <pubsub_itc_fw/TcpSocket.hpp>
#include <pubsub_itc_fw/ThreadID.hpp>
#include <pubsub_itc_fw/TlsClientConfiguration.hpp>

#include <pubsub_itc_fw/SlabHandle.hpp>
#include <pubsub_itc_fw/WaitingSendQueue.hpp>
#include <pubsub_itc_fw/tests_common/LoggerWithSink.hpp>
#include <pubsub_itc_fw/tests_common/TestConfigurations.hpp>

using pubsub_itc_fw::tests_common::LoggerWithSink;
using pubsub_itc_fw::tests_common::make_allocator_config;
using pubsub_itc_fw::tests_common::make_queue_config;
namespace pubsub_itc_fw::tests {

namespace {

/*
 * Creates a POSIX listening socket on 127.0.0.1:0.
 * Returns {fd, port}. The caller owns the fd and must ::close() it.
 */
std::pair<int, uint16_t> make_listener() {
    const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    if (fd == -1) {
        return {-1, 0};
    }
    const int one = 1;
    ::setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));

    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_port = 0;
    address.sin_addr.s_addr = inet_addr("127.0.0.1");

    if (::bind(fd, reinterpret_cast<sockaddr*>(&address), sizeof(address)) != 0) {
        ::close(fd);
        return {-1, 0};
    }
    if (::listen(fd, 4) != 0) {
        ::close(fd);
        return {-1, 0};
    }

    sockaddr_in bound{};
    socklen_t length = sizeof(bound);
    ::getsockname(fd, reinterpret_cast<sockaddr*>(&bound), &length);
    return {fd, ntohs(bound.sin_port)};
}

} // un-named namespace

// Application thread that tracks connection outcomes
class OutboundTestThread : public ApplicationThread {
  public:
    OutboundTestThread(ConstructorToken token, QuillLogger& logger, Reactor& reactor, const std::string& service_name)
        : ApplicationThread(token, logger, reactor, "OutboundTestThread", ThreadID{1}, make_queue_config(), make_allocator_config("OutboundTestPool"),
                            ApplicationThreadConfiguration{})
        , service_name_(service_name) {}

    std::atomic<bool> connection_established{false};
    std::atomic<bool> connection_failed{false};
    std::atomic<bool> connection_lost{false};
    std::atomic<bool> connect_threw{false}; // set if connect_to_service fail-fasts (unknown service)

    std::string failure_reason;
    ConnectionID connection_id{};

  protected:
    void on_initial_event() override {
        // connect_to_service now fails fast on an unknown service. Catch it so the
        // test can observe the fail-fast rather than tearing the thread down.
        try {
            connect_to_service(service_name_);
        } catch (const PreconditionAssertion&) {
            connect_threw.store(true, std::memory_order_release);
            shutdown("unknown service (fail-fast)");
        }
    }

    void on_connection_established(ConnectionID id) override {
        connection_id = id;
        connection_established.store(true, std::memory_order_release);
    }

    void on_connection_failed(const std::string& reason) override {
        failure_reason = reason;
        connection_failed.store(true, std::memory_order_release);
        shutdown("connection failed");
    }

    void on_connection_lost(const ConnectionID& /*id*/, const std::string& /*reason*/) override {
        connection_lost.store(true, std::memory_order_release);
        shutdown("connection lost");
    }

    void on_itc_message([[maybe_unused]] const EventMessage& message) override {}

  private:
    std::string service_name_;
};

// Integration test fixture
class OutboundConnectionTest : public ::testing::Test {
  protected:
    void SetUp() override {
        logger_ = std::make_unique<LoggerWithSink>();
    }

    void TearDown() override {
        logger_.reset();
    }

    static bool wait_for(const std::function<bool()>& pred, int timeout_ms = 5000) {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
        while (!pred()) {
            if (std::chrono::steady_clock::now() > deadline) {
                return false;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        return true;
    }

    static void shutdown_and_join(Reactor& reactor, std::thread& t, const std::string& reason = "test complete") {
        reactor.shutdown(reason);
        if (t.joinable()) {
            t.join();
        }
    }

    std::unique_ptr<LoggerWithSink> logger_;
};

// Test: connect timeout
TEST_F(OutboundConnectionTest, ConnectTimeout) {
    ReactorConfiguration configuration{};
    configuration.inactivity_check_interval_ = std::chrono::milliseconds(50);
    configuration.init_phase_timeout_ = std::chrono::milliseconds(5000);
    configuration.shutdown_timeout_ = std::chrono::milliseconds(1000);
    configuration.connect_timeout = std::chrono::milliseconds(300);

    ServiceRegistry registry;
    registry.add("slow_service", NetworkEndpointConfiguration{"192.0.2.1", 9999}, // TEST-NET -- non-routable
                 NetworkEndpointConfiguration{});

    auto reactor = std::make_unique<Reactor>(configuration, registry, logger_->logger);
    auto thread = ApplicationThread::create<OutboundTestThread>(logger_->logger, *reactor, "slow_service");
    reactor->register_thread(thread);

    std::thread reactor_thread([&]() { reactor->run(); });

    EXPECT_TRUE(wait_for([&]() { return thread->connection_failed.load(std::memory_order_acquire); }, 3000))
        << "ConnectionFailed not delivered after connect timeout";

    EXPECT_FALSE(thread->connection_established.load(std::memory_order_acquire));
    EXPECT_FALSE(thread->failure_reason.empty());

    shutdown_and_join(*reactor, reactor_thread);
}

// Test: secondary endpoint retry
TEST_F(OutboundConnectionTest, SecondaryEndpointRetry) {
    auto [listen_fd, listen_port] = make_listener();
    ASSERT_NE(listen_fd, -1) << "Failed to create listening socket";

    uint16_t refused_port = 0;
    {
        const int tmp_fd = ::socket(AF_INET, SOCK_STREAM, 0);
        ASSERT_NE(tmp_fd, -1);
        const int one = 1;
        ::setsockopt(tmp_fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
        sockaddr_in temporary_address{};
        temporary_address.sin_family = AF_INET;
        temporary_address.sin_port = 0;
        temporary_address.sin_addr.s_addr = inet_addr("127.0.0.1");
        ASSERT_EQ(::bind(tmp_fd, reinterpret_cast<sockaddr*>(&temporary_address), sizeof(temporary_address)), 0);
        sockaddr_in bound{};
        socklen_t length = sizeof(bound);
        ::getsockname(tmp_fd, reinterpret_cast<sockaddr*>(&bound), &length);
        refused_port = ntohs(bound.sin_port);
        ::close(tmp_fd);
    }
    ASSERT_NE(refused_port, 0U);

    ReactorConfiguration configuration{};
    configuration.inactivity_check_interval_ = std::chrono::milliseconds(100);
    configuration.init_phase_timeout_ = std::chrono::milliseconds(5000);
    configuration.shutdown_timeout_ = std::chrono::milliseconds(1000);
    configuration.connect_timeout = std::chrono::milliseconds(2000);

    ServiceRegistry registry;
    registry.add("my_service", NetworkEndpointConfiguration{"127.0.0.1", refused_port}, NetworkEndpointConfiguration{"127.0.0.1", listen_port});

    auto reactor = std::make_unique<Reactor>(configuration, registry, logger_->logger);
    auto thread = ApplicationThread::create<OutboundTestThread>(logger_->logger, *reactor, "my_service");
    reactor->register_thread(thread);

    std::thread reactor_thread([&]() { reactor->run(); });

    EXPECT_TRUE(wait_for([&]() {
        return thread->connection_established.load(std::memory_order_acquire) || thread->connection_failed.load(std::memory_order_acquire);
    })) << "Neither ConnectionEstablished nor ConnectionFailed received";

    EXPECT_TRUE(thread->connection_established.load(std::memory_order_acquire))
        << "Expected ConnectionEstablished via secondary endpoint, got failure: " << thread->failure_reason;

    ::close(listen_fd);
    shutdown_and_join(*reactor, reactor_thread);
}

// Test: connecting to an unknown service fails fast (connect_to_service throws
// PreconditionAssertion on the calling thread) rather than deferring an
// asynchronous ConnectionFailed.
TEST_F(OutboundConnectionTest, UnknownServiceFailsFast) {
    ReactorConfiguration configuration{};
    configuration.inactivity_check_interval_ = std::chrono::milliseconds(100);
    configuration.init_phase_timeout_ = std::chrono::milliseconds(5000);
    configuration.shutdown_timeout_ = std::chrono::milliseconds(1000);
    configuration.connect_timeout = std::chrono::milliseconds(2000);

    const ServiceRegistry registry; // empty -- "no_such_service" is unregistered

    auto reactor = std::make_unique<Reactor>(configuration, registry, logger_->logger);
    auto thread = ApplicationThread::create<OutboundTestThread>(logger_->logger, *reactor, "no_such_service");
    reactor->register_thread(thread);

    std::thread reactor_thread([&]() { reactor->run(); });

    EXPECT_TRUE(wait_for([&]() { return thread->connect_threw.load(std::memory_order_acquire); }))
        << "connect_to_service did not fail fast for an unknown service";
    EXPECT_FALSE(thread->connection_established.load(std::memory_order_acquire));

    shutdown_and_join(*reactor, reactor_thread);
}

// Unit test fixture: OutboundConnection preconditions and state.
class OutboundConnectionPreconditionTest : public ::testing::Test {
  protected:
    void SetUp() override {
        logger_ = std::make_unique<LoggerWithSink>();

        ReactorConfiguration configuration{};
        configuration.inactivity_check_interval_ = std::chrono::milliseconds(100);
        configuration.shutdown_timeout_ = std::chrono::milliseconds(1000);

        reactor_ = std::make_unique<Reactor>(configuration, registry_, logger_->logger);
        thread_ = ApplicationThread::create<OutboundTestThread>(logger_->logger, *reactor_, "dummy_service");
        allocator_ = std::make_unique<ExpandableSlabAllocator>(65'536);
    }

    void TearDown() override {
        allocator_.reset();
        thread_.reset();
        reactor_.reset();
        logger_.reset();
    }

    std::unique_ptr<OutboundConnection> make_connection() {
        auto connector = std::make_unique<TcpConnector>();
        const ServiceEndpoints endpoints{NetworkEndpointConfiguration{"127.0.0.1", 9999}, NetworkEndpointConfiguration{}, std::nullopt};
        return std::make_unique<OutboundConnection>(ConnectionID{1}, ThreadID{1}, "dummy_service", endpoints, std::move(connector), *allocator_, *thread_,
                                                    logger_->logger);
    }

    std::unique_ptr<LoggerWithSink> logger_;
    ServiceRegistry registry_;
    std::unique_ptr<Reactor> reactor_;
    std::shared_ptr<OutboundTestThread> thread_;
    std::unique_ptr<ExpandableSlabAllocator> allocator_;
};

TEST_F(OutboundConnectionPreconditionTest, ConstructorRejectsNullConnector) {
    const ServiceEndpoints endpoints{NetworkEndpointConfiguration{"127.0.0.1", 9999}, NetworkEndpointConfiguration{}, std::nullopt};
    EXPECT_THROW(OutboundConnection(ConnectionID{1}, ThreadID{1}, "dummy_service", endpoints, nullptr, *allocator_, *thread_, logger_->logger),
                 PreconditionAssertion);
}

TEST_F(OutboundConnectionPreconditionTest, OnConnectedRejectsNullSocket) {
    auto connection = make_connection();
    EXPECT_THROW(connection->on_connected(nullptr), PreconditionAssertion);
}

TEST_F(OutboundConnectionPreconditionTest, OnConnectedRejectsWhenNotConnecting) {
    int fds[2];
    ASSERT_EQ(::socketpair(AF_UNIX, SOCK_STREAM, 0, fds), 0);

    auto connection = make_connection();

    auto [socket, error1] = TcpSocket::adopt(fds[0]);
    ASSERT_NE(socket, nullptr) << "Failed to adopt socket: " << error1;
    EXPECT_NO_THROW(connection->on_connected(std::move(socket)));
    EXPECT_TRUE(connection->is_established());
    EXPECT_FALSE(connection->is_connecting());

    auto [socket2, error2] = TcpSocket::adopt(fds[1]);
    ASSERT_NE(socket2, nullptr) << "Failed to adopt socket2: " << error2;
    EXPECT_THROW(connection->on_connected(std::move(socket2)), PreconditionAssertion);
}

TEST_F(OutboundConnectionPreconditionTest, RetryWithSecondaryRejectsNullConnector) {
    auto connection = make_connection();
    EXPECT_THROW(connection->retry_with_secondary(nullptr), PreconditionAssertion);
}

TEST_F(OutboundConnectionPreconditionTest, ConstructorThrowsPubSubItcExceptionOnTlsSetupFailure) {
    // A TLS config whose CA path does not exist makes TlsContext::create_client fail.
    // The constructor surfaces that as a PubSubItcException (an unexpected library
    // failure the caller did not cause), not a PreconditionAssertion.
    TlsClientConfiguration tls_config;
    tls_config.ca_path = "/nonexistent_directory_zzz/bad_ca.pem";
    const ServiceEndpoints endpoints{NetworkEndpointConfiguration{"127.0.0.1", 9999}, NetworkEndpointConfiguration{}, tls_config};
    auto connector = std::make_unique<TcpConnector>();

    EXPECT_THROW(OutboundConnection(ConnectionID{1}, ThreadID{1}, "dummy_service", endpoints, std::move(connector), *allocator_, *thread_, logger_->logger),
                 PubSubItcException);
}

TEST_F(OutboundConnectionPreconditionTest, SetAndClearPendingSend) {
    auto connection = make_connection();

    EXPECT_FALSE(connection->has_pending_send());

    char dummy_chunk[64]{};
    connection->set_pending_send(allocator_.get(), make_slab_handle(0, 0), dummy_chunk, sizeof(dummy_chunk));

    EXPECT_TRUE(connection->has_pending_send());
    EXPECT_EQ(connection->current_allocator(), allocator_.get());
    EXPECT_EQ(connection->current_slab_id(), make_slab_handle(0, 0));
    EXPECT_EQ(connection->current_chunk_ptr(), static_cast<void*>(dummy_chunk));
    EXPECT_EQ(connection->current_total_bytes(), static_cast<uint32_t>(sizeof(dummy_chunk)));

    connection->clear_pending_send();

    EXPECT_FALSE(connection->has_pending_send());
    EXPECT_EQ(connection->current_allocator(), nullptr);
    EXPECT_EQ(connection->current_slab_id(), invalid_slab_handle);
    EXPECT_EQ(connection->current_chunk_ptr(), nullptr);
    EXPECT_EQ(connection->current_total_bytes(), 0U);
}

TEST_F(OutboundConnectionPreconditionTest, SetPendingSendRejectsNullAllocator) {
    auto connection = make_connection();
    char dummy_chunk[64]{};
    EXPECT_THROW(connection->set_pending_send(nullptr, make_slab_handle(0, 0), dummy_chunk, sizeof(dummy_chunk)), PreconditionAssertion);
}

TEST_F(OutboundConnectionPreconditionTest, SetPendingSendRejectsNullChunkPtr) {
    auto connection = make_connection();
    EXPECT_THROW(connection->set_pending_send(allocator_.get(), make_slab_handle(0, 0), nullptr, 64), PreconditionAssertion);
}

// Fixture for OutboundConnectionManager pending-send path tests.
//
// Uses the Reactor::outbound_manager() test seam to drive the manager
// directly without a running event loop. A real loopback listener is
// used to establish the connection deterministically. The reactor is
// constructed but never run -- we call process_connect_command and
// on_connect_ready directly on the manager to transition the connection
// to established phase under full test control.
class OutboundConnectionManagerTest : public ::testing::Test {
  protected:
    void SetUp() override {
        logger_ = std::make_unique<LoggerWithSink>();

        ReactorConfiguration configuration{};
        configuration.inactivity_check_interval_ = std::chrono::milliseconds(100);
        configuration.shutdown_timeout_ = std::chrono::milliseconds(1000);
        configuration.connect_timeout = std::chrono::milliseconds(2000);

        reactor_ = std::make_unique<Reactor>(configuration, registry_, logger_->logger);

        // Register stub thread. fast_path_threads_ is not populated since we
        // never call run() -- but deliver_lost_event=false means teardown_connection
        // never calls get_fast_path_thread, so this is safe.
        stub_thread_ = ApplicationThread::create<OutboundTestThread>(logger_->logger, *reactor_, "test_service");
        reactor_->register_thread(stub_thread_);

        outbound_allocator_ = std::make_unique<ExpandableSlabAllocator>(4 * 1024 * 1024);
    }

    void TearDown() override {
        if (accept_thread_.joinable()) {
            accept_thread_.join();
        }
        outbound_allocator_.reset();
        stub_thread_.reset();
        reactor_.reset();
        logger_.reset();
    }

    // Start a loopback listener and accept one connection in the background.
    // Returns the listen port. The accepted peer fd is stored in peer_fd_.
    uint16_t start_listener_and_accept() {
        auto [listen_fd, port] = make_listener();
        if (listen_fd == -1) {
            return 0;
        }

        accept_thread_ = std::thread([this, listener_file_descriptor = listen_fd]() {
            sockaddr_in peer{};
            socklen_t length = sizeof(peer);
            peer_fd_ = ::accept(listener_file_descriptor, reinterpret_cast<sockaddr*>(&peer), &length);
            ::close(listener_file_descriptor);
            accepted_.store(true, std::memory_order_release);
        });

        return port;
    }

    // Drive process_connect_command then on_connect_ready to get a fully
    // established OutboundConnection in the manager. Returns a pointer to
    // the connection (owned by the manager), or nullptr on failure.
    OutboundConnection* establish(uint16_t port, ConnectionID id) {
        registry_.add("test_service", NetworkEndpointConfiguration{"127.0.0.1", port}, NetworkEndpointConfiguration{});

        ReactorControlCommand command(ReactorControlCommand::CommandTag::Connect);
        command.requesting_thread_id_ = ThreadID{1};
        command.service_id_ = registry_.resolve("test_service");

        OutboundConnectionManager& manager = reactor_->outbound_manager();
        manager.process_connect_command(command, id);

        // Loopback connects complete within microseconds.
        std::this_thread::sleep_for(std::chrono::milliseconds(50));

        OutboundConnection* connection = manager.find_by_id(id);
        if (connection == nullptr || !connection->is_connecting()) {
            return nullptr;
        }

        manager.on_connect_ready(*connection);

        // After on_connect_ready the connection transitions to established.
        // find_by_id still works since the ConnectionID is unchanged.
        connection = manager.find_by_id(id);
        return (connection != nullptr && connection->is_established()) ? connection : nullptr;
    }

    // Build a pre-assembled PDU frame in the outbound allocator.
    struct Frame {
        SlabHandle slab_id;
        void* chunk;
        uint32_t total_bytes;
    };

    Frame make_frame(size_t payload_size) {
        const auto total = static_cast<uint32_t>(sizeof(PduHeader) + payload_size);
        auto [slab_id, chunk] = outbound_allocator_->allocate(total);
        auto* header = static_cast<PduHeader*>(chunk);
        header->byte_count = htonl(static_cast<uint32_t>(payload_size));
        header->pdu_id = htons(static_cast<uint16_t>(42));
        header->version = 1;
        header->filler_a = 0;
        header->canary = htonl(pdu_canary_value);
        header->filler_b = 0;
        std::memset(static_cast<uint8_t*>(chunk) + sizeof(PduHeader), 0xAB, payload_size);
        return {slab_id, chunk, total};
    }

    std::unique_ptr<LoggerWithSink> logger_;
    ServiceRegistry registry_;
    std::unique_ptr<Reactor> reactor_;
    std::shared_ptr<OutboundTestThread> stub_thread_;
    std::unique_ptr<ExpandableSlabAllocator> outbound_allocator_;
    std::thread accept_thread_;
    std::atomic<bool> accepted_{false};
    int peer_fd_{-1};
};

// Test: teardown_connection frees the in-flight slab chunk when
// connection.has_pending_send() is true (covers lines 451-452 in
// OutboundConnectionManager::teardown_connection).
TEST_F(OutboundConnectionManagerTest, TeardownWithPendingSendFreesChunk) {
    const uint16_t port = start_listener_and_accept();
    ASSERT_NE(port, 0U) << "Failed to start listener";

    const ConnectionID connection_id{42};
    OutboundConnection* connection = establish(port, connection_id);

    if (accept_thread_.joinable()) {
        accept_thread_.join();
    }
    if (peer_fd_ != -1) {
        ::close(peer_fd_);
        peer_fd_ = -1;
    }

    ASSERT_NE(connection, nullptr) << "Failed to establish outbound connection";
    ASSERT_TRUE(connection->is_established());

    // Allocate a real slab chunk to act as the in-flight frame.
    auto [slab_id, chunk, total_bytes] = make_frame(128);
    ASSERT_NE(chunk, nullptr);

    // Inject pending-send state directly -- no real partial write needed.
    connection->set_pending_send(outbound_allocator_.get(), slab_id, chunk, total_bytes);
    ASSERT_TRUE(connection->has_pending_send());

    const size_t slabs_before = outbound_allocator_->slab_count();

    // Call teardown_connection. It must free the chunk via
    // connection.current_allocator()->deallocate() (the uncovered lines 451-452).
    // deliver_lost_event=false so fast_path_threads_ is not accessed.
    reactor_->outbound_manager().teardown_connection(connection_id, "test teardown", DeliverLostEventFlag{DeliverLostEventFlag::SuppressLostEvent});

    // Verify the chunk was freed: allocate the same size again -- the slab
    // count must not have grown beyond what it was before teardown.
    auto [slab_id2, chunk2] = outbound_allocator_->allocate(128);
    EXPECT_NE(chunk2, nullptr);
    EXPECT_LE(outbound_allocator_->slab_count(), slabs_before) << "Slab count grew after teardown -- chunk was not freed by teardown_connection";
    outbound_allocator_->deallocate(slab_id2, chunk2);
}

// Test: a send that waits behind one still being written is started as soon as that one is written.
//
// Strategy:
//   1. Establish connection. Set a tiny SO_SNDBUF to guarantee blocking.
//   2. Send a large PDU -- has_pending_data() stays true, set_pending_send
//      is called by process_send_pdu_command.
//   3. Send a second PDU while the first is still being written -- it waits
//      in the connection's queue.
//   4. Drain the peer socket and call on_write_ready() until nothing is left
//      to write. on_write_ready() must have started the second send itself.
TEST_F(OutboundConnectionManagerTest, ASendThatWaitsIsStartedWhenTheOneBeforeItIsWritten) {
    const uint16_t port = start_listener_and_accept();
    ASSERT_NE(port, 0U) << "Failed to start listener";

    const ConnectionID connection_id{43};
    OutboundConnection* connection = establish(port, connection_id);

    if (accept_thread_.joinable()) {
        accept_thread_.join();
    }

    ASSERT_NE(connection, nullptr) << "Failed to establish outbound connection";
    ASSERT_TRUE(connection->is_established());

    // Set a tiny send buffer to force the large send to block.
    const int tiny_sndbuf = 4096;
    ::setsockopt(connection->get_fd(), SOL_SOCKET, SO_SNDBUF, &tiny_sndbuf, sizeof(tiny_sndbuf));

    // Send a large PDU. With a tiny buffer it should block immediately.
    constexpr size_t large_payload = 256 * 1024;
    auto [slab_id1, chunk1, total1] = make_frame(large_payload);

    OutboundConnectionManager& manager = reactor_->outbound_manager();

    ReactorControlCommand command1(ReactorControlCommand::CommandTag::SendPdu);
    command1.connection_id_ = connection_id;
    command1.allocator_ = outbound_allocator_.get();
    command1.slab_id_ = slab_id1;
    command1.pdu_chunk_ptr_ = chunk1;
    command1.pdu_byte_count_ = static_cast<uint32_t>(large_payload);
    ASSERT_EQ(manager.process_send_pdu_command(command1), SendDisposition::Started) << "process_send_pdu_command did not start command1";
    // Gathered, and written at the end of the reactor's pass of control commands, which a test driving the manager directly
    // does itself (docs/framework/gathering_sends.md).
    manager.write_gathered_sends();

    if (!connection->has_pending_send()) {
        // Kernel absorbed the full frame -- nothing has to wait, so nothing here can be tested.
        if (peer_fd_ != -1) {
            ::close(peer_fd_);
            peer_fd_ = -1;
        }
        manager.teardown_connection(connection_id, "cleanup", DeliverLostEventFlag{DeliverLostEventFlag::SuppressLostEvent});
        GTEST_SKIP() << "Kernel send buffer absorbed the full frame -- skipping";
    }

    // Send a second PDU while the first is still being written. It waits in the connection's queue.
    auto [slab_id2, chunk2, total2] = make_frame(128);

    ReactorControlCommand command2(ReactorControlCommand::CommandTag::SendPdu);
    command2.connection_id_ = connection_id;
    command2.allocator_ = outbound_allocator_.get();
    command2.slab_id_ = slab_id2;
    command2.pdu_chunk_ptr_ = chunk2;
    command2.pdu_byte_count_ = 128;
    ASSERT_EQ(manager.process_send_pdu_command(command2), SendDisposition::Waiting) << "command2 did not wait behind command1";
    ASSERT_EQ(connection->waiting_sends().size(), 1U);

    // Drain the peer socket and drive on_write_ready until the first send
    // completes.
    if (peer_fd_ != -1) {
        const int flags = ::fcntl(peer_fd_, F_GETFL, 0);
        ::fcntl(peer_fd_, F_SETFL, flags | O_NONBLOCK);

        std::vector<uint8_t> read_buffer(65'536);
        for (int i = 0; i < 100'000 && (connection->has_pending_send() || !connection->waiting_sends().empty()); ++i) {
            const ssize_t n = ::read(peer_fd_, read_buffer.data(), read_buffer.size());
            if (n == -1) {
                // EAGAIN/EWOULDBLOCK is normal in non-blocking mode: the kernel
                // has not yet forwarded data to the receive buffer (observable on
                // RHEL8 and other systems with smaller loopback socket buffers).
                // Any other errno is a genuine failure.
                ASSERT_TRUE(errno == EAGAIN || errno == EWOULDBLOCK) << "read on peer_fd_ failed unexpectedly: " << strerror(errno);
            }
            manager.on_write_ready(*connection);
        }
    }

    EXPECT_FALSE(connection->has_pending_send()) << "the sends were not written after draining the peer";
    EXPECT_TRUE(connection->waiting_sends().empty()) << "the waiting send was not started when the one before it was written";

    // Clean up.
    if (peer_fd_ != -1) {
        ::close(peer_fd_);
        peer_fd_ = -1;
    }
    manager.teardown_connection(connection_id, "test complete", DeliverLostEventFlag{DeliverLostEventFlag::SuppressLostEvent});
}

// OutboundConnectionManager: additional coverage tests
//
// RetryFailedConnectionsNoOpWhenEmpty
//   retry_failed_connections() with no pending retries is a no-op.
//
// ProcessSendRawCommandReturnsFalse
//   A SendRaw command for a connection the outbound manager does not hold is reported as no such
//   connection, so the reactor tries the inbound manager.
//
// ProcessCommitRawBytesReturnsTrueForKnownId
//   process_commit_raw_bytes returns true when the ConnectionID belongs to a
//   known outbound connection (outbound connections are always PDU-based, so
//   commit is a no-op, but the return value lets the Reactor skip its warning).
//
// ProcessCommitRawBytesReturnsFalseForUnknownId
//   Returns false when the ConnectionID is not found.
//
// ProcessDisconnectCommandTeardownsConnection
//   process_disconnect_command tears down an established connection and
//   returns true. The connection is absent from find_by_id afterwards.
//
// FindByIdReturnsNullForUnknownId
//   find_by_id with a ConnectionID not in the manager returns nullptr.
//
// OnDataReadyParseErrorTeardownsConnection
//   When the peer sends a frame with a bad canary, on_data_ready detects
//   the parse error and tears down the connection. find_by_id returns nullptr
//   after the call.

TEST_F(OutboundConnectionManagerTest, RetryFailedConnectionsNoOpWhenEmpty) {
    int calls = 0;
    reactor_->outbound_manager().retry_failed_connections([&calls]() -> ConnectionID {
        ++calls;
        return ConnectionID{100};
    });
    EXPECT_EQ(calls, 0);
}

TEST_F(OutboundConnectionManagerTest, ProcessSendRawCommandReturnsFalse) {
    ReactorControlCommand command(ReactorControlCommand::CommandTag::SendRaw);
    command.connection_id_ = ConnectionID{99};
    EXPECT_EQ(reactor_->outbound_manager().process_send_raw_command(command), SendDisposition::NoSuchConnection);
}

TEST_F(OutboundConnectionManagerTest, ProcessCommitRawBytesReturnsFalseForUnknownId) {
    EXPECT_FALSE(reactor_->outbound_manager().process_commit_raw_bytes(ConnectionID{9999}, 0));
}

TEST_F(OutboundConnectionManagerTest, ProcessCommitRawBytesReturnsTrueForKnownId) {
    const uint16_t port = start_listener_and_accept();
    ASSERT_NE(port, 0U);

    const ConnectionID connection_id{55};
    OutboundConnection* connection = establish(port, connection_id);

    if (accept_thread_.joinable()) {
        accept_thread_.join();
    }
    if (peer_fd_ != -1) {
        ::close(peer_fd_);
        peer_fd_ = -1;
    }

    ASSERT_NE(connection, nullptr);
    EXPECT_TRUE(reactor_->outbound_manager().process_commit_raw_bytes(connection_id, 0));

    reactor_->outbound_manager().teardown_connection(connection_id, "cleanup", DeliverLostEventFlag{DeliverLostEventFlag::SuppressLostEvent});
}

TEST_F(OutboundConnectionManagerTest, FindByIdReturnsNullForUnknownId) {
    EXPECT_EQ(reactor_->outbound_manager().find_by_id(ConnectionID{8888}), nullptr);
}

TEST_F(OutboundConnectionManagerTest, ProcessDisconnectCommandTeardownsConnection) {
    const uint16_t port = start_listener_and_accept();
    ASSERT_NE(port, 0U);

    const ConnectionID connection_id{60};
    OutboundConnection* connection = establish(port, connection_id);

    if (accept_thread_.joinable()) {
        accept_thread_.join();
    }
    if (peer_fd_ != -1) {
        ::close(peer_fd_);
        peer_fd_ = -1;
    }

    ASSERT_NE(connection, nullptr);

    OutboundConnectionManager& manager = reactor_->outbound_manager();
    EXPECT_TRUE(manager.process_disconnect_command(connection_id));
    EXPECT_EQ(manager.find_by_id(connection_id), nullptr);
    EXPECT_FALSE(manager.process_disconnect_command(connection_id)); // already gone
}

TEST_F(OutboundConnectionManagerTest, OnDataReadyParseErrorTeardownsConnection) {
    const uint16_t port = start_listener_and_accept();
    ASSERT_NE(port, 0U);

    const ConnectionID connection_id{65};
    OutboundConnection* connection = establish(port, connection_id);

    if (accept_thread_.joinable()) {
        accept_thread_.join();
    }
    ASSERT_NE(connection, nullptr);
    ASSERT_NE(peer_fd_, -1);

    // Write a frame header with a bad canary from the server side.
    // PduParser detects the mismatch after reading the complete 24-byte header.
    PduHeader bad_header{};
    bad_header.byte_count = htonl(4);
    bad_header.pdu_id = htons(static_cast<uint16_t>(99));
    bad_header.canary = htonl(0xDEADBEEFU); // wrong canary
    bad_header.filler_b = 0;
    const ssize_t written = ::write(peer_fd_, reinterpret_cast<const char*>(&bad_header), sizeof(bad_header));
    ASSERT_EQ(written, static_cast<ssize_t>(sizeof(bad_header)));
    ::close(peer_fd_);
    peer_fd_ = -1;

    // Give the kernel time to deliver the bytes on the loopback interface.
    std::this_thread::sleep_for(std::chrono::milliseconds{1});

    OutboundConnectionManager& manager = reactor_->outbound_manager();
    manager.on_data_ready(*connection);

    // Canary mismatch -> parser returns {false, error} -> teardown_connection called.
    EXPECT_EQ(manager.find_by_id(connection_id), nullptr);
}

// Test: on_write_ready tears the connection down and schedules a retry when the framer
// reports a send failure, covering the !ok branch of its PDU path.
//
// This test exists because those lines were previously covered BY ACCIDENT. Two identical
// clean runs of the whole suite disagreed about them: some run of some other test happened
// to provoke a send failure, and whether it did was a matter of timing. That made every
// coverage comparison report a change that was not one. The path is not hard to reach
// deliberately -- it just had never been asked for -- and reaching it deliberately is worth
// more than the coverage, because tearing a connection down and scheduling a reconnect is
// real behaviour that nothing was checking.
//
// Determinism comes from shutting down our OWN end of the socket. Closing the peer would
// reproduce the same race the accidental coverage depended on; shutdown() makes the next
// send() return EPIPE with no dependence on anyone else's timing.
TEST_F(OutboundConnectionManagerTest, OnWriteReadySendErrorTeardownsConnection) {
    const uint16_t port = start_listener_and_accept();
    ASSERT_NE(port, 0U);

    const ConnectionID connection_id{66};
    OutboundConnection* connection = establish(port, connection_id);

    if (accept_thread_.joinable()) {
        accept_thread_.join();
    }
    ASSERT_NE(connection, nullptr);
    ASSERT_NE(peer_fd_, -1);

    // Squeeze BOTH ends so the frame cannot possibly go out in one write: our send buffer
    // and the peer's receive buffer. ASendThatWaitsIsStartedWhenTheOneBeforeItIsWritten shrinks only
    // the sender's and then has to GTEST_SKIP() when the kernel absorbs the lot -- a skip
    // would put this test's coverage back at the mercy of the machine, which is the exact
    // problem it was written to remove.
    const int small_buffer = 4096;
    ASSERT_EQ(::setsockopt(connection->get_fd(), SOL_SOCKET, SO_SNDBUF, &small_buffer, sizeof(small_buffer)), 0);
    ASSERT_EQ(::setsockopt(peer_fd_, SOL_SOCKET, SO_RCVBUF, &small_buffer, sizeof(small_buffer)), 0);

    // Sent through the real command path rather than by poking the framer, so the
    // connection also records the pending chunk and teardown frees it the way production
    // does.
    constexpr size_t large_payload = 1024 * 1024;
    auto [slab_id, chunk, total_bytes] = make_frame(large_payload);
    OutboundConnectionManager& manager = reactor_->outbound_manager();

    ReactorControlCommand send_command(ReactorControlCommand::CommandTag::SendPdu);
    send_command.connection_id_ = connection_id;
    send_command.allocator_ = outbound_allocator_.get();
    send_command.slab_id_ = slab_id;
    send_command.pdu_chunk_ptr_ = chunk;
    send_command.pdu_byte_count_ = static_cast<uint32_t>(large_payload);
    ASSERT_EQ(manager.process_send_pdu_command(send_command), SendDisposition::Started) << "the send was not started";
    // Gathered, and written at the end of the reactor's pass of control commands, which a test driving the manager directly
    // does itself (docs/framework/gathering_sends.md).
    manager.write_gathered_sends();

    // Asserted, not skipped: if the frame went out whole there is nothing left for
    // continue_send() to fail at, and the rest of this test would pass while exercising
    // none of the code it names.
    ASSERT_TRUE(connection->framer()->has_pending_data()) << "frame was sent whole despite both buffers being shrunk";

    ASSERT_EQ(::shutdown(connection->get_fd(), SHUT_RDWR), 0);

    manager.on_write_ready(*connection);

    EXPECT_EQ(manager.find_by_id(connection_id), nullptr) << "a send failure must tear the connection down";

    if (peer_fd_ != -1) {
        ::close(peer_fd_);
        peer_fd_ = -1;
    }
}

} // namespaces

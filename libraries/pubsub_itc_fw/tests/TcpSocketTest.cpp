// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

/**
 * @file TcpSocketTest.cpp
 * @brief Unit tests for TcpSocket.
 *
 * These tests exercise the uncovered functions and paths in TcpSocket.cpp:
 *
 *   GetPeerAddressIPv4
 *     Creates a connected socketpair, calls get_peer_address() and verifies
 *     a valid address is returned.
 *
 *   GetLocalAddressIPv4
 *     Creates a bound listening socket, calls get_local_address() and
 *     verifies the returned address matches the bound port.
 *
 *   GetPeerAddressIPv6
 *     Connects to a loopback IPv6 listener, calls get_peer_address() and
 *     verifies a valid IPv6 address is returned.
 *
 *   GetLocalAddressIPv6
 *     Creates a bound IPv6 listening socket, calls get_local_address() and
 *     verifies the returned address is IPv6.
 *
 *   ShutdownHalfClose
 *     Calls shutdown(SHUT_WR) on a connected socket and verifies success.
 *
 *   ShutdownBothDirections
 *     Calls shutdown(SHUT_RDWR) on a connected socket and verifies success.
 *
 *   SendOnClosedSocket
 *     Closes a socket then calls send() on it, verifying the error path.
 *
 *   SendEmptyData
 *     Calls send() with an empty span, verifying the fast-return path.
 *
 *   ReceiveOnClosedSocket
 *     Closes a socket then calls receive() on it, verifying the error path.
 *
 *   ReceiveEmptyBuffer
 *     Calls receive() with an empty span, verifying the fast-return path.
 *
 *   AdoptInvalidFd
 *     Calls TcpSocket::adopt(-1) and verifies it returns nullptr with an error.
 *
 *   GetPeerAddressOnClosedSocket
 *     Closes a socket and verifies get_peer_address() returns nullptr with error.
 *
 *   GetLocalAddressOnClosedSocket
 *     Closes a socket and verifies get_local_address() returns nullptr with error.
 *
 *   ShutdownOnClosedSocket
 *     Closes a socket and verifies shutdown() returns false with an error message.
 *
 *   ConnectImmediateLoopback
 *     Connects to a listening loopback socket -- on Linux this often completes
 *     immediately (EISCONN or immediate success), exercising the non-EINPROGRESS
 *     connect path.
 */

#include <arpa/inet.h> // IWYU pragma: keep
#include <asm-generic/socket.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <cstdint>
#include <cstring>
#include <memory>
#include <string>
#include <tuple>
#include <utility>

#include <gtest/gtest.h>

#include <pubsub_itc_fw/InetAddress.hpp>
#include <pubsub_itc_fw/SimpleSpan.hpp>
#include <pubsub_itc_fw/TcpSocket.hpp>

namespace pubsub_itc_fw::tests {

namespace {

/*
 * Creates a listening TCP socket on 127.0.0.1:0.
 * Returns {fd, port}. Caller owns fd and must ::close() it.
 */
std::pair<int, uint16_t> make_ipv4_listener() {
    const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    if (fd == -1) {
        return {-1, 0};
    }
    const int one = 1;
    ::setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_port = 0;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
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

/*
 * Creates a listening TCP socket on [::1]:0 (IPv6 loopback).
 * Returns {fd, port}. Caller owns fd and must ::close() it.
 * Returns {-1, 0} if IPv6 is not available.
 */
std::pair<int, uint16_t> make_ipv6_listener() {
    const int fd = ::socket(AF_INET6, SOCK_STREAM, 0);
    if (fd == -1) {
        return {-1, 0};
    }
    const int one = 1;
    ::setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    // Restrict to IPv6 only so we get a pure IPv6 address back.
    ::setsockopt(fd, IPPROTO_IPV6, IPV6_V6ONLY, &one, sizeof(one));
    sockaddr_in6 address{};
    address.sin6_family = AF_INET6;
    address.sin6_port = 0;
    address.sin6_addr = in6addr_loopback;
    if (::bind(fd, reinterpret_cast<sockaddr*>(&address), sizeof(address)) != 0) {
        ::close(fd);
        return {-1, 0};
    }
    if (::listen(fd, 4) != 0) {
        ::close(fd);
        return {-1, 0};
    }
    sockaddr_in6 bound{};
    socklen_t length = sizeof(bound);
    ::getsockname(fd, reinterpret_cast<sockaddr*>(&bound), &length);
    return {fd, ntohs(bound.sin6_port)};
}

} // un-named namespace

// Test fixture
class TcpSocketTest : public ::testing::Test {
  protected:
    void SetUp() override {}
    void TearDown() override {}
};

// Test: get_peer_address() on a connected IPv4 socket
TEST_F(TcpSocketTest, GetPeerAddressIPv4) {
    auto [listen_fd, listen_port] = make_ipv4_listener();
    ASSERT_NE(listen_fd, -1);

    auto [client_socket, create_error] = TcpSocket::create(AF_INET);
    ASSERT_NE(client_socket, nullptr) << create_error;

    auto [address, address_error] = InetAddress::create("127.0.0.1", listen_port);
    ASSERT_NE(address, nullptr) << address_error;

    auto [connected, connect_error] = client_socket->connect(*address);
    // EINPROGRESS is normal for non-blocking connect -- not an error.
    EXPECT_TRUE(connect_error.empty()) << "connect() error: " << connect_error;

    // Accept the connection on the server side.
    sockaddr_in peer{};
    socklen_t length = sizeof(peer);
    const int accepted_fd = ::accept(listen_fd, reinterpret_cast<sockaddr*>(&peer), &length);
    ASSERT_NE(accepted_fd, -1);

    auto [peer_address, peer_error] = client_socket->get_peer_address();
    EXPECT_NE(peer_address, nullptr) << "get_peer_address() returned nullptr: " << peer_error;
    if (peer_address) {
        EXPECT_TRUE(peer_address->is_ipv4());
        EXPECT_EQ(peer_address->get_port(), listen_port);
    }

    ::close(accepted_fd);
    ::close(listen_fd);
}

// Test: get_local_address() on a bound socket
TEST_F(TcpSocketTest, GetLocalAddressIPv4) {
    auto [listen_fd, listen_port] = make_ipv4_listener();
    ASSERT_NE(listen_fd, -1);

    auto [socket, error] = TcpSocket::adopt(listen_fd);
    ASSERT_NE(socket, nullptr) << error;

    auto [local_address, local_error] = socket->get_local_address();
    EXPECT_NE(local_address, nullptr) << "get_local_address() returned nullptr: " << local_error;
    if (local_address) {
        EXPECT_TRUE(local_address->is_ipv4());
        EXPECT_EQ(local_address->get_port(), listen_port);
    }
    // socket owns listen_fd now, no need to close separately
}

// Test: get_peer_address() on a connected IPv6 socket
TEST_F(TcpSocketTest, GetPeerAddressIPv6) {
    auto [listen_fd, listen_port] = make_ipv6_listener();
    if (listen_fd == -1) {
        GTEST_SKIP() << "IPv6 not available on this host";
    }

    auto [client_socket, create_error] = TcpSocket::create(AF_INET6);
    ASSERT_NE(client_socket, nullptr) << create_error;

    auto [address, address_error] = InetAddress::create("::1", listen_port);
    ASSERT_NE(address, nullptr) << address_error;

    auto [connected, connect_error] = client_socket->connect(*address);
    EXPECT_TRUE(connect_error.empty()) << "connect() error: " << connect_error;

    sockaddr_in6 peer{};
    socklen_t length = sizeof(peer);
    const int accepted_fd = ::accept(listen_fd, reinterpret_cast<sockaddr*>(&peer), &length);
    ASSERT_NE(accepted_fd, -1);

    auto [peer_address, peer_error] = client_socket->get_peer_address();
    EXPECT_NE(peer_address, nullptr) << "get_peer_address() returned nullptr: " << peer_error;
    if (peer_address) {
        EXPECT_TRUE(peer_address->is_ipv6());
        EXPECT_EQ(peer_address->get_port(), listen_port);
    }

    ::close(accepted_fd);
    ::close(listen_fd);
}

// Test: get_local_address() on a bound IPv6 socket
TEST_F(TcpSocketTest, GetLocalAddressIPv6) {
    auto [listen_fd, listen_port] = make_ipv6_listener();
    if (listen_fd == -1) {
        GTEST_SKIP() << "IPv6 not available on this host";
    }

    auto [socket, error] = TcpSocket::adopt(listen_fd);
    ASSERT_NE(socket, nullptr) << error;

    auto [local_address, local_error] = socket->get_local_address();
    EXPECT_NE(local_address, nullptr) << "get_local_address() returned nullptr: " << local_error;
    if (local_address) {
        EXPECT_TRUE(local_address->is_ipv6());
        EXPECT_EQ(local_address->get_port(), listen_port);
    }
}

// Test: shutdown(SHUT_WR) on a connected socket
TEST_F(TcpSocketTest, ShutdownHalfClose) {
    auto [listen_fd, listen_port] = make_ipv4_listener();
    ASSERT_NE(listen_fd, -1);

    auto [client_socket, create_error] = TcpSocket::create(AF_INET);
    ASSERT_NE(client_socket, nullptr) << create_error;

    auto [address, address_error] = InetAddress::create("127.0.0.1", listen_port);
    ASSERT_NE(address, nullptr) << address_error;
    auto [connected, connect_error] = client_socket->connect(*address);
    EXPECT_TRUE(connect_error.empty()) << "connect() error: " << connect_error;

    sockaddr_in peer{};
    socklen_t length = sizeof(peer);
    const int accepted_fd = ::accept(listen_fd, reinterpret_cast<sockaddr*>(&peer), &length);
    ASSERT_NE(accepted_fd, -1);

    auto [ok, error] = client_socket->shutdown(SHUT_WR);
    EXPECT_TRUE(ok) << "shutdown(SHUT_WR) failed: " << error;

    ::close(accepted_fd);
    ::close(listen_fd);
}

// Test: shutdown(SHUT_RDWR) on a connected socket
TEST_F(TcpSocketTest, ShutdownBothDirections) {
    auto [listen_fd, listen_port] = make_ipv4_listener();
    ASSERT_NE(listen_fd, -1);

    auto [client_socket, create_error] = TcpSocket::create(AF_INET);
    ASSERT_NE(client_socket, nullptr) << create_error;

    auto [address, address_error] = InetAddress::create("127.0.0.1", listen_port);
    ASSERT_NE(address, nullptr) << address_error;
    auto [connected, connect_error] = client_socket->connect(*address);
    EXPECT_TRUE(connect_error.empty()) << "connect() error: " << connect_error;

    sockaddr_in peer{};
    socklen_t length = sizeof(peer);
    const int accepted_fd = ::accept(listen_fd, reinterpret_cast<sockaddr*>(&peer), &length);
    ASSERT_NE(accepted_fd, -1);

    auto [ok, error] = client_socket->shutdown(SHUT_RDWR);
    EXPECT_TRUE(ok) << "shutdown(SHUT_RDWR) failed: " << error;

    ::close(accepted_fd);
    ::close(listen_fd);
}

// Test: shutdown() on a closed socket returns false with error
TEST_F(TcpSocketTest, ShutdownOnClosedSocket) {
    auto [socket, error] = TcpSocket::create(AF_INET);
    ASSERT_NE(socket, nullptr) << error;
    socket->close();

    auto [ok, shutdown_error] = socket->shutdown(SHUT_RDWR);
    EXPECT_FALSE(ok);
    EXPECT_FALSE(shutdown_error.empty());
}

// Test: send() on a closed socket returns error
TEST_F(TcpSocketTest, SendOnClosedSocket) {
    auto [socket, error] = TcpSocket::create(AF_INET);
    ASSERT_NE(socket, nullptr) << error;
    socket->close();

    const uint8_t data[] = {1, 2, 3};
    auto [bytes_sent, send_error] = socket->send(SimpleSpan<const uint8_t>{data});
    EXPECT_LT(bytes_sent, 0);
    EXPECT_FALSE(send_error.empty());
}

// Test: send() with empty span returns 0 immediately
TEST_F(TcpSocketTest, SendEmptyData) {
    auto [socket, error] = TcpSocket::create(AF_INET);
    ASSERT_NE(socket, nullptr) << error;

    const SimpleSpan<const uint8_t> empty_span{};
    auto [bytes_sent, send_error] = socket->send(empty_span);
    EXPECT_EQ(bytes_sent, 0);
    EXPECT_TRUE(send_error.empty());
}

// Test: receive() on a closed socket returns error
TEST_F(TcpSocketTest, ReceiveOnClosedSocket) {
    auto [socket, error] = TcpSocket::create(AF_INET);
    ASSERT_NE(socket, nullptr) << error;
    socket->close();

    uint8_t read_buffer[64];
    auto [bytes_recv, recv_error] = socket->receive(SimpleSpan<uint8_t>{read_buffer});
    EXPECT_LT(bytes_recv, 0);
    EXPECT_FALSE(recv_error.empty());
}

// Test: receive() with empty buffer returns 0 immediately
TEST_F(TcpSocketTest, ReceiveEmptyBuffer) {
    auto [socket, error] = TcpSocket::create(AF_INET);
    ASSERT_NE(socket, nullptr) << error;

    const SimpleSpan<uint8_t> empty_span{};
    auto [bytes_recv, recv_error] = socket->receive(empty_span);
    EXPECT_EQ(bytes_recv, 0);
    EXPECT_TRUE(recv_error.empty());
}

// Test: adopt(-1) returns nullptr with error
TEST_F(TcpSocketTest, AdoptInvalidFd) {
    auto [socket, error] = TcpSocket::adopt(-1);
    EXPECT_EQ(socket, nullptr);
    EXPECT_FALSE(error.empty());
}

// Test: get_peer_address() on a closed socket returns nullptr
TEST_F(TcpSocketTest, GetPeerAddressOnClosedSocket) {
    auto [socket, error] = TcpSocket::create(AF_INET);
    ASSERT_NE(socket, nullptr) << error;
    socket->close();

    auto [peer_address, peer_error] = socket->get_peer_address();
    EXPECT_EQ(peer_address, nullptr);
    EXPECT_FALSE(peer_error.empty());
}

// Test: get_local_address() on a closed socket returns nullptr
TEST_F(TcpSocketTest, GetLocalAddressOnClosedSocket) {
    auto [socket, error] = TcpSocket::create(AF_INET);
    ASSERT_NE(socket, nullptr) << error;
    socket->close();

    auto [local_address, local_error] = socket->get_local_address();
    EXPECT_EQ(local_address, nullptr);
    EXPECT_FALSE(local_error.empty());
}

// Test: connect to a listening loopback socket completes
// (exercises non-EINPROGRESS path on Linux loopback)
TEST_F(TcpSocketTest, ConnectImmediateLoopback) {
    auto [listen_fd, listen_port] = make_ipv4_listener();
    ASSERT_NE(listen_fd, -1);

    auto [client_socket, create_error] = TcpSocket::create(AF_INET);
    ASSERT_NE(client_socket, nullptr) << create_error;

    auto [address, address_error] = InetAddress::create("127.0.0.1", listen_port);
    ASSERT_NE(address, nullptr) << address_error;

    // On Linux loopback, connect() may return EINPROGRESS or succeed immediately.
    // Either way is a valid result -- we just verify it does not crash or throw.
    auto [connected, connect_error] = client_socket->connect(*address);
    // connected may be true (immediate) or false (EINPROGRESS) -- both are valid.
    // If it failed with an error message, that is a test environment issue.
    if (!connected) {
        // EINPROGRESS is expected -- not an error
        EXPECT_TRUE(connect_error.empty()) << "connect() failed unexpectedly: " << connect_error;
    }

    sockaddr_in peer{};
    socklen_t length = sizeof(peer);
    const int accepted_fd = ::accept(listen_fd, reinterpret_cast<sockaddr*>(&peer), &length);
    // Accept may fail if the connect was still in progress and we did not wait.
    // That is acceptable for this test.
    if (accepted_fd != -1) {
        ::close(accepted_fd);
    }

    ::close(listen_fd);
}

} // namespaces

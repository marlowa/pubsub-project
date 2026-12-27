// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

// A test library that makes one process's sends on chosen connections stop reaching the other
// end, from the moment a flag file appears, while the process carries on as though they had
// been sent.
//
// It exists to test what happens when a leading sequencer dies holding records its follower
// never received (BUG-0103). Stopping the follower with SIGSTOP does not produce that: what the
// leader sends while the follower is stopped waits in the follower's kernel receive buffer, and
// the follower reads it as soon as it runs again. Killing the leader at the right microsecond,
// between sending an order to the matching engine and sending its record to the follower, cannot
// be done on purpose. This library makes the gap as long as the test needs: once the flag file
// exists, nothing more the leader sends to its peer arrives, so every order it takes from then on
// is held by the leader and the engine and by nothing else.
//
// It is loaded into one process only, with LD_PRELOAD, and is configured by environment variables.
// Without the first two, it passes every send straight through and does nothing else:
//
//   PUBSUB_TEST_BLOCK_PORTS   the ports to block, separated by commas. A connection is blocked
//                             if either its local port or its remote port is one of them, so the
//                             listening port of each side covers both the connection this process
//                             accepted and the one it opened.
//   PUBSUB_TEST_BLOCK_FLAG    the path of the flag file. Sends pass through until it exists.
//   PUBSUB_TEST_BLOCK_CONFIRMATION
//                             optional: the path of a file the library creates when blocking begins.
//   PUBSUB_TEST_BLOCK_MODE    optional: "discard", the default, or "break". See below.
//
// For example, with everything on one command line:
//
//   LD_PRELOAD=lib/libblock_sends_to_ports.so PUBSUB_TEST_BLOCK_PORTS=11003,11004 PUBSUB_TEST_BLOCK_FLAG=/path/to/flag bin/sequencer ...
//
// It replaces send() and sendmsg(), the two calls the framework uses to write to a TCP socket: the
// reactor writes a connection's messages several at a time with one sendmsg() call
// (TcpSocket::send_gathered), and TcpSocket::send and the TLS handler use send(). It replaces write()
// too, which OpenSSL uses for the encrypted connections librdkafka makes to Kafka. All three follow the
// same rules below. By default a blocked send reports every byte as sent, so
// the process does not retry or fail. Blocking is all at once and never undone: once the flag
// has been seen, no later send on a blocked connection arrives, so the other end receives a whole
// number of the frames sent before the flag appeared and nothing after.
//
// With PUBSUB_TEST_BLOCK_MODE set to "break", a blocked send fails instead, with ECONNRESET, as a send on a
// connection the other end has reset does, so the process closes the connection as it would after a real break.
// In this mode the block lasts only while the flag file exists: every send on a blocked connection looks for
// the file, and once it has been removed, sends pass through again and a connection the process makes anew
// works. This is for testing what a process does while a connection is down and after it comes back, which
// discarding cannot show, because the connection stays up.
//
// When blocking begins, it creates the confirmation file, which the test waits for as evidence that
// the block really was in force rather than assuming it. The flag is noticed at the first send after
// it appears, so the confirmation file appears then too. It also writes one line to standard error
// then, for a person reading the process's output.
//
// It is not for use in a live venue.

#include <arpa/inet.h> // IWYU pragma: keep
#include <dlfcn.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <unistd.h>

#include <atomic>
#include <cerrno>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <set>
#include <string>
#include <string_view>

namespace {

using SendFunction = ssize_t (*)(int, const void*, size_t, int);
using SendMessageFunction = ssize_t (*)(int, const msghdr*, int);
using WriteFunction = ssize_t (*)(int, const void*, size_t);

struct Configuration {
    std::set<uint16_t> blocked_ports;
    std::string flag_path;
    std::string confirmation_path;
    // Whether a blocked send fails, and only while the flag file exists, rather than being discarded for good.
    bool break_connections{false};
    SendFunction real_send{nullptr};
    SendMessageFunction real_send_message{nullptr};
    WriteFunction real_write{nullptr};
};

std::set<uint16_t> parse_ports(const char* text) {
    std::set<uint16_t> ports;
    if (text == nullptr) {
        return ports;
    }
    std::string_view remaining(text);
    while (!remaining.empty()) {
        const size_t comma = remaining.find(',');
        const std::string port_text(remaining.substr(0, comma));
        const int64_t port = std::strtol(port_text.c_str(), nullptr, 10);
        if (port > 0 && port <= 65'535) {
            ports.insert(static_cast<uint16_t>(port));
        }
        if (comma == std::string_view::npos) {
            break;
        }
        remaining.remove_prefix(comma + 1);
    }
    return ports;
}

// Read once, on the first send, which happens long after the process has started and its
// environment is settled. A function-local static is initialised exactly once even when several
// threads send at the same moment.
const Configuration& configuration() {
    static const Configuration loaded = [] {
        Configuration result;
        result.blocked_ports = parse_ports(std::getenv("PUBSUB_TEST_BLOCK_PORTS"));
        const char* flag = std::getenv("PUBSUB_TEST_BLOCK_FLAG");
        result.flag_path = flag == nullptr ? "" : flag;
        const char* confirmation = std::getenv("PUBSUB_TEST_BLOCK_CONFIRMATION");
        result.confirmation_path = confirmation == nullptr ? "" : confirmation;
        const char* mode = std::getenv("PUBSUB_TEST_BLOCK_MODE");
        result.break_connections = mode != nullptr && std::string_view(mode) == "break";
        result.real_send = reinterpret_cast<SendFunction>(dlsym(RTLD_NEXT, "send"));
        result.real_send_message = reinterpret_cast<SendMessageFunction>(dlsym(RTLD_NEXT, "sendmsg"));
        result.real_write = reinterpret_cast<WriteFunction>(dlsym(RTLD_NEXT, "write"));
        return result;
    }();
    return loaded;
}

// NOLINTNEXTLINE(cppcoreguidelines-avoid-non-const-global-variables) -- the interposed write() and close(), which have no object to hold it, read it
std::atomic<bool> blocking{false};

uint16_t port_of(const sockaddr_storage& address) {
    if (address.ss_family == AF_INET) {
        sockaddr_in ipv4{};
        std::memcpy(&ipv4, &address, sizeof(ipv4));
        return ntohs(ipv4.sin_port);
    }
    if (address.ss_family == AF_INET6) {
        sockaddr_in6 ipv6{};
        std::memcpy(&ipv6, &address, sizeof(ipv6));
        return ntohs(ipv6.sin6_port);
    }
    return 0;
}

bool connection_is_blocked(int file_descriptor, const std::set<uint16_t>& blocked_ports) {
    sockaddr_storage local{};
    socklen_t local_length = sizeof(local);
    if (getsockname(file_descriptor, reinterpret_cast<sockaddr*>(&local), &local_length) == 0 && blocked_ports.count(port_of(local)) != 0) {
        return true;
    }
    sockaddr_storage remote{};
    socklen_t remote_length = sizeof(remote);
    return getpeername(file_descriptor, reinterpret_cast<sockaddr*>(&remote), &remote_length) == 0 && blocked_ports.count(port_of(remote)) != 0;
}

// Creates the confirmation file and says on standard error that blocking has begun, the first time only.
void announce_blocking(const Configuration& config, std::string_view announcement) {
    if (blocking.exchange(true, std::memory_order_acq_rel)) {
        return;
    }
    // The real write, not this library's own: the announcement goes to standard error, which is never blocked, and
    // calling the real one keeps this function from calling itself through write().
    if (config.real_write != nullptr) {
        [[maybe_unused]] const ssize_t written = config.real_write(STDERR_FILENO, announcement.data(), announcement.size());
    }
    if (!config.confirmation_path.empty()) {
        const int confirmation = open(config.confirmation_path.c_str(), O_WRONLY | O_CREAT | O_CLOEXEC, 0644);
        if (confirmation >= 0) {
            close(confirmation);
        }
    }
}

// Whether blocking is in force, checking for the flag file until it is. The check is one system
// call per send while the flag is absent, which is acceptable in the one process under test.
bool blocking_has_begun(const Configuration& config) {
    if (blocking.load(std::memory_order_acquire)) {
        return true;
    }
    if (access(config.flag_path.c_str(), F_OK) != 0) {
        return false;
    }
    announce_blocking(config, "block_sends_to_ports: the flag file exists; sends to the blocked ports are now discarded\n");
    return true;
}

// In "break" mode: whether the flag file exists now. One system call for each send on a blocked connection.
bool connections_are_broken(const Configuration& config) {
    if (access(config.flag_path.c_str(), F_OK) != 0) {
        return false;
    }
    announce_blocking(config, "block_sends_to_ports: the flag file exists; sends to the blocked ports now fail until it is removed\n");
    return true;
}

// What happens to one send on a connection, by the rules described at the top of this file.
enum class SendOutcome : uint8_t { PassThrough, Discard, Fail };

SendOutcome outcome_of_send(const Configuration& config, int file_descriptor) {
    if (config.blocked_ports.empty() || config.flag_path.empty()) {
        return SendOutcome::PassThrough;
    }
    if (config.break_connections) {
        if (connection_is_blocked(file_descriptor, config.blocked_ports) && connections_are_broken(config)) {
            return SendOutcome::Fail;
        }
        return SendOutcome::PassThrough;
    }
    if (blocking_has_begun(config) && connection_is_blocked(file_descriptor, config.blocked_ports)) {
        return SendOutcome::Discard;
    }
    return SendOutcome::PassThrough;
}

} // namespaces

extern "C" ssize_t send(int file_descriptor, const void* data, size_t size, int flags) {
    const Configuration& config = configuration();
    if (config.real_send == nullptr) {
        errno = ENOSYS;
        return -1;
    }
    switch (outcome_of_send(config, file_descriptor)) {
        case SendOutcome::Discard:
            return static_cast<ssize_t>(size);
        case SendOutcome::Fail:
            errno = ECONNRESET;
            return -1;
        case SendOutcome::PassThrough:
            break;
    }
    return config.real_send(file_descriptor, data, size, flags);
}

// Most of what a process writes this way goes to files. connection_is_blocked() is false for those, because they have no port.
extern "C" ssize_t write(int file_descriptor, const void* data, size_t size) {
    const Configuration& config = configuration();
    if (config.real_write == nullptr) {
        errno = ENOSYS;
        return -1;
    }
    switch (outcome_of_send(config, file_descriptor)) {
        case SendOutcome::Discard:
            return static_cast<ssize_t>(size);
        case SendOutcome::Fail:
            errno = ECONNRESET;
            return -1;
        case SendOutcome::PassThrough:
            break;
    }
    return config.real_write(file_descriptor, data, size);
}

extern "C" ssize_t sendmsg(int file_descriptor, const msghdr* message, int flags) {
    const Configuration& config = configuration();
    if (config.real_send_message == nullptr) {
        errno = ENOSYS;
        return -1;
    }
    switch (outcome_of_send(config, file_descriptor)) {
        case SendOutcome::Discard: {
            // Every byte of every piece is reported as sent, as a discarded send() reports its whole buffer.
            size_t size = 0;
            for (size_t piece = 0; piece < message->msg_iovlen; ++piece) {
                size += message->msg_iov[piece].iov_len;
            }
            return static_cast<ssize_t>(size);
        }
        case SendOutcome::Fail:
            errno = ECONNRESET;
            return -1;
        case SendOutcome::PassThrough:
            break;
    }
    return config.real_send_message(file_descriptor, message, flags);
}

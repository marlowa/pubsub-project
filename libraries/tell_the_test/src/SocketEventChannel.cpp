// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <array>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>
#include <utility>
#include <vector>

#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <unistd.h>

#include <tell_the_test/SocketEventChannel.hpp>

namespace tell_the_test {

namespace {

// The 24 bytes in front of every message, in network byte order (big-endian): the length of the message, four bytes; its
// kind, two; a version, one; nothing, one; a sequence number that is not used here, eight; a fixed value that shows the
// stream has not lost its place, four; nothing, four. python/pdu_framing.py reads and writes the same.
constexpr size_t header_size = 24;
constexpr size_t message_id_at = 4;
constexpr size_t version_at = 6;
constexpr size_t canary_at = 16;
constexpr uint32_t canary = 0xC0FFEE00;
constexpr uint8_t version = 1;
// The test sends only questions of eight bytes. Anything much larger means that the stream has lost its place.
constexpr size_t largest_question = 1024;

uint32_t read_big_endian(const uint8_t* bytes, size_t count) {
    uint32_t value = 0;
    for (size_t index = 0; index < count; ++index) {
        value = (value << 8) | bytes[index];
    }
    return value;
}

void write_big_endian(uint8_t* bytes, uint32_t value, size_t count) {
    for (size_t index = 0; index < count; ++index) {
        bytes[index] = static_cast<uint8_t>(value >> (8 * (count - 1 - index)));
    }
}

} // un-named namespace

SocketEventChannel::~SocketEventChannel() {
    close_connection();
}

SocketEventChannel::SocketEventChannel(std::string component, int64_t instance, std::string thread)
    : channel_(*this, std::move(component), instance, std::move(thread)) {}

bool SocketEventChannel::connect_to_test(const std::string& host, uint16_t port) {
    close_connection();
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_port = htons(port);
    if (inet_pton(AF_INET, host.c_str(), &address.sin_addr) != 1) {
        return false;
    }
    socket_ = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (socket_ < 0) {
        return false;
    }
    if (connect(socket_, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) != 0 || fcntl(socket_, F_SETFL, O_NONBLOCK) != 0) {
        close_connection();
        return false;
    }
    const int on = 1;
    // Each event goes at once instead of waiting to share a packet. If this fails events are only slower to arrive.
    static_cast<void>(setsockopt(socket_, IPPROTO_TCP, TCP_NODELAY, &on, sizeof(on)));
    channel_.connected();
    return is_connected();
}

void SocketEventChannel::close_connection() {
    channel_.disconnected();
    received_.clear();
    if (socket_ >= 0) {
        close(socket_);
        socket_ = -1;
    }
}

void SocketEventChannel::send_to_test(int16_t message_id, const uint8_t* bytes, size_t size) {
    std::vector<uint8_t> frame(header_size + size, 0);
    write_big_endian(frame.data(), static_cast<uint32_t>(size), sizeof(uint32_t));
    write_big_endian(frame.data() + message_id_at, static_cast<uint16_t>(message_id), sizeof(uint16_t));
    frame[version_at] = version;
    write_big_endian(frame.data() + canary_at, canary, sizeof(uint32_t));
    if (size > 0) {
        std::memcpy(frame.data() + header_size, bytes, size);
    }
    ssize_t sent = 0;
    do {
        sent = ::send(socket_, frame.data(), frame.size(), MSG_NOSIGNAL);
    } while (sent < 0 && errno == EINTR);
    // The connection is full, or gone. An event left out would let a test conclude that it never happened, so the
    // connection is closed instead, which the test cannot miss.
    if (sent != static_cast<ssize_t>(frame.size())) {
        close_connection();
    }
}

void SocketEventChannel::answer_questions() {
    std::array<uint8_t, 4096> arriving{};
    while (socket_ >= 0) {
        const ssize_t count = recv(socket_, arriving.data(), arriving.size(), 0);
        if (count < 0 && errno == EINTR) {
            continue;
        }
        if (count < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            break;
        }
        if (count <= 0) {
            close_connection();
            return;
        }
        received_.insert(received_.end(), arriving.data(), arriving.data() + count);
    }
    while (received_.size() >= header_size) {
        const size_t size = read_big_endian(received_.data(), sizeof(uint32_t));
        if (read_big_endian(received_.data() + canary_at, sizeof(uint32_t)) != canary || size > largest_question) {
            close_connection();
            return;
        }
        if (received_.size() < header_size + size) {
            return;
        }
        const auto message_id = static_cast<int16_t>(read_big_endian(received_.data() + message_id_at, sizeof(uint16_t)));
        channel_.received(message_id, received_.data() + header_size, size);
        if (!is_connected()) {
            return; // the answer could not be sent, so what was received has been discarded
        }
        received_.erase(received_.begin(), received_.begin() + static_cast<std::ptrdiff_t>(header_size + size));
    }
}

} // namespaces

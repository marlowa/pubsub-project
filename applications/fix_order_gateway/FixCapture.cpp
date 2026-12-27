// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include "FixCapture.hpp"

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <string>
#include <thread>

#include <pubsub_itc_fw/FwLogLevel.hpp>
#include <pubsub_itc_fw/LoggingMacros.hpp>
#include <pubsub_itc_fw/QuillLogger.hpp>
#include <pubsub_itc_fw/StringUtils.hpp>

namespace fix_order_gateway {

namespace {

// Returns true when all four bytes were written.
[[nodiscard]] bool write_uint32_le(FILE* file, uint32_t value) {
    std::array<uint8_t, 4> buffer{};
    buffer[0] = static_cast<uint8_t>(value & 0xFFU);
    buffer[1] = static_cast<uint8_t>((value >> 8) & 0xFFU);
    buffer[2] = static_cast<uint8_t>((value >> 16) & 0xFFU);
    buffer[3] = static_cast<uint8_t>((value >> 24) & 0xFFU);
    return std::fwrite(buffer.data(), 1, buffer.size(), file) == buffer.size();
}

// Returns true when all eight bytes were written.
[[nodiscard]] bool write_int64_le(FILE* file, int64_t value) {
    std::array<uint8_t, 8> buffer{};
    const auto u = static_cast<uint64_t>(value);
    buffer[0] = static_cast<uint8_t>(u & 0xFFU);
    buffer[1] = static_cast<uint8_t>((u >> 8) & 0xFFU);
    buffer[2] = static_cast<uint8_t>((u >> 16) & 0xFFU);
    buffer[3] = static_cast<uint8_t>((u >> 24) & 0xFFU);
    buffer[4] = static_cast<uint8_t>((u >> 32) & 0xFFU);
    buffer[5] = static_cast<uint8_t>((u >> 40) & 0xFFU);
    buffer[6] = static_cast<uint8_t>((u >> 48) & 0xFFU);
    buffer[7] = static_cast<uint8_t>((u >> 56) & 0xFFU);
    return std::fwrite(buffer.data(), 1, buffer.size(), file) == buffer.size();
}

} // un-named namespace

FixCapture::FixCapture(const std::string& file_path, pubsub_itc_fw::QuillLogger& logger, size_t ring_bytes)
    : file_path_(file_path), logger_(logger), ring_(ring_bytes, 0), capacity_(ring_bytes) {
    PUBSUB_LOG(logger_, pubsub_itc_fw::FwLogLevel::Info, "FixCapture: capture started, writing to {} (ring {} MB)", file_path_, ring_bytes / (1024 * 1024));
    writer_thread_.start([this]() { writer_loop(); });
}

FixCapture::~FixCapture() {
    shutdown_.store(true, std::memory_order_release);
    writer_thread_.join();
}

void FixCapture::capture(Direction direction, const uint8_t* data, size_t size, int64_t timestamp_ns) {
    // Total ring space needed: header + payload, padded to 4-byte alignment.
    // Plus header_bytes for a possible sentinel if the record doesn't fit
    // before the end of the ring (worst case: write a sentinel then wrap).
    const size_t needed = slot_bytes(size) + header_bytes;

    const size_t write = write_offset_.load(std::memory_order_relaxed);
    const size_t read = read_offset_.load(std::memory_order_acquire);

    if (write - read + needed > capacity_) {
        PUBSUB_LOG_STR(logger_, pubsub_itc_fw::FwLogLevel::Warning, "FixCapture: ring buffer full -- dropping record");
        return;
    }

    size_t position = write % capacity_;

    // If the record doesn't fit contiguously before the end of the ring,
    // write a sentinel at the current position and wrap to the start.
    if (position + slot_bytes(size) > capacity_) {
        // Write sentinel header at position (payload_size = SENTINEL, rest don't matter).
        uint8_t* p = ring_.data() + position;
        const uint32_t s = sentinel_size;
        std::memcpy(p, &s, 4);
        // Advance write_offset to skip the remaining bytes at the end of the ring.
        const size_t skip = capacity_ - position;
        position = 0;
        write_offset_.store(write + skip, std::memory_order_relaxed);
    }

    // Pack the record header directly into the ring.
    uint8_t* slot = ring_.data() + position;

    const auto payload_size = static_cast<uint32_t>(size);
    std::memcpy(slot, &payload_size, 4);
    std::memcpy(slot + 4, &timestamp_ns, 8);
    slot[12] = static_cast<uint8_t>(direction);
    // slot[13..15]: padding (already zeroed from construction)

    std::memcpy(slot + header_bytes, data, size);

    write_offset_.store(write_offset_.load(std::memory_order_relaxed) + slot_bytes(size), std::memory_order_release);
}

void FixCapture::writer_loop() {
    // Closing writes out whatever the C library still holds, so it can fail just as a write can.
    auto file_deleter = [this](FILE* f) {
        if (f != nullptr && std::fclose(f) != 0) {
            PUBSUB_LOG(logger_, pubsub_itc_fw::FwLogLevel::Error, "FixCapture: closing the capture file {} failed: {}", file_path_,
                       pubsub_itc_fw::StringUtils::get_errno_string());
        }
    };
    std::unique_ptr<FILE, decltype(file_deleter)> file(std::fopen(file_path_.c_str(), "wb"), file_deleter);
    if (!file) {
        PUBSUB_LOG(logger_, pubsub_itc_fw::FwLogLevel::Error, "FixCapture: failed to open capture file: {}", file_path_);
        return;
    }

    constexpr auto flush_interval = std::chrono::milliseconds{200};
    auto last_flush = std::chrono::steady_clock::now();
    bool dirty = false;

    // A capture file that cannot be written to, because the disk is full for example, is reported once. The writer
    // goes on taking records out of the ring all the same, so that the gateway thread never finds the ring full on
    // account of the disk; the records it cannot write are missing from the capture.
    bool failure_reported = false;
    auto report_failure = [&](const char* what) {
        if (!failure_reported) {
            PUBSUB_LOG(logger_, pubsub_itc_fw::FwLogLevel::Error, "FixCapture: {} the capture file {} failed: {}. Records may be missing from it from now on",
                       what, file_path_, pubsub_itc_fw::StringUtils::get_errno_string());
            failure_reported = true;
        }
    };
    auto flush = [&]() {
        if (std::fflush(file.get()) != 0) {
            report_failure("flushing");
        }
    };

    auto drain = [&]() {
        size_t read = read_offset_.load(std::memory_order_relaxed);
        const size_t write = write_offset_.load(std::memory_order_acquire);

        while (read < write) {
            const size_t position = read % capacity_;
            const uint8_t* slot = ring_.data() + position;

            uint32_t payload_size{};
            std::memcpy(&payload_size, slot, 4);

            if (payload_size == sentinel_size) {
                // Sentinel: skip remaining bytes at end of ring, wrap to start.
                const size_t skip = capacity_ - position;
                read += skip;
                read_offset_.store(read, std::memory_order_release);
                continue;
            }

            int64_t timestamp_ns{};
            std::memcpy(&timestamp_ns, slot + 4, 8);
            const uint8_t direction = slot[12];
            const uint8_t* payload = slot + header_bytes;

            const bool written = write_uint32_le(file.get(), payload_size) && write_int64_le(file.get(), timestamp_ns) &&
                                 std::fwrite(&direction, 1, 1, file.get()) == 1 &&
                                 std::fwrite(payload, 1, static_cast<size_t>(payload_size), file.get()) == static_cast<size_t>(payload_size);
            if (!written) {
                report_failure("writing to");
            }

            read += slot_bytes(static_cast<size_t>(payload_size));
            read_offset_.store(read, std::memory_order_release);
            dirty = true;
        }
    };

    for (;;) {
        drain();

        const auto now = std::chrono::steady_clock::now();
        if (dirty && (now - last_flush) >= flush_interval) {
            flush();
            last_flush = now;
            dirty = false;
        }

        if (shutdown_.load(std::memory_order_acquire)) {
            drain();
            flush();
            break;
        }

        std::this_thread::sleep_for(std::chrono::milliseconds{1});
    }

    file.reset();
    PUBSUB_LOG(logger_, pubsub_itc_fw::FwLogLevel::Info, "FixCapture: capture file closed: {}", file_path_);
}

} // namespaces

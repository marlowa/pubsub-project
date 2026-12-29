#pragma once

// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <optional>
#include <string_view>

namespace tell_the_test {

/// The number that says what kind each of the library's own three messages is. A program's events use any others.
namespace message_ids {
inline constexpr int16_t hello = 140;              ///< The first message on a connection: who is speaking.
inline constexpr int16_t checkpoint_request = 141; ///< From the test: have you told me everything?
inline constexpr int16_t checkpoint_reached = 142; ///< The answer: yes.
} // namespaces

/**
 * @brief Writes the fields of a message, one after another, into a buffer it is given.
 *
 * The layout is the simplest that works: integers are little-endian, a truth value is one byte, and a string is its
 * length in four bytes followed by its characters. tell_the_test.py reads the same fields in the same order.
 *
 * Nothing is allocated. A field that does not fit is not written, and fits() is false from then on.
 */
class FieldWriter {
  public:
    FieldWriter(uint8_t* buffer, size_t capacity) : buffer_(buffer), capacity_(capacity) {}

    void write_integer(int64_t value) {
        write_little_endian(static_cast<uint64_t>(value), sizeof(int64_t));
    }

    void write_truth(bool value) {
        write_little_endian(value ? 1 : 0, 1);
    }

    void write_string(std::string_view value) {
        constexpr size_t length_size = sizeof(uint32_t);
        if (!has_room_for(length_size + value.size())) {
            return;
        }
        write_little_endian(value.size(), length_size);
        if (!value.empty()) {
            std::memcpy(buffer_ + size_, value.data(), value.size());
            size_ += value.size();
        }
    }

    /// Whether every field written so far was written whole.
    [[nodiscard]] bool fits() const {
        return fits_;
    }

    /// How many bytes have been written.
    [[nodiscard]] size_t size() const {
        return size_;
    }

  private:
    bool has_room_for(size_t bytes) {
        fits_ = fits_ && capacity_ - size_ >= bytes;
        return fits_;
    }

    void write_little_endian(uint64_t value, size_t bytes) {
        if (!has_room_for(bytes)) {
            return;
        }
        for (size_t index = 0; index < bytes; ++index) {
            buffer_[size_++] = static_cast<uint8_t>(value >> (8 * index));
        }
    }

    uint8_t* buffer_;
    size_t capacity_;
    size_t size_{0};
    bool fits_{true};
};

/// Reads the fields of a message in the order they were written. A field that is not there whole gives no value.
class FieldReader {
  public:
    FieldReader(const uint8_t* bytes, size_t size) : bytes_(bytes), size_(size) {}

    std::optional<int64_t> read_integer() {
        const std::optional<uint64_t> value = read_little_endian(sizeof(int64_t));
        return value.has_value() ? std::optional<int64_t>{static_cast<int64_t>(*value)} : std::nullopt;
    }

    /// The string points into the bytes being read, so it lasts only as long as they do.
    std::optional<std::string_view> read_string() {
        const std::optional<uint64_t> length = read_little_endian(sizeof(uint32_t));
        if (!length.has_value() || size_ - position_ < *length) {
            return std::nullopt;
        }
        const std::string_view value(reinterpret_cast<const char*>(bytes_ + position_), static_cast<size_t>(*length));
        position_ += value.size();
        return value;
    }

  private:
    std::optional<uint64_t> read_little_endian(size_t bytes) {
        if (size_ - position_ < bytes) {
            return std::nullopt;
        }
        uint64_t value = 0;
        for (size_t index = 0; index < bytes; ++index) {
            value |= static_cast<uint64_t>(bytes_[position_++]) << (8 * index);
        }
        return value;
    }

    const uint8_t* bytes_;
    size_t size_;
    size_t position_{0};
};

/// Who is speaking on a connection. The strings point into the bytes the message was read from.
struct Hello {
    std::string_view component; ///< The name the test knows the program by.
    int64_t instance{0};        ///< Which of several copies of the program it is.
    std::string_view thread;    ///< The thread that sends the events, for a program with more than one.
    int64_t process_id{0};      ///< Lets the test tell a program that ended from one that only lost its connection.
};

inline void write_hello(FieldWriter& writer, const Hello& hello) {
    writer.write_string(hello.component);
    writer.write_integer(hello.instance);
    writer.write_string(hello.thread);
    writer.write_integer(hello.process_id);
}

inline std::optional<Hello> read_hello(const uint8_t* bytes, size_t size) {
    FieldReader reader(bytes, size);
    const std::optional<std::string_view> component = reader.read_string();
    const std::optional<int64_t> instance = reader.read_integer();
    const std::optional<std::string_view> thread = reader.read_string();
    const std::optional<int64_t> process_id = reader.read_integer();
    if (!component.has_value() || !instance.has_value() || !thread.has_value() || !process_id.has_value()) {
        return std::nullopt;
    }
    return Hello{*component, *instance, *thread, *process_id};
}

} // namespaces

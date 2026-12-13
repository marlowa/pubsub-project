#pragma once

// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <cstdint>
#include <string_view>
#include <vector>

namespace external_messaging {

/**
 * @brief Writes values in Apache Avro's binary encoding, adding each to the end of a buffer of bytes.
 *
 * The encoders that the DSL generator produces for the messages of external topics write through this class. Avro's
 * specification defines the encoding, and it holds no names or types: a reader needs the schema the values were written
 * with (docs/pubsub/oar_external_stream.md, section 4.2).
 *
 * The buffer belongs to the caller and grows as it needs to. A caller that encodes many messages clears the buffer between
 * them and uses it again, so that memory is allocated only until it has held the largest message.
 */
class AvroBinaryWriter {
  public:
    /**
     * @param[in] destination Where the bytes are added. It must outlive this object.
     */
    explicit AvroBinaryWriter(std::vector<uint8_t>& destination) : destination_(destination) {}

    /**
     * @brief Adds an Avro int or long, which have the same encoding: 1 to 10 bytes, fewer for a value nearer to zero.
     *
     * Avro writes the position of an enum's symbol, the position of a union's type and the length of text in the same
     * way, so this writes those too.
     *
     * @param[in] value The number to add.
     */
    void append_integer(int64_t value) {
        // Doubling the number, and giving the odd numbers to the negative ones, makes -1 into 1, 1 into 2 and -2 into 3, so
        // that a small negative number is short as well. Each byte then holds 7 bits, lowest first, and its top bit says
        // that another byte follows.
        uint64_t remaining = (static_cast<uint64_t>(value) << 1) ^ (value < 0 ? ~uint64_t{0} : uint64_t{0});
        while (remaining > 0x7F) {
            destination_.push_back(static_cast<uint8_t>((remaining & 0x7F) | 0x80));
            remaining >>= 7;
        }
        destination_.push_back(static_cast<uint8_t>(remaining));
    }

    /**
     * @brief Adds an Avro boolean, which is one byte.
     *
     * @param[in] value The value to add.
     */
    void append_boolean(bool value) {
        destination_.push_back(value ? uint8_t{1} : uint8_t{0});
    }

    /**
     * @brief Adds an Avro string or bytes value, which have the same encoding: the length, then the bytes themselves.
     *
     * Avro requires a string to be UTF-8. This does not check that it is.
     *
     * @param[in] text The bytes to add.
     */
    void append_text(std::string_view text) {
        append_integer(static_cast<int64_t>(text.size()));
        destination_.insert(destination_.end(), text.begin(), text.end());
    }

  private:
    std::vector<uint8_t>& destination_;
};

} // namespaces

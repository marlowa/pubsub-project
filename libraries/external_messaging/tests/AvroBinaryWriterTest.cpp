// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <cstdint>
#include <limits>
#include <string_view>
#include <vector>

#include <gtest/gtest.h>

#include <external_messaging/AvroBinaryWriter.hpp>

namespace {

using Bytes = std::vector<uint8_t>;

Bytes encoded_integer(int64_t value) {
    Bytes bytes;
    external_messaging::AvroBinaryWriter writer(bytes);
    writer.append_integer(value);
    return bytes;
}

Bytes encoded_text(std::string_view text) {
    Bytes bytes;
    external_messaging::AvroBinaryWriter writer(bytes);
    writer.append_text(text);
    return bytes;
}

// The values and their encodings are the examples in Avro's specification.
TEST(AvroBinaryWriterTest, WritesTheSpecificationsExampleIntegers) {
    EXPECT_EQ(encoded_integer(0), Bytes({0x00}));
    EXPECT_EQ(encoded_integer(-1), Bytes({0x01}));
    EXPECT_EQ(encoded_integer(1), Bytes({0x02}));
    EXPECT_EQ(encoded_integer(-2), Bytes({0x03}));
    EXPECT_EQ(encoded_integer(2), Bytes({0x04}));
    EXPECT_EQ(encoded_integer(-64), Bytes({0x7f}));
    EXPECT_EQ(encoded_integer(64), Bytes({0x80, 0x01}));
}

TEST(AvroBinaryWriterTest, WritesTheLargestAndSmallestIntegers) {
    EXPECT_EQ(encoded_integer(std::numeric_limits<int64_t>::max()), Bytes({0xfe, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x01}));
    EXPECT_EQ(encoded_integer(std::numeric_limits<int64_t>::min()), Bytes({0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x01}));
}

TEST(AvroBinaryWriterTest, WritesTextAsItsLengthAndItsBytes) {
    EXPECT_EQ(encoded_text("foo"), Bytes({0x06, 0x66, 0x6f, 0x6f}));
    EXPECT_EQ(encoded_text(""), Bytes({0x00}));
}

// Text of 64 bytes is the shortest whose length takes two bytes to write.
TEST(AvroBinaryWriterTest, WritesTextWhoseLengthNeedsTwoBytes) {
    const std::vector<char> letters(64, 'a');
    Bytes expected({0x80, 0x01});
    expected.insert(expected.end(), 64, 'a');
    EXPECT_EQ(encoded_text(std::string_view(letters.data(), letters.size())), expected);
}

TEST(AvroBinaryWriterTest, WritesABooleanAsOneByte) {
    Bytes bytes;
    external_messaging::AvroBinaryWriter writer(bytes);
    for (const bool value : {true, false}) {
        writer.append_boolean(value);
    }
    EXPECT_EQ(bytes, Bytes({0x01, 0x00}));
}

TEST(AvroBinaryWriterTest, AddsToWhatTheBufferAlreadyHolds) {
    Bytes bytes({0xaa});
    external_messaging::AvroBinaryWriter writer(bytes);
    writer.append_integer(1);
    EXPECT_EQ(bytes, Bytes({0xaa, 0x02}));
}

} // namespaces

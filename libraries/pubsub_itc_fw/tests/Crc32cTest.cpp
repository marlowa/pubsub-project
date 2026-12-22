// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

#include <gtest/gtest.h>

#include <pubsub_itc_fw/Crc32c.hpp>

using pubsub_itc_fw::Crc32c;

// Known-good test vectors (CRC-32C, the Castagnoli polynomial 0x82F63B78), from RFC 3720 and the usual check value

TEST(Crc32cTest, EmptyInputGivesZero) {
    EXPECT_EQ(Crc32c::compute(nullptr, 0), 0x00000000U);
}

TEST(Crc32cTest, SingleByteA) {
    const char data = 'a';
    EXPECT_EQ(Crc32c::compute(&data, 1), 0xC1D04330U);
}

TEST(Crc32cTest, ThreeBytesAbc) {
    const char data[] = "abc";
    EXPECT_EQ(Crc32c::compute(data, 3), 0x364B3FB7U);
}

TEST(Crc32cTest, StandardCheckVector123456789) {
    // The check value every description of CRC-32C gives.
    const char data[] = "123456789";
    EXPECT_EQ(Crc32c::compute(data, 9), 0xE3069283U);
}

TEST(Crc32cTest, ThirtyTwoZeroBytes) {
    // RFC 3720, appendix B.4.
    const std::vector<uint8_t> data(32, 0);
    EXPECT_EQ(Crc32c::compute(data.data(), data.size()), 0x8A9136AAU);
}

TEST(Crc32cTest, ThirtyTwoAscendingBytes) {
    // RFC 3720, appendix B.4: the bytes 0 to 31.
    std::vector<uint8_t> data(32);
    for (size_t index = 0; index < data.size(); ++index) {
        data[index] = static_cast<uint8_t>(index);
    }
    EXPECT_EQ(Crc32c::compute(data.data(), data.size()), 0x46DD794EU);
}

// The checksum is taken eight bytes at a time and then a byte at a time, so a buffer fed in two pieces, split at every
// point and starting at every alignment, must give what it gives fed whole.
TEST(Crc32cTest, FeedingInTwoPiecesSplitAnywhereAtAnyAlignmentGivesTheSameChecksum) {
    std::vector<uint8_t> storage(200);
    for (size_t index = 0; index < storage.size(); ++index) {
        storage[index] = static_cast<uint8_t>(index * 31U + 7U);
    }
    constexpr size_t length = 100;
    for (size_t start = 0; start < 8; ++start) {
        const uint8_t* data = storage.data() + start;
        const uint32_t whole = Crc32c::compute(data, length);
        for (size_t split = 0; split <= length; ++split) {
            Crc32c crc;
            crc.feed(data, split);
            crc.feed(data + split, length - split);
            EXPECT_EQ(crc.finalize(), whole) << "start " << start << ", split at " << split;
        }
    }
}

// Incremental feed produces same result as single-pass compute

TEST(Crc32cTest, IncrementalFeedMatchesCompute) {
    const char part1[] = "Hello, ";
    const char part2[] = "world!";

    char combined[14];
    // The thirteen bytes are checksummed as bytes, with their length given, so no terminating zero is needed.
    // NOLINTBEGIN(bugprone-not-null-terminated-result)
    std::memcpy(combined, part1, 7);
    std::memcpy(combined + 7, part2, 6);
    // NOLINTEND(bugprone-not-null-terminated-result)

    Crc32c crc;
    crc.feed(part1, 7);
    crc.feed(part2, 6);
    const uint32_t incremental = crc.finalize();

    const uint32_t single = Crc32c::compute(combined, 13);
    EXPECT_EQ(incremental, single);
}

TEST(Crc32cTest, ByteByByteMatchesCompute) {
    const std::string data = "123456789";

    Crc32c crc;
    for (char c : data) {
        crc.feed(&c, 1);
    }
    EXPECT_EQ(crc.finalize(), Crc32c::compute(data.data(), data.size()));
}

// finalize() resets state -- can be reused

TEST(Crc32cTest, FinalizeResetsState) {
    const char data[] = "abc";

    Crc32c crc;
    crc.feed(data, 3);
    const uint32_t first = crc.finalize();

    crc.feed(data, 3);
    const uint32_t second = crc.finalize();

    EXPECT_EQ(first, second);
}

TEST(Crc32cTest, FinalizeOnFreshObjectGivesZero) {
    Crc32c crc;
    EXPECT_EQ(crc.finalize(), 0x00000000U);
}

// Order sensitivity -- different orderings give different results

TEST(Crc32cTest, OrderMatters) {
    const char ab[] = "ab";
    const char ba[] = "ba";
    EXPECT_NE(Crc32c::compute(ab, 2), Crc32c::compute(ba, 2));
}

// Distinct inputs give distinct checksums

TEST(Crc32cTest, DifferentInputsGiveDifferentChecksums) {
    EXPECT_NE(Crc32c::compute("foo", 3), Crc32c::compute("bar", 3));
}

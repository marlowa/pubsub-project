// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

/**
 * @file MappedRecordRingTest.cpp
 * @brief Unit tests for pubsub_itc_fw::MappedRecordRing.
 *
 * The ring exists so that the records a process wrote are still there for the next process, so most of these tests close
 * the ring and open it again, which is what a restart does, less the death of the process. The tests at the end damage
 * the file the way a process that dies part way through writing a record leaves it.
 */

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <ios>
#include <string>
#include <system_error>
#include <vector>

#include <cstdlib>
#include <stdlib.h> // NOLINT(hicpp-deprecated-headers,modernize-deprecated-headers) -- for POSIX's mkdtemp, which <cstdlib> does not declare

#include <gtest/gtest.h>

#include <pubsub_itc_fw/MappedRecordRing.hpp>
#include <pubsub_itc_fw/PreconditionAssertion.hpp>
#include <pubsub_itc_fw/PubSubItcException.hpp>

namespace pubsub_itc_fw::tests {

namespace {

constexpr size_t capacity = 1024;
constexpr uint32_t record_format = 7;

// Where the ring's header keeps how far records are written, and how far writing was about to reach, so that a test can
// leave the file as a process dying part way through a record leaves it. The records begin after the header's page.
constexpr std::streamoff offset_written_through = 24;
constexpr std::streamoff offset_writing_through = 32;
constexpr std::streamoff records_begin = 4096;

std::vector<uint8_t> pattern(uint8_t seed, size_t size) {
    std::vector<uint8_t> bytes(size);
    for (size_t i = 0; i < size; ++i) {
        bytes[i] = static_cast<uint8_t>(seed + i);
    }
    return bytes;
}

} // namespaces

class MappedRecordRingTest : public ::testing::Test {
  protected:
    void SetUp() override {
        // Under the working directory, so that two builds on one machine do not contend, and on a real filesystem, which
        // is what the ring is read back from.
        std::string tmpl = "mapped_record_ring_test_XXXXXX";
        ASSERT_NE(::mkdtemp(tmpl.data()), nullptr);
        dir_ = tmpl;
        path_ = dir_ + "/ring.bin";
    }

    void TearDown() override {
        std::error_code ec;
        std::filesystem::remove_all(dir_, ec);
    }

    // Writes a record of @p size bytes made from @p seed, under @p key.
    static void write(MappedRecordRing& ring, int64_t key, uint8_t seed, size_t size) {
        const std::vector<uint8_t> bytes = pattern(seed, size);
        ASSERT_TRUE(ring.append(key, bytes.data(), bytes.size(), nullptr, 0));
    }

    [[nodiscard]] uint64_t read_header_value(std::streamoff offset) const {
        std::ifstream file(path_, std::ios::binary);
        file.seekg(offset);
        uint64_t value = 0;
        file.read(reinterpret_cast<char*>(&value), sizeof(value));
        return value;
    }

    void write_file_bytes(std::streamoff offset, const void* bytes, size_t size) const {
        std::fstream file(path_, std::ios::binary | std::ios::in | std::ios::out);
        file.seekp(offset);
        file.write(static_cast<const char*>(bytes), static_cast<std::streamsize>(size));
    }

    std::string dir_;
    std::string path_;
};

TEST_F(MappedRecordRingTest, OpenCreatesAnEmptyRingAndSaysSo) {
    MappedRecordRing ring;
    EXPECT_FALSE(ring.open(path_, capacity, record_format));
    EXPECT_TRUE(ring.is_open());
    EXPECT_TRUE(ring.held_records().empty());
    EXPECT_FALSE(ring.has_written_over());
    EXPECT_EQ(ring.largest_record_bytes(), capacity / 4 - MappedRecordRing::record_overhead_bytes);
}

TEST_F(MappedRecordRingTest, RecordsSurviveTheRingBeingClosedAndOpenedAgainOldestFirst) {
    {
        MappedRecordRing ring;
        ASSERT_FALSE(ring.open(path_, capacity, record_format));
        write(ring, 11, 1, 5);
        write(ring, 12, 2, 40);
        write(ring, 12, 3, 1);
    }
    MappedRecordRing ring;
    EXPECT_TRUE(ring.open(path_, capacity, record_format));
    const std::vector<MappedRecordRing::HeldRecord> held = ring.held_records();
    ASSERT_EQ(held.size(), 3U);
    EXPECT_EQ(held[0].key, 11);
    EXPECT_EQ(std::vector<uint8_t>(held[0].bytes, held[0].bytes + held[0].size), pattern(1, 5));
    EXPECT_EQ(held[1].key, 12);
    EXPECT_EQ(std::vector<uint8_t>(held[1].bytes, held[1].bytes + held[1].size), pattern(2, 40));
    EXPECT_EQ(held[2].key, 12);
    EXPECT_EQ(std::vector<uint8_t>(held[2].bytes, held[2].bytes + held[2].size), pattern(3, 1));
}

TEST_F(MappedRecordRingTest, ARecordOfTwoPartsIsHeldAsTheFirstFollowedByTheSecond) {
    MappedRecordRing ring;
    ASSERT_FALSE(ring.open(path_, capacity, record_format));
    const std::vector<uint8_t> first = pattern(10, 8);
    const std::vector<uint8_t> second = pattern(100, 13);
    ASSERT_TRUE(ring.append(5, first.data(), first.size(), second.data(), second.size()));
    const std::vector<MappedRecordRing::HeldRecord> held = ring.held_records();
    ASSERT_EQ(held.size(), 1U);
    std::vector<uint8_t> expected = first;
    expected.insert(expected.end(), second.begin(), second.end());
    EXPECT_EQ(std::vector<uint8_t>(held[0].bytes, held[0].bytes + held[0].size), expected);
}

TEST_F(MappedRecordRingTest, ARecordLargerThanTheLargestIsRefusedAndNothingIsWritten) {
    MappedRecordRing ring;
    ASSERT_FALSE(ring.open(path_, capacity, record_format));
    const std::vector<uint8_t> bytes = pattern(1, ring.largest_record_bytes() + 1);
    EXPECT_FALSE(ring.append(1, bytes.data(), bytes.size(), nullptr, 0));
    EXPECT_TRUE(ring.held_records().empty());
    const std::vector<uint8_t> largest = pattern(1, ring.largest_record_bytes());
    EXPECT_TRUE(ring.append(1, largest.data(), largest.size(), nullptr, 0));
    EXPECT_EQ(ring.held_records().size(), 1U);
}

// Records of many sizes, written round the ring many times: what it holds is always the newest records written, in the
// order they were written, with nothing missing between them, and at least as many bytes as a quarter of the ring.
TEST_F(MappedRecordRingTest, AFullRingHoldsTheNewestRecordsInOrderWithNoneMissingBetweenThem) {
    MappedRecordRing ring;
    ASSERT_FALSE(ring.open(path_, capacity, record_format));
    for (int64_t key = 1; key <= 500; ++key) {
        write(ring, key, static_cast<uint8_t>(key), static_cast<size_t>((key * 37) % 200));
        const std::vector<MappedRecordRing::HeldRecord> held = ring.held_records();
        ASSERT_FALSE(held.empty());
        EXPECT_EQ(held.back().key, key);
        size_t bytes_held = 0;
        for (size_t i = 0; i < held.size(); ++i) {
            EXPECT_EQ(held[i].key, key - static_cast<int64_t>(held.size() - 1 - i));
            EXPECT_EQ(std::vector<uint8_t>(held[i].bytes, held[i].bytes + held[i].size),
                      pattern(static_cast<uint8_t>(held[i].key), static_cast<size_t>((held[i].key * 37) % 200)));
            bytes_held += held[i].size + MappedRecordRing::record_overhead_bytes;
        }
        if (ring.has_written_over()) {
            EXPECT_GE(bytes_held, capacity / 4);
        }
    }
    EXPECT_TRUE(ring.has_written_over());
}

TEST_F(MappedRecordRingTest, ARingIsRefusedWithAnotherCapacityOrFormatAndLeftAsItWas) {
    {
        MappedRecordRing ring;
        ASSERT_FALSE(ring.open(path_, capacity, record_format));
        write(ring, 1, 1, 10);
    }
    const auto size_before = std::filesystem::file_size(path_);
    {
        MappedRecordRing ring;
        EXPECT_THROW(static_cast<void>(ring.open(path_, capacity * 2, record_format)), PubSubItcException);
    }
    {
        MappedRecordRing ring;
        EXPECT_THROW(static_cast<void>(ring.open(path_, capacity, record_format + 1)), PubSubItcException);
    }
    EXPECT_EQ(std::filesystem::file_size(path_), size_before);
    MappedRecordRing ring;
    EXPECT_TRUE(ring.open(path_, capacity, record_format));
    EXPECT_EQ(ring.held_records().size(), 1U);
}

TEST_F(MappedRecordRingTest, AFileThatIsNotARingIsRefused) {
    {
        std::ofstream file(path_, std::ios::binary);
        const std::vector<uint8_t> junk = pattern(3, 8192);
        file.write(reinterpret_cast<const char*>(junk.data()), static_cast<std::streamsize>(junk.size()));
    }
    MappedRecordRing ring;
    EXPECT_THROW(static_cast<void>(ring.open(path_, capacity, record_format)), PubSubItcException);
}

TEST_F(MappedRecordRingTest, ACapacityThatIsNotAWholeNumberOfRecordsIsRefused) {
    MappedRecordRing ring;
    EXPECT_THROW(static_cast<void>(ring.open(path_, capacity + 1, record_format)), PreconditionAssertion);
    EXPECT_THROW(static_cast<void>(ring.open(path_, 0, record_format)), PreconditionAssertion);
}

TEST_F(MappedRecordRingTest, OwnerValuesSurviveTheRingBeingOpenedAgain) {
    {
        MappedRecordRing ring;
        ASSERT_FALSE(ring.open(path_, capacity, record_format));
        EXPECT_EQ(ring.owner_value(0), 0);
        ring.set_owner_value(0, 4321);
        ring.set_owner_value(3, -5);
        EXPECT_THROW(ring.set_owner_value(MappedRecordRing::owner_value_count, 1), PreconditionAssertion);
        EXPECT_THROW(static_cast<void>(ring.owner_value(MappedRecordRing::owner_value_count)), PreconditionAssertion);
    }
    MappedRecordRing ring;
    ASSERT_TRUE(ring.open(path_, capacity, record_format));
    EXPECT_EQ(ring.owner_value(0), 4321);
    EXPECT_EQ(ring.owner_value(3), -5);
}

// A process that dies part way through a record has said how far it was about to write, and written some of it. That
// record is not held, and neither is any older record the unfinished writing may have reached, even one whose own header
// and length were left as they were. Records of 96 bytes take 128 with what the ring adds, so eight fill the ring
// exactly and the record each byte belongs to is known.
TEST_F(MappedRecordRingTest, ARecordLeftUnfinishedByADeathIsNotHeldNorAnyRecordItMayHaveWrittenOver) {
    constexpr size_t record_bytes = 96;
    constexpr uint64_t record_total = 128;
    {
        MappedRecordRing ring;
        ASSERT_FALSE(ring.open(path_, capacity, record_format));
        for (int64_t key = 1; key <= 20; ++key) {
            write(ring, key, static_cast<uint8_t>(key), record_bytes);
        }
        const std::vector<MappedRecordRing::HeldRecord> held = ring.held_records();
        ASSERT_EQ(held.size(), capacity / record_total);
        EXPECT_EQ(held.front().key, 13);
    }
    const uint64_t written_through = read_header_value(offset_written_through);
    ASSERT_EQ(written_through, 20 * record_total);
    ASSERT_EQ(read_header_value(offset_writing_through), written_through);

    // The next record was to be as large as two of these, and to begin where the oldest held one, key 13, lies. The
    // process said how far it would write, and died having written over the contents of keys 13 and 14, but not their
    // headers or the lengths after them.
    const uint64_t reach = written_through + 2 * record_total;
    write_file_bytes(offset_writing_through, &reach, sizeof(reach));
    const std::vector<uint8_t> scribble(record_bytes, 0xAB);
    for (uint64_t record = 0; record < 2; ++record) {
        write_file_bytes(records_begin + static_cast<std::streamoff>((written_through + record * record_total) % capacity) + 24, scribble.data(),
                         scribble.size());
    }

    MappedRecordRing ring;
    ASSERT_TRUE(ring.open(path_, capacity, record_format));
    const std::vector<MappedRecordRing::HeldRecord> held = ring.held_records();
    ASSERT_EQ(held.size(), capacity / record_total - 2);
    EXPECT_EQ(held.front().key, 15);
    EXPECT_EQ(held.back().key, 20);
    for (const MappedRecordRing::HeldRecord& record : held) {
        EXPECT_EQ(std::vector<uint8_t>(record.bytes, record.bytes + record.size), pattern(static_cast<uint8_t>(record.key), record_bytes))
            << "record " << record.key << " is held but was damaged";
    }

    // A record written after it, smaller than the unfinished one was to be, reaches less far, and what the unfinished one
    // may have damaged, key 14 among it, is still not trusted.
    write(ring, 21, 21, 10);
    const std::vector<MappedRecordRing::HeldRecord> after = ring.held_records();
    ASSERT_FALSE(after.empty());
    EXPECT_EQ(after.back().key, 21);
    EXPECT_EQ(after.front().key, 15);
}

} // namespaces

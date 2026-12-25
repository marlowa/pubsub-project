// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <ios>
#include <iterator>
#include <string>
#include <thread>
#include <vector>

#include <fcntl.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#include <fmt/format.h>
#include <gtest/gtest.h>

#include <pubsub_itc_fw/PreconditionAssertion.hpp>
#include <pubsub_itc_fw/PubSubItcException.hpp>
#include <pubsub_itc_fw/WalPosition.hpp>
#include <pubsub_itc_fw/WalReader.hpp>
#include <pubsub_itc_fw/WalWriter.hpp>

#include <pubsub_itc_fw/tests_common/ScratchDirectory.hpp>
#include <pubsub_itc_fw/tests_common/ThreadSanitizerBuild.hpp>
namespace pubsub_itc_fw::tests {

namespace {

// Large segment used for most tests (no rollover).
constexpr size_t segment_size = 4096;

// Small segment for rollover tests.
// Each entry with a 4-byte payload is 24 (header) + 4 (payload) + 4 (CRC) = 32 bytes.
// With small_segment_size=128, exactly 4 entries fit per segment before the next roll.
constexpr size_t small_segment_size = 128;

struct Captured {
    int64_t id;
    std::vector<uint8_t> data;
};

WalReader::EntryCallback capture(std::vector<Captured>& out) {
    return [&out](int64_t id, const void* payload, size_t size) {
        const auto* p = static_cast<const uint8_t*>(payload);
        out.push_back({id, {p, p + size}});
    };
}

} // namespaces

class WalTest : public ::testing::Test {
  protected:
    void SetUp() override {
        dir_ = pubsub_itc_fw::tests_common::make_scratch_directory("wal_test");
    }

    void TearDown() override {
        pubsub_itc_fw::tests_common::remove_scratch_directory(dir_);
    }

    std::string dir_;
};

// WalWriter: construction and basic state

TEST_F(WalTest, NotOpenByDefault) {
    const WalWriter w;
    EXPECT_FALSE(w.is_open());
}

TEST_F(WalTest, IsOpenAfterOpen) {
    WalWriter w;
    w.open(dir_, segment_size, {0, 0});
    EXPECT_TRUE(w.is_open());
}

TEST_F(WalTest, OpenCreatesSegmentZeroFile) {
    WalWriter w;
    w.open(dir_, segment_size, {0, 0});
    EXPECT_TRUE(std::filesystem::exists(dir_ + "/wal_000000.log"));
}

TEST_F(WalTest, OpenSegmentFileHasCorrectSize) {
    WalWriter w;
    w.open(dir_, segment_size, {0, 0});
    EXPECT_EQ(std::filesystem::file_size(dir_ + "/wal_000000.log"), segment_size);
}

TEST_F(WalTest, ANewSegmentHasItsBlocksAlreadyAllocated) {
    // The property this exists to keep. A segment created with ftruncate alone is SPARSE: the
    // size is set and no block is allocated, so every page gets its block on first write --
    // inside a page fault, on whichever thread happens to be appending. Allocating changes
    // filesystem metadata, metadata changes need the journal, and waiting for a journal
    // transaction is uninterruptible: measured on the sequencer, which appends every order the
    // venue takes, those waits reached 557 ms. See docs/bug_list.md BUG-0070.
    //
    // st_blocks counts the 512-byte units actually allocated, so a sparse file reports far
    // fewer than its size implies and a written one reports at least as many. That is the
    // difference being asserted, and it is what a return to ftruncate would break.
    WalWriter w;
    w.open(dir_, segment_size, {0, 0});

    struct stat info {};
    ASSERT_EQ(::stat((dir_ + "/wal_000000.log").c_str(), &info), 0);
    const auto needed = static_cast<blkcnt_t>(segment_size / 512);
    EXPECT_GE(info.st_blocks, needed) << "the segment is sparse: " << info.st_blocks << " blocks allocated of " << needed
                                      << " the file claims. Appending to it will allocate on the writing thread.";
}

TEST_F(WalTest, SegmentSizeTooSmallThrows) {
    WalWriter w;
    EXPECT_THROW(w.open(dir_, 10, {0, 0}), pubsub_itc_fw::PreconditionAssertion);
}

TEST_F(WalTest, CurrentPositionZeroAfterFreshOpen) {
    WalWriter w;
    w.open(dir_, segment_size, {0, 0});
    const WalPosition position = w.current_position();
    EXPECT_EQ(position.segment, 0U);
    EXPECT_EQ(position.offset, 0U);
}

TEST_F(WalTest, AppendAdvancesOffset) {
    WalWriter w;
    w.open(dir_, segment_size, {0, 0});
    const uint32_t payload = 0xDEADBEEFU;
    w.append(1, &payload, sizeof(payload));
    EXPECT_GT(w.current_position().offset, 0U);
}

TEST_F(WalTest, TwoAppendsAdvanceOffsetFurther) {
    WalWriter w;
    w.open(dir_, segment_size, {0, 0});
    const uint32_t payload = 1U;
    w.append(1, &payload, sizeof(payload));
    const size_t after_one = w.current_position().offset;
    w.append(2, &payload, sizeof(payload));
    EXPECT_GT(w.current_position().offset, after_one);
}

TEST_F(WalTest, OversizedPayloadThrows) {
    WalWriter w;
    w.open(dir_, segment_size, {0, 0});
    std::vector<uint8_t> big(segment_size + 1, 0xFFU);
    EXPECT_THROW(w.append(1, big.data(), big.size()), pubsub_itc_fw::PreconditionAssertion);
}

TEST_F(WalTest, AnOversizedRecordGivenInTwoPiecesThrows) {
    WalWriter w;
    w.open(dir_, segment_size, {0, 0});
    const std::vector<uint8_t> first(segment_size / 2, 0x11U);
    const std::vector<uint8_t> second(segment_size / 2 + 1, 0x22U);
    EXPECT_THROW(w.append(1, first.data(), first.size(), second.data(), second.size()), pubsub_itc_fw::PreconditionAssertion);
}

// Wal::append gives the writer its own small header and the caller's bytes as two pieces. What reaches the disk must be
// exactly what the one-piece form writes for the same bytes joined, because every reader of the WAL expects that.
TEST_F(WalTest, ARecordGivenInTwoPiecesIsWrittenAsTheSameBytesAsWhenGivenInOne) {
    const std::string one_piece_directory = dir_ + "/one_piece";
    const std::string two_piece_directory = dir_ + "/two_piece";
    std::filesystem::create_directories(one_piece_directory);
    std::filesystem::create_directories(two_piece_directory);

    std::vector<uint8_t> first(14);
    std::vector<uint8_t> second(900);
    for (size_t index = 0; index < first.size(); ++index) {
        first[index] = static_cast<uint8_t>(0xA0U + index);
    }
    for (size_t index = 0; index < second.size(); ++index) {
        second[index] = static_cast<uint8_t>(index * 7U);
    }
    std::vector<uint8_t> joined = first;
    joined.insert(joined.end(), second.begin(), second.end());
    const uint32_t following = 0xCAFEBABEU;
    {
        WalWriter one_piece_writer;
        one_piece_writer.open(one_piece_directory, segment_size, {0, 0});
        one_piece_writer.append(7, joined.data(), joined.size());
        one_piece_writer.append(8, &following, sizeof(following));

        WalWriter two_piece_writer;
        two_piece_writer.open(two_piece_directory, segment_size, {0, 0});
        two_piece_writer.append(7, first.data(), first.size(), second.data(), second.size());
        two_piece_writer.append(8, &following, sizeof(following));
        EXPECT_EQ(two_piece_writer.current_position().offset, one_piece_writer.current_position().offset);
    }

    const auto read_file = [](const std::string& path) {
        std::ifstream file(path, std::ios::binary);
        return std::vector<char>((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
    };
    const std::vector<char> one_piece_bytes = read_file(one_piece_directory + "/wal_000000.log");
    const std::vector<char> two_piece_bytes = read_file(two_piece_directory + "/wal_000000.log");
    ASSERT_EQ(one_piece_bytes.size(), segment_size);
    EXPECT_TRUE(two_piece_bytes == one_piece_bytes) << "the segment written from two pieces differs from the one written from the same bytes joined";

    // And the reader, which checks each record's checksum, accepts both records written from two pieces.
    std::vector<Captured> entries;
    static_cast<void>(WalReader::replay(two_piece_directory, {0, 0}, capture(entries)));
    ASSERT_EQ(entries.size(), 2U);
    EXPECT_EQ(entries[0].id, 7);
    EXPECT_EQ(entries[0].data, joined);
    EXPECT_EQ(entries[1].id, 8);
}

// WalReader: empty / missing directory

TEST_F(WalTest, ReplayMissingDirectoryReturnsFrom) {
    const WalPosition from{0, 0};
    const WalPosition end = WalReader::replay(pubsub_itc_fw::tests_common::scratch_path_that_does_not_exist("wal_dir"), from, nullptr);
    EXPECT_EQ(end.segment, from.segment);
    EXPECT_EQ(end.offset, from.offset);
}

TEST_F(WalTest, ReplayEmptyDirectoryReturnsFrom) {
    const WalPosition from{0, 0};
    const WalPosition end = WalReader::replay(dir_, from, nullptr);
    EXPECT_EQ(end.segment, from.segment);
    EXPECT_EQ(end.offset, from.offset);
}

TEST_F(WalTest, ReplayNullCallbackDoesNotCrash) {
    WalWriter w;
    w.open(dir_, segment_size, {0, 0});
    const uint32_t payload = 42U;
    w.append(1, &payload, sizeof(payload));
    WalPosition end{};
    EXPECT_NO_THROW(end = WalReader::replay(dir_, {0, 0}, nullptr));
    EXPECT_GT(end.offset, 0U);
}

// Round-trip: write then replay

TEST_F(WalTest, SingleRecordRoundTrip) {
    const uint32_t val = 0xCAFEBABEU;
    {
        WalWriter w;
        w.open(dir_, segment_size, {0, 0});
        w.append(99, &val, sizeof(val));
    }
    std::vector<Captured> entries;
    const WalPosition end = WalReader::replay(dir_, {0, 0}, capture(entries));
    ASSERT_EQ(entries.size(), 1U);
    EXPECT_EQ(entries[0].id, 99);
    ASSERT_EQ(entries[0].data.size(), sizeof(val));
    EXPECT_EQ(std::memcmp(entries[0].data.data(), &val, sizeof(val)), 0);
    EXPECT_GT(end.offset, 0U);
}

TEST_F(WalTest, MultipleRecordsReplayedInOrder) {
    constexpr int N = 10;
    {
        WalWriter w;
        w.open(dir_, segment_size, {0, 0});
        for (int i = 0; i < N; ++i) {
            const auto v = static_cast<uint32_t>(i * 100);
            w.append(static_cast<int64_t>(i), &v, sizeof(v));
        }
    }
    std::vector<Captured> entries;
    const WalPosition end = WalReader::replay(dir_, {0, 0}, capture(entries));
    ASSERT_EQ(entries.size(), static_cast<size_t>(N));
    for (int i = 0; i < N; ++i) {
        EXPECT_EQ(entries[i].id, i);
        uint32_t v{};
        std::memcpy(&v, entries[i].data.data(), sizeof(v));
        EXPECT_EQ(v, static_cast<uint32_t>(i * 100));
    }
    EXPECT_EQ(end.segment, 0U);
    EXPECT_GT(end.offset, 0U);
}

TEST_F(WalTest, VariablePayloadSizesRoundTrip) {
    std::vector<std::vector<uint8_t>> payloads = {
        {0x01},
        {0x02, 0x03},
        {0x04, 0x05, 0x06, 0x07, 0x08},
        {0x09, 0x0A, 0x0B},
    };
    {
        WalWriter w;
        w.open(dir_, segment_size, {0, 0});
        for (int i = 0; i < static_cast<int>(payloads.size()); ++i) {
            w.append(static_cast<int64_t>(i), payloads[i].data(), payloads[i].size());
        }
    }
    std::vector<Captured> entries;
    const WalPosition end = WalReader::replay(dir_, {0, 0}, capture(entries));
    ASSERT_EQ(entries.size(), payloads.size());
    for (size_t i = 0; i < payloads.size(); ++i) {
        EXPECT_EQ(entries[i].data, payloads[i]);
    }
    EXPECT_GT(end.offset, 0U);
}

TEST_F(WalTest, ReplayReturnsEndPositionMatchingWriter) {
    WalWriter w;
    w.open(dir_, segment_size, {0, 0});
    const uint32_t payload = 1U;
    w.append(1, &payload, sizeof(payload));
    w.append(2, &payload, sizeof(payload));
    const WalPosition writer_position = w.current_position();

    const WalPosition replay_end = WalReader::replay(dir_, {0, 0}, nullptr);
    EXPECT_EQ(replay_end.segment, writer_position.segment);
    EXPECT_EQ(replay_end.offset, writer_position.offset);
}

TEST_F(WalTest, ResumeWritingFromReplayPosition) {
    // Write records 1-3, close writer, open a new writer at the replay end,
    // write records 4-5. Full replay from {0,0} should yield all 5.
    {
        WalWriter w;
        w.open(dir_, segment_size, {0, 0});
        for (int i = 1; i <= 3; ++i) {
            const auto v = static_cast<uint32_t>(i);
            w.append(i, &v, sizeof(v));
        }
    }
    const WalPosition mid = WalReader::replay(dir_, {0, 0}, nullptr);
    {
        WalWriter w;
        w.open(dir_, segment_size, mid);
        for (int i = 4; i <= 5; ++i) {
            const auto v = static_cast<uint32_t>(i);
            w.append(i, &v, sizeof(v));
        }
    }
    std::vector<Captured> entries;
    const WalPosition final_end = WalReader::replay(dir_, {0, 0}, capture(entries));
    ASSERT_EQ(entries.size(), 5U);
    for (int i = 0; i < 5; ++i) {
        EXPECT_EQ(entries[i].id, i + 1);
    }
    EXPECT_GT(final_end.offset, mid.offset);
}

// Segment rollover

TEST_F(WalTest, SegmentRolloverCreatesSecondFile) {
    // small_segment_size=128 holds exactly 4 entries of 32 bytes each.
    // Writing a 5th entry forces creation of wal_000001.log.
    WalWriter w;
    w.open(dir_, small_segment_size, {0, 0});
    const uint32_t v = 0U;
    for (int i = 0; i < 5; ++i) {
        w.append(i, &v, sizeof(v));
    }
    EXPECT_TRUE(std::filesystem::exists(dir_ + "/wal_000001.log"));
}

TEST_F(WalTest, SegmentRolloverAllRecordsReplayed) {
    // Write 6 records across 2 segments; verify all 6 survive replay.
    constexpr int N = 6;
    {
        WalWriter w;
        w.open(dir_, small_segment_size, {0, 0});
        for (int i = 1; i <= N; ++i) {
            const auto v = static_cast<uint32_t>(i);
            w.append(i, &v, sizeof(v));
        }
    }
    std::vector<Captured> entries;
    const WalPosition end = WalReader::replay(dir_, {0, 0}, capture(entries));
    ASSERT_EQ(entries.size(), static_cast<size_t>(N));
    for (int i = 0; i < N; ++i) {
        EXPECT_EQ(entries[i].id, i + 1);
    }
    EXPECT_EQ(end.segment, 1U);
}

TEST_F(WalTest, SegmentRolloverWriterPositionIsOnSecondSegment) {
    WalWriter w;
    w.open(dir_, small_segment_size, {0, 0});
    const uint32_t v = 0U;
    for (int i = 0; i < 5; ++i) {
        w.append(i, &v, sizeof(v));
    }
    EXPECT_EQ(w.current_position().segment, 1U);
}

// Replay from a non-zero anchor

TEST_F(WalTest, ReplayFromAnchorSkipsEarlierRecords) {
    // Write 5 records, snapshot the position after record 3, replay from there.
    WalPosition anchor{};
    {
        WalWriter w;
        w.open(dir_, segment_size, {0, 0});
        for (int i = 1; i <= 5; ++i) {
            const auto v = static_cast<uint32_t>(i);
            w.append(i, &v, sizeof(v));
            if (i == 3) {
                anchor = w.current_position();
            }
        }
    }
    std::vector<Captured> entries;
    const WalPosition end = WalReader::replay(dir_, anchor, capture(entries));
    ASSERT_EQ(entries.size(), 2U);
    EXPECT_EQ(entries[0].id, 4);
    EXPECT_EQ(entries[1].id, 5);
    EXPECT_GT(end.offset, anchor.offset);
}

TEST_F(WalTest, ReplayFromEndPositionYieldsNoEntries) {
    WalWriter w;
    w.open(dir_, segment_size, {0, 0});
    const uint32_t v = 1U;
    w.append(1, &v, sizeof(v));
    const WalPosition end = w.current_position();

    std::vector<Captured> entries;
    const WalPosition end2 = WalReader::replay(dir_, end, capture(entries));
    EXPECT_EQ(entries.size(), 0U);
    EXPECT_EQ(end2.segment, end.segment);
    EXPECT_EQ(end2.offset, end.offset);
}

// CRC corruption

TEST_F(WalTest, CrcCorruptionStopsReplay) {
    // Write records 1 and 2. Corrupt a payload byte in record 2.
    // Replay should return only record 1, with end == position after record 1.
    WalPosition position_after_first{};
    {
        WalWriter w;
        w.open(dir_, segment_size, {0, 0});
        const uint32_t v1 = 0xAAAAAAAAU;
        w.append(1, &v1, sizeof(v1));
        position_after_first = w.current_position();
        const uint32_t v2 = 0xBBBBBBBBU;
        w.append(2, &v2, sizeof(v2));
    }

    // Record 2 starts at position_after_first.offset. Its payload begins 24 bytes in
    // (after the WalEntryHeader). Flip the first payload byte.
    const std::string seg0 = dir_ + "/wal_000000.log";
    const int fd = ::open(seg0.c_str(), O_RDWR);
    ASSERT_GE(fd, 0);
    const off_t corrupt_at = static_cast<off_t>(position_after_first.offset) + 24;
    uint8_t flipped = 0xFFU;
    ASSERT_EQ(::pwrite(fd, &flipped, 1, corrupt_at), 1);
    ::close(fd);

    std::vector<Captured> entries;
    const WalPosition end = WalReader::replay(dir_, {0, 0}, capture(entries));
    ASSERT_EQ(entries.size(), 1U);
    EXPECT_EQ(entries[0].id, 1);
    EXPECT_EQ(end.segment, position_after_first.segment);
    EXPECT_EQ(end.offset, position_after_first.offset);
}

// Determinism

TEST_F(WalTest, ReplayIsDeterministic) {
    {
        WalWriter w;
        w.open(dir_, segment_size, {0, 0});
        for (int i = 1; i <= 5; ++i) {
            const auto v = static_cast<uint32_t>(i);
            w.append(i, &v, sizeof(v));
        }
    }
    std::vector<Captured> first;
    std::vector<Captured> second;
    const WalPosition end1 = WalReader::replay(dir_, {0, 0}, capture(first));
    const WalPosition end2 = WalReader::replay(dir_, {0, 0}, capture(second));
    ASSERT_EQ(first.size(), second.size());
    for (size_t i = 0; i < first.size(); ++i) {
        EXPECT_EQ(first[i].id, second[i].id);
        EXPECT_EQ(first[i].data, second[i].data);
    }
    EXPECT_EQ(end1.segment, end2.segment);
    EXPECT_EQ(end1.offset, end2.offset);
}

// Preparing the next segment ahead of the writer (BUG-0070).
//
// Filling a segment removes the per-page cost of a sparse file, but if the writer does the
// filling at roll-over it pays the whole segment's allocation in one go, on the order path. A
// twenty-minute run showed that exactly: 673 appends over 1 ms against 684 rotations, one slow
// append per roll. These cases are about the fill happening on the helper instead, and about
// the writer being correct whether or not it does.

TEST_F(WalTest, TheSegmentAfterTheCurrentOneIsReadyBeforeItIsNeeded) {
    WalWriter w;
    w.open(dir_, small_segment_size, {0, 0});

    ASSERT_TRUE(w.wait_until_prepared(std::chrono::seconds{5})) << "the helper never prepared a segment";

    // Ready means created, filled and mapped -- so it is on disk with its blocks allocated
    // before a single append has gone anywhere near it.
    struct stat info {};
    ASSERT_EQ(::stat((dir_ + "/wal_000001.log").c_str(), &info), 0) << "segment 1 was not created ahead of time";
    EXPECT_EQ(static_cast<size_t>(info.st_size), small_segment_size);
    EXPECT_GE(info.st_blocks, static_cast<blkcnt_t>(small_segment_size / 512))
        << "segment 1 was prepared but left sparse, so the writer will still allocate on the order path";
}

namespace {

// Minor page faults taken so far by the calling thread: a fault the kernel served without reading from the disk, which for
// a mapped WAL segment is the first write to one of its pages.
int64_t minor_faults_of_this_thread() {
    rusage usage{};
    ::getrusage(RUSAGE_THREAD, &usage);
    return static_cast<int64_t>(usage.ru_minflt);
}

} // namespaces

TEST_F(WalTest, AppendingTakesNoPageFaultsBecauseEveryPageOfANewSegmentIsMadeWritableBeforehand) {
    // The first write to a page of a mapped file faults, and ext4 handles the fault by writing the file's modification
    // time to its journal, where the writing thread can wait for a commit under way. Each new segment has every page
    // written once by the thread that makes it, so the appending thread should take next to no faults however much it
    // writes. Without that, it takes one for each page: 512 for the two 1 MiB segments written here.
    constexpr size_t megabyte_segment = 1U << 20;
    WalWriter w;
    w.open(dir_, megabyte_segment, {0, 0});
    ASSERT_TRUE(w.wait_until_prepared(std::chrono::seconds{5})) << "the helper did not make its segments ready";

    const std::vector<uint8_t> payload(1000, 0x5AU);
    const int64_t faults_before = minor_faults_of_this_thread();
    int64_t record_id = 0;
    while (w.current_position().segment < 2) {
        w.append(++record_id, payload.data(), payload.size());
    }
    const int64_t faults_taken = minor_faults_of_this_thread() - faults_before;

    const auto pages_written = static_cast<int64_t>(2 * megabyte_segment / static_cast<size_t>(::sysconf(_SC_PAGESIZE)));
    // ThreadSanitizer keeps records of its own about the program's memory, and the appending thread takes page faults on
    // those whether or not the WAL's pages were made writable beforehand. Under it, writing these 512 pages has measured
    // about 1,200 to 1,250 faults with the pages made writable beforehand, and about 2,730 to 2,790 with that turned off.
    // A limit of 4 faults a page lies well between the two, so the test still fails if the pages stop being made
    // writable beforehand.
    const int64_t faults_allowed = pubsub_itc_fw::tests_common::built_with_thread_sanitizer ? pages_written * 4 : pages_written / 16;
    EXPECT_LT(faults_taken, faults_allowed) << "the appending thread took " << faults_taken << " page faults writing " << pages_written
                                            << " pages, so its first write to each page was not made beforehand";
}

TEST_F(WalTest, RollingOverAdoptsThePreparedSegmentRatherThanMakingOne) {
    WalWriter w;
    w.open(dir_, small_segment_size, {0, 0});
    ASSERT_TRUE(w.wait_until_prepared(std::chrono::seconds{5}));

    // Only the first segment should ever be made by the writer: nothing can prepare that one.
    EXPECT_EQ(w.segments_filled_inline(), 1U);

    const std::vector<uint8_t> payload(16, 0xABU);
    while (w.current_position().segment == 0) {
        w.append(1, payload.data(), payload.size());
    }

    EXPECT_EQ(w.current_position().segment, 1U);
    EXPECT_EQ(w.segments_filled_inline(), 1U) << "the writer filled a segment itself, so preparation is not keeping pace";
}

TEST_F(WalTest, RecordsSurviveManyRollsWhilePreparationRunsAlongside) {
    // The case that does not care about timing. Whatever the two threads did between them, the
    // log either reads back exactly what was appended or it does not.
    constexpr int record_count = 5000;

    WalWriter w;
    w.open(dir_, small_segment_size, {0, 0});

    std::vector<uint8_t> payload(24, 0);
    for (int i = 0; i < record_count; ++i) {
        payload[0] = static_cast<uint8_t>(i & 0xFF);
        w.append(i, payload.data(), payload.size());
    }
    ASSERT_GT(w.current_position().segment, 10U) << "too few rolls to exercise the handoff";

    std::vector<int64_t> seen;
    const WalPosition replayed = WalReader::replay(dir_, {0, 0}, [&](int64_t id, const void*, size_t) { seen.push_back(id); });
    EXPECT_GT(replayed.segment, 0U);

    ASSERT_EQ(seen.size(), static_cast<size_t>(record_count));
    for (int i = 0; i < record_count; ++i) {
        ASSERT_EQ(seen[static_cast<size_t>(i)], i) << "records came back out of order at " << i;
    }
}

TEST_F(WalTest, WithPreparationOffTheWriterStillProducesAllocatedSegments) {
    // The fallback, which is what runs whenever the helper is not ready. It must be correct on
    // its own: slower at each roll, but never sparse.
    WalWriter w;
    w.disable_preparation();
    w.open(dir_, small_segment_size, {0, 0});

    const std::vector<uint8_t> payload(16, 0xCDU);
    while (w.current_position().segment < 3) {
        w.append(1, payload.data(), payload.size());
    }

    EXPECT_EQ(w.segments_filled_inline(), 4U) << "with preparation off the writer should have made every segment";

    for (int seg = 0; seg <= 3; ++seg) {
        const std::string path = fmt::format("{}/wal_{:06}.log", dir_, seg);
        struct stat info {};
        ASSERT_EQ(::stat(path.c_str(), &info), 0) << path;
        EXPECT_GE(info.st_blocks, static_cast<blkcnt_t>(small_segment_size / 512)) << path << " is sparse";
    }
}

TEST_F(WalTest, AnUnusedPreparedSegmentReadsAsEmptyAndIsResumedInto) {
    // Shutdown leaves the prepared segment on disk deliberately. Replay must not mistake a
    // filled-with-zeros segment for data, and the position it reports must be somewhere the
    // writer can carry on from.
    WalPosition end;
    {
        WalWriter w;
        w.open(dir_, small_segment_size, {0, 0});
        ASSERT_TRUE(w.wait_until_prepared(std::chrono::seconds{5}));
        const std::vector<uint8_t> payload(16, 0x5AU);
        w.append(7, payload.data(), payload.size());
    }

    ASSERT_TRUE(std::filesystem::exists(dir_ + "/wal_000001.log")) << "the prepared segment should be left for the next start";

    std::vector<int64_t> seen;
    end = WalReader::replay(dir_, {0, 0}, [&](int64_t id, const void*, size_t) { seen.push_back(id); });
    ASSERT_EQ(seen.size(), 1U) << "the zero-filled prepared segment was replayed as though it held records";
    EXPECT_EQ(seen[0], 7);

    // Resuming from where replay left off must work, and must find the records already there.
    WalWriter again;
    again.open(dir_, small_segment_size, end);
    const std::vector<uint8_t> more(16, 0x77U);
    again.append(8, more.data(), more.size());

    std::vector<int64_t> after;
    const WalPosition final_position = WalReader::replay(dir_, {0, 0}, [&](int64_t id, const void*, size_t) { after.push_back(id); });
    EXPECT_GT(final_position.offset, 0U);
    ASSERT_EQ(after.size(), 2U);
    EXPECT_EQ(after[0], 7);
    EXPECT_EQ(after[1], 8);
}

// BUG-0130: a segment left short under its final name, as a process that died while filling it would leave it under
// the writer that filled segments in place, was mapped in full on the next start, and an append past its end was killed
// by SIGBUS. Shown with this same setup on 2026-11-09, as a test that expected the writer to die and passed. Now open()
// completes the segment with zeros, keeps what it held, and says so.
TEST_F(WalTest, AShortSegmentFoundAtOpenIsCompletedAndAppendsPastItsOldEndSucceed) {
    constexpr size_t big_segment = 64 * 1024;
    {
        const int fd = ::open((dir_ + "/wal_000000.log").c_str(), O_RDWR | O_CREAT | O_EXCL, 0644);
        ASSERT_GE(fd, 0);
        std::vector<uint8_t> zeros(4096, 0);
        ASSERT_EQ(::write(fd, zeros.data(), zeros.size()), static_cast<ssize_t>(zeros.size()));
        ::close(fd);
    }
    std::vector<std::string> warnings;
    {
        WalWriter w;
        w.set_warning_sink([&warnings](const std::string& message) { warnings.push_back(message); });
        w.open(dir_, big_segment, {0, 0});
        const std::vector<uint8_t> payload(200, 0x11U);
        for (int i = 0; i < 100; ++i) {
            w.append(i, payload.data(), payload.size());
        }
    }
    struct stat info {};
    ASSERT_EQ(::stat((dir_ + "/wal_000000.log").c_str(), &info), 0);
    EXPECT_EQ(static_cast<size_t>(info.st_size), big_segment);
    ASSERT_EQ(warnings.size(), 1U);
    EXPECT_NE(warnings[0].find("shorter than the segment size"), std::string::npos) << warnings[0];
    std::vector<int64_t> seen;
    static_cast<void>(WalReader::replay(dir_, {0, 0}, [&](int64_t id, const void*, size_t) { seen.push_back(id); }));
    ASSERT_EQ(seen.size(), 100U);
    EXPECT_EQ(seen.back(), 99);
}

TEST_F(WalTest, AfterOpeningTheKeptNumberOfCompleteSegmentsAreReadyAhead) {
    WalWriter w;
    w.set_segments_kept_ready(4);
    w.open(dir_, small_segment_size, {0, 0});
    ASSERT_TRUE(w.wait_until_prepared(std::chrono::seconds{5})) << "the helper did not make four segments ready";
    for (int seg = 1; seg <= 4; ++seg) {
        struct stat info {};
        const std::string path = fmt::format("{}/wal_{:06}.log", dir_, seg);
        ASSERT_EQ(::stat(path.c_str(), &info), 0) << path;
        EXPECT_EQ(static_cast<size_t>(info.st_size), small_segment_size) << path;
        EXPECT_GE(info.st_blocks, static_cast<blkcnt_t>(small_segment_size / 512)) << path << " is sparse";
    }
    EXPECT_FALSE(std::filesystem::exists(fmt::format("{}/wal_{:06}.log", dir_, 5))) << "more than four were made ready";
}

TEST_F(WalTest, ManyRollsTakeReadySegmentsAndMakeNoneOnTheWritingThread) {
    WalWriter w;
    std::vector<std::string> warnings;
    w.set_warning_sink([&warnings](const std::string& message) { warnings.push_back(message); });
    w.open(dir_, small_segment_size, {0, 0});
    const std::vector<uint8_t> payload(16, 0xABU);
    for (int roll = 1; roll <= 20; ++roll) {
        ASSERT_TRUE(w.wait_until_prepared(std::chrono::seconds{5}));
        while (w.current_position().segment < static_cast<uint64_t>(roll)) {
            w.append(roll, payload.data(), payload.size());
        }
    }
    EXPECT_EQ(w.segments_filled_inline(), 1U) << "the writer made a segment itself";
    EXPECT_TRUE(warnings.empty()) << warnings.front();
}

// The writer never waits for the helper: with the helper made as slow as a stalled disk, each roll makes its segment on
// the writing thread at once, and says so.
TEST_F(WalTest, WhenTheHelperIsSlowTheWriterMakesTheSegmentItselfWithoutWaiting) {
    std::vector<std::string> warnings;
    size_t appended = 0;
    const auto before = std::chrono::steady_clock::now();
    {
        WalWriter w;
        w.set_segments_kept_ready(2);
        w.delay_helper_for_tests(std::chrono::milliseconds{3000});
        w.set_warning_sink([&warnings](const std::string& message) { warnings.push_back(message); });
        w.open(dir_, small_segment_size, {0, 0});
        const std::vector<uint8_t> payload(16, 0xCDU);
        while (w.current_position().segment < 5) {
            w.append(1, payload.data(), payload.size());
            ++appended;
        }
        EXPECT_LT(std::chrono::steady_clock::now() - before, std::chrono::milliseconds{1000}) << "the rolls waited for the helper";
        EXPECT_EQ(w.segments_filled_inline(), 6U);
        ASSERT_EQ(warnings.size(), 5U);
        EXPECT_NE(warnings[0].find("was made by the writing thread"), std::string::npos) << warnings[0];
    }
    std::vector<int64_t> seen;
    static_cast<void>(WalReader::replay(dir_, {0, 0}, [&](int64_t id, const void*, size_t) { seen.push_back(id); }));
    EXPECT_EQ(seen.size(), appended);
}

// The writer makes a segment while the helper is making the same one: whichever links its file first wins, the other
// opens that file, nothing is mapped while it is being filled, the records read back intact, no temporary file is left,
// and no descriptor leaks.
TEST_F(WalTest, WhenTheWriterAndTheHelperMakeTheSameSegmentRecordsAndDescriptorsAreIntact) {
    const auto open_descriptors = []() {
        size_t count = 0;
        for (const auto& entry : std::filesystem::directory_iterator("/proc/self/fd")) {
            (void)entry;
            ++count;
        }
        return count;
    };
    const size_t descriptors_before = open_descriptors();
    constexpr int record_count = 3000;
    {
        WalWriter w;
        w.set_segments_kept_ready(2);
        w.delay_helper_for_tests(std::chrono::milliseconds{1});
        w.open(dir_, small_segment_size, {0, 0});
        std::vector<uint8_t> payload(24, 0);
        for (int i = 0; i < record_count; ++i) {
            payload[0] = static_cast<uint8_t>(i & 0xFF);
            w.append(i, payload.data(), payload.size());
        }
        EXPECT_GT(w.segments_filled_inline(), 1U) << "the writer never had to make a segment itself, so the race was not exercised";
    }
    EXPECT_LE(open_descriptors(), descriptors_before) << "a segment's descriptor was not closed";
    std::vector<int64_t> seen;
    static_cast<void>(WalReader::replay(dir_, {0, 0}, [&](int64_t id, const void*, size_t) { seen.push_back(id); }));
    ASSERT_EQ(seen.size(), static_cast<size_t>(record_count));
    for (int i = 0; i < record_count; ++i) {
        ASSERT_EQ(seen[static_cast<size_t>(i)], i);
    }
    for (const auto& entry : std::filesystem::directory_iterator(dir_)) {
        const std::string name = entry.path().filename().string();
        EXPECT_NE(name.rfind("filling_", 0), 0U) << name << " was left behind";
    }
}

// A segment the helper makes ready after the writer has already made it itself fills a slot the helper needs again. The
// writer frees it at its next roll, so the helper carries on keeping segments ready. Made to happen here by delaying the
// helper: once it has chosen segment 1, and while it waits, the writer rolls to segment 3.
TEST_F(WalTest, ASegmentTheHelperMadeReadyAfterTheWriterPassedItIsFreedAndTheHelperCarriesOn) {
    WalWriter w;
    w.set_segments_kept_ready(2);
    w.delay_helper_for_tests(std::chrono::milliseconds{300});
    // What the writer says about segments it made itself, including why the helper failed if it did, for the messages
    // below.
    std::string warnings;
    w.set_warning_sink([&warnings](const std::string& warning) { warnings += warning + "\n"; });
    w.open(dir_, small_segment_size, {0, 0});
    const std::vector<uint8_t> payload(16, 0x42U);
    const auto roll_to = [&](uint64_t segment) {
        while (w.current_position().segment < segment) {
            w.append(1, payload.data(), payload.size());
        }
    };
    // The helper must have chosen segment 1 before the writer moves on; otherwise, if the writer reached segment 3 before
    // the helper thread first ran, the helper would start at segment 4 and the case this test is for would not arise.
    ASSERT_TRUE(w.wait_until_helper_chooses(1, std::chrono::seconds{30})) << "the helper never chose segment 1";
    roll_to(3);
    ASSERT_EQ(w.segments_filled_inline(), 4U) << "segments 0 to 3 should all have been made by the writer";
    // The helper publishes segment 1, which the writer has passed, then makes segment 4 ready, and then finds segment 1's
    // slot, which segment 5 needs, still full. The limit is long because making a segment allocates its blocks on disk,
    // which takes as long as the disk takes; the test waits for the helper rather than for a time.
    ASSERT_TRUE(w.wait_until_prepared_through(4, std::chrono::seconds{30})) << "the helper never made segment 4 ready; the writer said:\n" << warnings;
    EXPECT_FALSE(w.wait_until_prepared_through(5, std::chrono::milliseconds{500})) << "the helper made segment 5 ready while the slot it needs was still full";
    roll_to(4);
    EXPECT_EQ(w.segments_filled_inline(), 4U) << "segment 4 was not ready";
    // The roll to 4 freed segment 1's slot, so the helper can make segment 5 ready.
    ASSERT_TRUE(w.wait_until_prepared_through(5, std::chrono::seconds{30})) << "segment 5 was never made ready: the slot the helper needed was never freed";
    roll_to(5);
    EXPECT_EQ(w.segments_filled_inline(), 4U) << "segment 5 was not ready: the slot the helper needed was never freed";
}

TEST_F(WalTest, ATemporaryFileLeftByAFillCutShortIsDeletedAtOpen) {
    for (const char* name : {"/filling_wal_000001.helper", "/filling_wal_000002.writer"}) {
        const int fd = ::open((dir_ + name).c_str(), O_RDWR | O_CREAT, 0644);
        ASSERT_GE(fd, 0);
        ::close(fd);
    }
    WalWriter w;
    w.disable_preparation();
    w.open(dir_, small_segment_size, {0, 0});
    EXPECT_FALSE(std::filesystem::exists(dir_ + "/filling_wal_000001.helper"));
    EXPECT_FALSE(std::filesystem::exists(dir_ + "/filling_wal_000002.writer"));
}

TEST_F(WalTest, ClosingWithAPreparedSegmentOutstandingLeaksNoDescriptors) {
    const auto open_descriptors = []() {
        size_t count = 0;
        for (const auto& entry : std::filesystem::directory_iterator("/proc/self/fd")) {
            (void)entry;
            ++count;
        }
        return count;
    };

    const size_t before = open_descriptors();
    {
        WalWriter w;
        w.open(dir_, small_segment_size, {0, 0});
        ASSERT_TRUE(w.wait_until_prepared(std::chrono::seconds{5}));
    }
    EXPECT_LE(open_descriptors(), before) << "the prepared segment's descriptor or its eventfd was not closed";
}

} // namespaces

// Damage in the middle of the log is refused, not read past (BUG-0106).

namespace pubsub_itc_fw::tests {

namespace {

// Changes one byte of a segment file, as damage to the disk would.
void damage_byte(const std::string& path, off_t offset) {
    const int fd = ::open(path.c_str(), O_RDWR);
    ASSERT_GE(fd, 0);
    uint8_t byte = 0;
    ASSERT_EQ(::pread(fd, &byte, 1, offset), 1);
    byte ^= 0xFF;
    ASSERT_EQ(::pwrite(fd, &byte, 1, offset), 1);
    ::close(fd);
}

// Each entry with a four-byte payload is 32 bytes: a 24-byte header, the payload, a 4-byte checksum.
constexpr off_t entry_bytes = 32;
constexpr off_t payload_offset_in_entry = 24;

void write_records(const std::string& dir, size_t segment_bytes, int count) {
    WalWriter writer;
    writer.open(dir, segment_bytes, {0, 0});
    for (int id = 1; id <= count; ++id) {
        const auto value = static_cast<uint32_t>(id);
        writer.append(id, &value, sizeof(value));
    }
}

} // namespaces

TEST_F(WalTest, ADamagedEntryFollowedByValidOnesInTheSameSegmentIsRefused) {
    write_records(dir_, segment_size, 10);
    damage_byte(dir_ + "/wal_000000.log", 2 * entry_bytes + payload_offset_in_entry);
    std::vector<Captured> entries;
    EXPECT_THROW(static_cast<void>(WalReader::replay(dir_, {0, 0}, capture(entries))), PubSubItcException);
}

TEST_F(WalTest, ADamagedEntryAtTheEndOfASegmentFollowedByALaterSegmentIsRefused) {
    // Four entries fill a 128-byte segment, so six records use two segments.
    write_records(dir_, small_segment_size, 6);
    damage_byte(dir_ + "/wal_000000.log", 3 * entry_bytes + payload_offset_in_entry);
    std::vector<Captured> entries;
    EXPECT_THROW(static_cast<void>(WalReader::replay(dir_, {0, 0}, capture(entries))), PubSubItcException);
}

TEST_F(WalTest, ADamagedLastEntryWithNothingAfterItIsTheEndOfTheLog) {
    // The unfinished entry a crash leaves: everything before it is read, and nothing is refused.
    write_records(dir_, segment_size, 5);
    damage_byte(dir_ + "/wal_000000.log", 4 * entry_bytes + payload_offset_in_entry);
    std::vector<Captured> entries;
    const WalPosition end = WalReader::replay(dir_, {0, 0}, capture(entries));
    ASSERT_EQ(entries.size(), 4U);
    EXPECT_EQ(entries.back().id, 4);
    EXPECT_EQ(end.offset, static_cast<uint64_t>(4 * entry_bytes));
}

TEST_F(WalTest, UnwrittenSpaceAtTheEndOfASegmentIsNotDamage) {
    // Entries of 48 bytes leave 32 unwritten bytes at the end of each 128-byte segment.
    {
        WalWriter writer;
        writer.open(dir_, small_segment_size, {0, 0});
        const std::array<uint8_t, 20> payload{};
        for (int id = 1; id <= 7; ++id) {
            writer.append(id, payload.data(), payload.size());
        }
    }
    std::vector<Captured> entries;
    static_cast<void>(WalReader::replay(dir_, {0, 0}, capture(entries)));
    ASSERT_EQ(entries.size(), 7U);
    EXPECT_EQ(entries.back().id, 7);
}

// Syncing the WAL to disk at an interval, which an owner turns on while the WAL holds the only copy of its records
// (docs/bug_list.md, BUG-0135).

namespace {

// Waits up to @p timeout for @p writer's helper to have finished at least @p syncs syncs, and returns what it reports.
WalWriter::SyncReport wait_for_syncs(WalWriter& writer, uint64_t syncs, std::chrono::milliseconds timeout) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    WalWriter::SyncReport report = writer.sync_report();
    while (report.syncs < syncs && report.failure.empty() && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds{5});
        WalWriter::SyncReport later = writer.sync_report();
        later.slowest = std::max(later.slowest, report.slowest);
        report = later;
    }
    return report;
}

} // namespaces

TEST_F(WalTest, TheHelperSyncsTheWalAtTheIntervalUntilSyncingIsStopped) {
    WalWriter writer;
    writer.open(dir_, segment_size, {0, 0});
    std::this_thread::sleep_for(std::chrono::milliseconds{100});
    EXPECT_EQ(writer.sync_report().syncs, 0U) << "nothing is synced until syncing is turned on";

    ASSERT_TRUE(writer.sync_to_disk_every(std::chrono::milliseconds{20}));
    const std::array<uint8_t, 100> payload{};
    writer.append(1, payload.data(), payload.size());
    const WalWriter::SyncReport synced = wait_for_syncs(writer, 5, std::chrono::seconds{5});
    EXPECT_TRUE(synced.failure.empty()) << synced.failure;
    EXPECT_GE(synced.syncs, 5U) << "the helper syncs once every 20 ms while syncing is on";

    writer.stop_syncing_to_disk();
    // A sync already under way when syncing is stopped may still finish.
    std::this_thread::sleep_for(std::chrono::milliseconds{50});
    const uint64_t when_off = writer.sync_report().syncs;
    std::this_thread::sleep_for(std::chrono::milliseconds{200});
    EXPECT_EQ(writer.sync_report().syncs, when_off) << "the helper goes on syncing after syncing is stopped";
}

TEST_F(WalTest, ASyncCoversEverySegmentWrittenSinceTheOneBefore) {
    if (::geteuid() == 0) {
        GTEST_SKIP() << "run as root, a file's permissions do not stop it being opened";
    }
    WalWriter writer;
    writer.open(dir_, segment_size, {0, 0});
    ASSERT_TRUE(writer.sync_to_disk_every(std::chrono::milliseconds{300}));
    // Two syncs of segment 0, the one being written.
    const WalWriter::SyncReport first = wait_for_syncs(writer, 2, std::chrono::seconds{5});
    ASSERT_TRUE(first.failure.empty()) << first.failure;
    ASSERT_GE(first.syncs, 2U);
    // Straight after a sync, so that the next is 300 ms away while what follows takes about a millisecond.
    const WalWriter::SyncReport just_synced = wait_for_syncs(writer, first.syncs + 1, std::chrono::seconds{5});
    ASSERT_TRUE(just_synced.failure.empty()) << just_synced.failure;

    // Segment 0 can no longer be opened. The writer moves on to segment 2 before the next sync, which must still sync
    // segment 0, the first segment written since the sync before, and so fails on it.
    const std::string segment_zero = dir_ + "/wal_000000.log";
    ASSERT_EQ(::chmod(segment_zero.c_str(), 0), 0);
    const std::array<uint8_t, 1000> payload{};
    for (int64_t id = 1; writer.current_position().segment < 2; ++id) {
        writer.append(id, payload.data(), payload.size());
    }
    const WalWriter::SyncReport later = wait_for_syncs(writer, just_synced.syncs + 1, std::chrono::seconds{5});
    ::chmod(segment_zero.c_str(), S_IRUSR | S_IWUSR);
    EXPECT_NE(later.failure.find("wal_000000.log"), std::string::npos)
        << "the sync after the writer moved on did not sync the segment written since the sync before; it reported: " << later.failure;
    writer.stop_syncing_to_disk();
}

TEST_F(WalTest, AWalWithoutAHelperCannotBeSynced) {
    WalWriter writer;
    writer.disable_preparation();
    writer.open(dir_, segment_size, {0, 0});
    EXPECT_FALSE(writer.sync_to_disk_every(std::chrono::milliseconds{20})) << "nothing would sync it";
}

TEST_F(WalTest, AnIntervalForSyncingThatIsNotAboveZeroIsRefused) {
    WalWriter writer;
    writer.open(dir_, segment_size, {0, 0});
    EXPECT_THROW(writer.sync_to_disk_every(std::chrono::milliseconds{0}), PreconditionAssertion);
    EXPECT_THROW(writer.sync_to_disk_every(std::chrono::milliseconds{-5}), PreconditionAssertion);
}

} // namespaces

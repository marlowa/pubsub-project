// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

/**
 * @file WalClassTest.cpp
 * @brief Unit tests for pubsub_itc_fw::Wal.
 *
 * Wal wraps WalWriter/WalReader with the application-level payload format
 * (wall_time_ns | pdu_id | PDU bytes) and snapshot management. These tests
 * verify that framing, round-trip fidelity, snapshot creation, UseSnapshot
 * vs IgnoreSnapshot replay semantics, and CRC-protected snapshot integrity
 * all work correctly.
 */

#include <algorithm>
#include <array>
#include <csignal>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <optional>
#include <string>
#include <thread> // IWYU pragma: keep
#include <vector>

#include <fcntl.h>
// NOLINTNEXTLINE(hicpp-deprecated-headers,modernize-deprecated-headers) -- for POSIX's SIGXFSZ, which <csignal> does not declare
#include <signal.h>
#include <sys/resource.h>
#include <sys/types.h>
#include <unistd.h>

#include <fmt/format.h>
#include <gtest/gtest.h>

#include <pubsub_itc_fw/PreconditionAssertion.hpp>
#include <pubsub_itc_fw/PubSubItcException.hpp>
#include <pubsub_itc_fw/Wal.hpp>
#include <pubsub_itc_fw/WalCursor.hpp>
#include <pubsub_itc_fw/WalEntryContents.hpp>
#include <pubsub_itc_fw/WalWriter.hpp>

#include <pubsub_itc_fw/WalPosition.hpp>
#include <pubsub_itc_fw/tests_common/ScratchDirectory.hpp>
namespace pubsub_itc_fw::tests {

namespace {

constexpr size_t segment_size = 4096;

struct CapturedRecord {
    int64_t seq_no{};
    int16_t pdu_id{};
    std::vector<uint8_t> payload;
    int64_t wall_time_ns{};
    int32_t leader_epoch{};
};

Wal::ReplayCallback capture(std::vector<CapturedRecord>& out) {
    return [&out](int64_t seq_no, int16_t pdu_id, const uint8_t* payload, size_t size, int64_t wall_time_ns, int32_t leader_epoch) {
        const auto* p = payload;
        out.push_back({seq_no, pdu_id, {p, p + size}, wall_time_ns, leader_epoch});
    };
}

} // namespaces

class WalClassTest : public ::testing::Test {
  protected:
    void SetUp() override {
        dir_ = pubsub_itc_fw::tests_common::make_scratch_directory("wal_class_test");
    }

    void TearDown() override {
        std::filesystem::remove_all(dir_);
    }

    [[nodiscard]] std::string snapshot_path() const {
        return dir_ + "/snapshot.bin";
    }

    void corrupt_snapshot_crc() {
        // The snapshot CRC sits at byte offset 40. Flip the first byte to break it.
        const std::string path = snapshot_path();
        const int fd = ::open(path.c_str(), O_RDWR);
        ASSERT_GE(fd, 0);
        uint8_t byte = 0;
        ASSERT_EQ(::pread(fd, &byte, 1, 40), 1);
        byte ^= 0xFF;
        ASSERT_EQ(::pwrite(fd, &byte, 1, 40), 1);
        ::close(fd);
    }

    std::string dir_;
};

// Construction and initial state

TEST_F(WalClassTest, TheSmallestSegmentForARecordHoldsItAndOneByteLessDoesNot) {
    constexpr size_t record_size = 1000;
    const std::vector<uint8_t> record(record_size, 7);
    const size_t smallest = Wal::smallest_segment_size_for(record_size);
    Wal wal;
    wal.open(dir_ + "/large_enough", smallest);
    EXPECT_NO_THROW(wal.append(1, 100, record.data(), static_cast<int>(record.size()), 0, 1));
    Wal wal_too_small;
    wal_too_small.open(dir_ + "/too_small", smallest - 1);
    EXPECT_THROW(wal_too_small.append(1, 100, record.data(), static_cast<int>(record.size()), 0, 1), PubSubItcException);
}

TEST_F(WalClassTest, NotOpenByDefault) {
    const Wal wal;
    EXPECT_FALSE(wal.is_open());
}

TEST_F(WalClassTest, IsOpenAfterOpen) {
    Wal wal;
    wal.open(dir_, segment_size);
    EXPECT_TRUE(wal.is_open());
}

TEST_F(WalClassTest, FreshOpenReturnsZero) {
    Wal wal;
    const int64_t last = wal.open(dir_, segment_size);
    EXPECT_EQ(last, 0);
}

TEST_F(WalClassTest, FreshOpenHasZeroRecordCount) {
    Wal wal;
    wal.open(dir_, segment_size);
    EXPECT_EQ(wal.record_count(), 0U);
}

TEST_F(WalClassTest, FreshOpenHasZeroLastSeqNo) {
    Wal wal;
    wal.open(dir_, segment_size);
    EXPECT_EQ(wal.last_seq_no(), 0);
}

// Single record round-trip

TEST_F(WalClassTest, SingleRecordReplaySeqNo) {
    {
        Wal wal;
        wal.open(dir_, segment_size);
        const uint8_t payload[] = {0x01, 0x02, 0x03};
        wal.append(42, 1000, payload, static_cast<int>(sizeof(payload)), 999, 0);
    }

    std::vector<CapturedRecord> records;
    Wal wal;
    wal.open(dir_, segment_size, capture(records));
    ASSERT_EQ(records.size(), 1U);
    EXPECT_EQ(records[0].seq_no, 42);
}

TEST_F(WalClassTest, SingleRecordReplayPduId) {
    {
        Wal wal;
        wal.open(dir_, segment_size);
        const uint8_t payload[] = {0xAA};
        wal.append(1, 1001, payload, 1, 0, 0);
    }

    std::vector<CapturedRecord> records;
    Wal wal;
    wal.open(dir_, segment_size, capture(records));
    ASSERT_EQ(records.size(), 1U);
    EXPECT_EQ(records[0].pdu_id, 1001);
}

TEST_F(WalClassTest, SingleRecordReplayPayload) {
    const std::vector<uint8_t> expected = {0x10, 0x20, 0x30, 0x40};
    {
        Wal wal;
        wal.open(dir_, segment_size);
        wal.append(1, 1000, expected.data(), static_cast<int>(expected.size()), 0, 0);
    }

    std::vector<CapturedRecord> records;
    Wal wal;
    wal.open(dir_, segment_size, capture(records));
    ASSERT_EQ(records.size(), 1U);
    EXPECT_EQ(records[0].payload, expected);
}

TEST_F(WalClassTest, SingleRecordReplayWallTimeNs) {
    {
        Wal wal;
        wal.open(dir_, segment_size);
        const uint8_t payload[] = {0x00};
        wal.append(1, 1000, payload, 1, 1'234'567'890LL, 0);
    }

    std::vector<CapturedRecord> records;
    Wal wal;
    wal.open(dir_, segment_size, capture(records));
    ASSERT_EQ(records.size(), 1U);
    EXPECT_EQ(records[0].wall_time_ns, 1'234'567'890LL);
}

// Counters and last_seq_no

TEST_F(WalClassTest, OpenReturnsLastSeqNo) {
    {
        Wal wal;
        wal.open(dir_, segment_size);
        const uint8_t payload[] = {0x00};
        wal.append(7, 1000, payload, 1, 0, 0);
        wal.append(8, 1000, payload, 1, 0, 0);
        wal.append(9, 1000, payload, 1, 0, 0);
    }

    Wal wal;
    const int64_t last = wal.open(dir_, segment_size);
    EXPECT_EQ(last, 9);
}

TEST_F(WalClassTest, RecordCountAfterReplay) {
    {
        Wal wal;
        wal.open(dir_, segment_size);
        const uint8_t payload[] = {0x00};
        for (int i = 1; i <= 5; ++i) {
            wal.append(i, 1000, payload, 1, 0, 0);
        }
    }

    Wal wal;
    wal.open(dir_, segment_size, nullptr);
    EXPECT_EQ(wal.record_count(), 5U);
    EXPECT_EQ(wal.last_seq_no(), 5);
}

// Multiple records: ordering

TEST_F(WalClassTest, MultipleRecordsReplayedInOrder) {
    {
        Wal wal;
        wal.open(dir_, segment_size);
        for (int i = 1; i <= 4; ++i) {
            const auto payload = static_cast<uint8_t>(i * 10);
            wal.append(static_cast<int64_t>(i), static_cast<int16_t>(1000 + i), &payload, 1, static_cast<int64_t>(i) * 100, 0);
        }
    }

    std::vector<CapturedRecord> records;
    Wal wal;
    wal.open(dir_, segment_size, capture(records));
    ASSERT_EQ(records.size(), 4U);
    for (int i = 0; i < 4; ++i) {
        EXPECT_EQ(records[static_cast<size_t>(i)].seq_no, i + 1) << "index " << i;
        EXPECT_EQ(records[static_cast<size_t>(i)].pdu_id, 1000 + i + 1) << "index " << i;
        EXPECT_EQ(records[static_cast<size_t>(i)].wall_time_ns, (i + 1) * 100) << "index " << i;
    }
}

// Null callback

TEST_F(WalClassTest, NullCallbackDoesNotCrash) {
    {
        Wal wal;
        wal.open(dir_, segment_size);
        const uint8_t payload[] = {0xBB};
        wal.append(1, 1000, payload, 1, 0, 0);
    }

    Wal wal;
    EXPECT_NO_THROW(wal.open(dir_, segment_size, nullptr));
    EXPECT_EQ(wal.record_count(), 1U);
}

// Snapshot: creation

TEST_F(WalClassTest, TakeSnapshotCreatesFile) {
    Wal wal;
    wal.open(dir_, segment_size);
    const uint8_t payload[] = {0x01};
    wal.append(1, 1000, payload, 1, 0, 0);
    wal.take_snapshot();
    EXPECT_TRUE(std::filesystem::exists(snapshot_path()));
}

// Snapshot: UseSnapshot replay semantics

TEST_F(WalClassTest, UseSnapshotSkipsPreSnapshotRecords) {
    // Append records 1-3, take snapshot, then append 4-5.
    // Reopening with UseSnapshot should replay only records 4-5.
    {
        Wal wal;
        wal.open(dir_, segment_size);
        const uint8_t payload[] = {0x00};
        for (int i = 1; i <= 3; ++i) {
            wal.append(i, 1000, payload, 1, 0, 0);
        }
        wal.take_snapshot();
        for (int i = 4; i <= 5; ++i) {
            wal.append(i, 1000, payload, 1, 0, 0);
        }
    }

    std::vector<CapturedRecord> records;
    Wal wal;
    wal.open(dir_, segment_size, capture(records), WalOpenMode{WalOpenMode::UseSnapshot});
    ASSERT_EQ(records.size(), 2U);
    EXPECT_EQ(records[0].seq_no, 4);
    EXPECT_EQ(records[1].seq_no, 5);
}

TEST_F(WalClassTest, UseSnapshotRestoresCountersFromSnapshot) {
    {
        Wal wal;
        wal.open(dir_, segment_size);
        const uint8_t payload[] = {0x00};
        for (int i = 1; i <= 3; ++i) {
            wal.append(i, 1000, payload, 1, 0, 0);
        }
        wal.take_snapshot();
    }

    Wal wal;
    wal.open(dir_, segment_size, nullptr, WalOpenMode{WalOpenMode::UseSnapshot});
    EXPECT_EQ(wal.record_count(), 3U);
    EXPECT_EQ(wal.last_seq_no(), 3);
}

TEST_F(WalClassTest, UseSnapshotWithNoSnapshotFileReplaysAll) {
    {
        Wal wal;
        wal.open(dir_, segment_size);
        const uint8_t payload[] = {0x00};
        for (int i = 1; i <= 3; ++i) {
            wal.append(i, 1000, payload, 1, 0, 0);
        }
        // No take_snapshot() call -- snapshot.bin does not exist.
    }

    std::vector<CapturedRecord> records;
    Wal wal;
    wal.open(dir_, segment_size, capture(records), WalOpenMode{WalOpenMode::UseSnapshot});
    EXPECT_EQ(records.size(), 3U);
}

// Snapshot: IgnoreSnapshot replay semantics

TEST_F(WalClassTest, IgnoreSnapshotReplaysAllRecords) {
    {
        Wal wal;
        wal.open(dir_, segment_size);
        const uint8_t payload[] = {0x00};
        for (int i = 1; i <= 3; ++i) {
            wal.append(i, 1000, payload, 1, 0, 0);
        }
        wal.take_snapshot();
        for (int i = 4; i <= 5; ++i) {
            wal.append(i, 1000, payload, 1, 0, 0);
        }
    }

    std::vector<CapturedRecord> records;
    Wal wal;
    wal.open(dir_, segment_size, capture(records), WalOpenMode{WalOpenMode::IgnoreSnapshot});
    ASSERT_EQ(records.size(), 5U);
    for (int i = 0; i < 5; ++i) {
        EXPECT_EQ(records[static_cast<size_t>(i)].seq_no, i + 1) << "index " << i;
    }
}

// Snapshot: CRC integrity

TEST_F(WalClassTest, CorruptedSnapshotFallsBackToFullReplay) {
    {
        Wal wal;
        wal.open(dir_, segment_size);
        const uint8_t payload[] = {0x00};
        for (int i = 1; i <= 3; ++i) {
            wal.append(i, 1000, payload, 1, 0, 0);
        }
        wal.take_snapshot();
        for (int i = 4; i <= 5; ++i) {
            wal.append(i, 1000, payload, 1, 0, 0);
        }
    }

    corrupt_snapshot_crc();

    std::vector<CapturedRecord> records;
    Wal wal;
    wal.open(dir_, segment_size, capture(records), WalOpenMode{WalOpenMode::UseSnapshot});
    EXPECT_EQ(records.size(), 5U);
}

// BUG-0183: a sequencer restarted on a WAL whose last written segment holds records and is shorter than the segment size
// was killed by SIGBUS on the first append past the end of that file. The restart goes through Wal::open, which finds where
// the records end and opens the writer there, so this test does the same.
TEST_F(WalClassTest, ARestartOnAShortLastSegmentKeepsItsRecordsAndAppendsPastItsOldEnd) {
    constexpr size_t larger_segment_size = 64 * 1024;
    constexpr int records_before_restart = 500;
    constexpr int records_after_restart = 200;
    const std::vector<uint8_t> payload(200, 0x22U);
    WalPosition end_of_records{};
    {
        Wal wal;
        wal.open(dir_, larger_segment_size);
        for (int record = 1; record <= records_before_restart; ++record) {
            wal.append(record, 1000, payload.data(), static_cast<int>(payload.size()), 0, 0);
        }
        end_of_records = wal.write_position();
    }
    ASSERT_GT(end_of_records.segment, 0U) << "the records must reach a second segment, as they had on the recorded failure";
    ASSERT_LT(end_of_records.offset + 4096, larger_segment_size) << "the appends after the restart must go past the old end within this segment";
    std::filesystem::resize_file(fmt::format("{}/wal_{:06}.log", dir_, end_of_records.segment), end_of_records.offset);

    std::vector<std::string> warnings;
    {
        Wal wal;
        wal.set_warning_sink([&warnings](const std::string& message) { warnings.push_back(message); });
        wal.open(dir_, larger_segment_size);
        EXPECT_EQ(wal.last_seq_no(), records_before_restart);
        for (int record = records_before_restart + 1; record <= records_before_restart + records_after_restart; ++record) {
            wal.append(record, 1000, payload.data(), static_cast<int>(payload.size()), 0, 0);
        }
    }
    // Only this warning is counted: appending this fast can also outrun the helper, which is warned about separately.
    EXPECT_EQ(std::count_if(warnings.begin(), warnings.end(),
                            [](const std::string& warning) { return warning.find("shorter than the segment size") != std::string::npos; }),
              1);

    std::vector<int64_t> seen;
    Wal wal;
    wal.open(
        dir_, larger_segment_size, [&seen](int64_t seq_no, int16_t, const uint8_t*, size_t, int64_t, int32_t) { seen.push_back(seq_no); },
        WalOpenMode{WalOpenMode::IgnoreSnapshot});
    ASSERT_EQ(seen.size(), static_cast<size_t>(records_before_restart + records_after_restart));
    for (size_t index = 0; index < seen.size(); ++index) {
        ASSERT_EQ(seen[index], static_cast<int64_t>(index) + 1);
    }
}

// Resume writing after reopen

TEST_F(WalClassTest, ResumeWritingAfterReopenNoGap) {
    // Write 1-3, close, reopen, write 4-5, close, verify full replay gives 1-5.
    {
        Wal wal;
        wal.open(dir_, segment_size);
        const uint8_t payload[] = {0x00};
        for (int i = 1; i <= 3; ++i) {
            wal.append(i, 1000, payload, 1, 0, 0);
        }
    }
    {
        Wal wal;
        wal.open(dir_, segment_size, nullptr);
        const uint8_t payload[] = {0x00};
        for (int i = 4; i <= 5; ++i) {
            wal.append(i, 1000, payload, 1, 0, 0);
        }
    }

    std::vector<CapturedRecord> records;
    Wal wal;
    wal.open(dir_, segment_size, capture(records));
    ASSERT_EQ(records.size(), 5U);
    for (int i = 0; i < 5; ++i) {
        EXPECT_EQ(records[static_cast<size_t>(i)].seq_no, i + 1) << "index " << i;
    }
}

// Oversized payload

TEST_F(WalClassTest, OversizedPayloadThrows) {
    Wal wal;
    wal.open(dir_, segment_size);
    std::vector<uint8_t> big(segment_size + 1, 0xCC);
    EXPECT_THROW(wal.append(1, 1000, big.data(), static_cast<int>(big.size()), 0, 0), pubsub_itc_fw::PubSubItcException);
}

// Records of every size the venue writes, either side of 512 bytes, are read back exactly as they were given.
TEST_F(WalClassTest, RecordsLongerThanFiveHundredAndTwelveBytesAreReadBackExactly) {
    const std::vector<int> payload_sizes = {72, 498, 499, 513, 900, 3000};
    std::vector<std::vector<uint8_t>> payloads;
    for (const int payload_size : payload_sizes) {
        std::vector<uint8_t> payload(static_cast<size_t>(payload_size));
        for (size_t index = 0; index < payload.size(); ++index) {
            payload[index] = static_cast<uint8_t>(index * 13U + static_cast<size_t>(payload_size));
        }
        payloads.push_back(payload);
    }
    {
        Wal wal;
        wal.open(dir_, segment_size);
        for (size_t index = 0; index < payloads.size(); ++index) {
            const auto seq_no = static_cast<int64_t>(index) + 1;
            wal.append(seq_no, static_cast<int16_t>(1000 + index), payloads[index].data(), static_cast<int>(payloads[index].size()), seq_no * 1'000'000,
                       static_cast<int32_t>(index) + 5);
        }
    }

    std::vector<CapturedRecord> records;
    Wal wal;
    wal.open(dir_, segment_size, capture(records));
    ASSERT_EQ(records.size(), payloads.size());
    for (size_t index = 0; index < payloads.size(); ++index) {
        const auto seq_no = static_cast<int64_t>(index) + 1;
        EXPECT_EQ(records[index].seq_no, seq_no);
        EXPECT_EQ(records[index].pdu_id, static_cast<int16_t>(1000 + index));
        EXPECT_EQ(records[index].wall_time_ns, seq_no * 1'000'000);
        EXPECT_EQ(records[index].leader_epoch, static_cast<int32_t>(index) + 5);
        EXPECT_EQ(records[index].payload, payloads[index]) << "the payload of " << payloads[index].size() << " bytes was not read back as written";
    }
}

// What a snapshot does to the segments, which is nothing

TEST_F(WalClassTest, SnapshotRetainsOldSegments) {
    // Each Wal entry with a 1-byte PDU payload occupies:
    //   24 (WalEntryHeader) + 8 (wall_time_ns) + 2 (pdu_id) + 1 (PDU) + 4 (CRC) = 39 bytes.
    // With segment_size=128: 3 entries fit (3*39=117), the 4th rolls over to segment 1.
    //
    // take_snapshot() used to delete segment 0 here, and that is the defect this test now
    // guards against rather than asserting. A component recovering from a checkpoint asks
    // for everything after the position it holds; deleting on a timer is what made the
    // answer unavailable, silently, and sooner the busier the venue was. Discarding history
    // belongs to truncate_below(), which is told the position below which nothing will be
    // asked for. See docs/bug_list.md BUG-0048.
    constexpr size_t small_segment = 128;
    {
        Wal wal;
        wal.open(dir_, small_segment);
        const uint8_t payload[] = {0x00};
        for (int i = 1; i <= 4; ++i) {
            wal.append(i, 1000, payload, 1, 0, 0);
        }
        wal.take_snapshot();
    }

    EXPECT_TRUE(std::filesystem::exists(dir_ + "/wal_000000.log")) << "take_snapshot() must not delete history: a reader may still need it";
    EXPECT_TRUE(std::filesystem::exists(dir_ + "/wal_000001.log")) << "Segment 1 (current write segment) must still exist";
}

TEST_F(WalClassTest, TruncateBelowDeletesOnlyWhatIsBehindTheGivenPosition) {
    // The counterpart: discarding history is possible, but only when told from where.
    constexpr size_t small_segment = 128;
    {
        Wal wal;
        wal.open(dir_, small_segment);
        const uint8_t payload[] = {0x00};
        for (int i = 1; i <= 4; ++i) {
            wal.append(i, 1000, payload, 1, 0, 0);
        }
        // Nothing below seq 4 will be asked for, and seq 4 is the first record of segment 1.
        wal.truncate_below(4);
    }

    EXPECT_FALSE(std::filesystem::exists(dir_ + "/wal_000000.log")) << "Segment 0 holds only records below the safe position";
    EXPECT_TRUE(std::filesystem::exists(dir_ + "/wal_000001.log")) << "Segment 1 holds the safe position itself";
}

TEST_F(WalClassTest, TruncateBelowKeepsEverythingWhenNothingIsSafeYet) {
    constexpr size_t small_segment = 128;
    {
        Wal wal;
        wal.open(dir_, small_segment);
        const uint8_t payload[] = {0x00};
        for (int i = 1; i <= 4; ++i) {
            wal.append(i, 1000, payload, 1, 0, 0);
        }
        // The earliest record is still needed, so nothing may go.
        wal.truncate_below(1);
    }

    EXPECT_TRUE(std::filesystem::exists(dir_ + "/wal_000000.log")) << "Nothing is behind the safe position, so nothing may be deleted";
    EXPECT_TRUE(std::filesystem::exists(dir_ + "/wal_000001.log"));
}

TEST_F(WalClassTest, SnapshotThenReopenWorks) {
    constexpr size_t small_segment = 128;
    {
        Wal wal;
        wal.open(dir_, small_segment);
        const uint8_t payload[] = {0x00};
        for (int i = 1; i <= 4; ++i) {
            wal.append(i, 1000, payload, 1, 0, 0);
        }
        wal.take_snapshot();
        const uint8_t p[] = {0x00};
        wal.append(5, 1000, p, 1, 0, 0);
    }

    std::vector<CapturedRecord> records;
    Wal wal;
    const int64_t last = wal.open(dir_, small_segment, capture(records), WalOpenMode{WalOpenMode::UseSnapshot});
    EXPECT_EQ(last, 5);
    ASSERT_EQ(records.size(), 1U);
    EXPECT_EQ(records[0].seq_no, 5);
}

// Snapshot format errors: truncated file and wrong header fields

TEST_F(WalClassTest, TruncatedSnapshotFallsBackToFullReplay) {
    {
        Wal wal;
        wal.open(dir_, segment_size);
        const uint8_t payload[] = {0x00};
        for (int i = 1; i <= 3; ++i) {
            wal.append(i, 1000, payload, 1, 0, 0);
        }
    }

    {
        const int fd = ::open(snapshot_path().c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
        ASSERT_GE(fd, 0);
        const uint8_t stub[10] = {};
        ASSERT_EQ(::write(fd, stub, sizeof(stub)), static_cast<ssize_t>(sizeof(stub)));
        ::close(fd);
    }

    std::vector<CapturedRecord> records;
    Wal wal;
    wal.open(dir_, segment_size, capture(records), WalOpenMode{WalOpenMode::UseSnapshot});
    EXPECT_EQ(records.size(), 3U) << "Truncated snapshot must be ignored; all records replayed";
}

TEST_F(WalClassTest, WrongMagicSnapshotFallsBackToFullReplay) {
    {
        Wal wal;
        wal.open(dir_, segment_size);
        const uint8_t payload[] = {0x00};
        for (int i = 1; i <= 3; ++i) {
            wal.append(i, 1000, payload, 1, 0, 0);
        }
        wal.take_snapshot();
    }

    {
        const int fd = ::open(snapshot_path().c_str(), O_RDWR);
        ASSERT_GE(fd, 0);
        const uint32_t bad_magic = 0xDEADBEEFU;
        ASSERT_EQ(::pwrite(fd, &bad_magic, sizeof(bad_magic), 0), static_cast<ssize_t>(sizeof(bad_magic)));
        ::close(fd);
    }

    std::vector<CapturedRecord> records;
    Wal wal;
    wal.open(dir_, segment_size, capture(records), WalOpenMode{WalOpenMode::UseSnapshot});
    EXPECT_EQ(records.size(), 3U) << "Wrong magic must be ignored; all records replayed";
}

TEST_F(WalClassTest, WrongVersionSnapshotFallsBackToFullReplay) {
    {
        Wal wal;
        wal.open(dir_, segment_size);
        const uint8_t payload[] = {0x00};
        for (int i = 1; i <= 3; ++i) {
            wal.append(i, 1000, payload, 1, 0, 0);
        }
        wal.take_snapshot();
    }

    {
        const int fd = ::open(snapshot_path().c_str(), O_RDWR);
        ASSERT_GE(fd, 0);
        const uint32_t bad_version = 0xFFFFFFFFU;
        ASSERT_EQ(::pwrite(fd, &bad_version, sizeof(bad_version), 4), static_cast<ssize_t>(sizeof(bad_version)));
        ::close(fd);
    }

    std::vector<CapturedRecord> records;
    Wal wal;
    wal.open(dir_, segment_size, capture(records), WalOpenMode{WalOpenMode::UseSnapshot});
    EXPECT_EQ(records.size(), 3U) << "Wrong version must be ignored; all records replayed";
}

// Malformed WAL entry: payload too small to contain the Wal header prefix

TEST_F(WalClassTest, MalformedWalEntryIsSkipped) {
    // Write a raw WalWriter entry whose payload is smaller than the Wal
    // header prefix (wall_time_ns(8) + pdu_id(2) = 10 bytes). Wal::open()
    // must skip it silently rather than misinterpreting the bytes.
    {
        WalWriter writer;
        writer.open(dir_, segment_size, {0, 0});
        const uint8_t tiny[4] = {0xAA, 0xBB, 0xCC, 0xDD};
        writer.append(1, tiny, sizeof(tiny));
    }

    std::vector<CapturedRecord> records;
    Wal wal;
    wal.open(dir_, segment_size, capture(records));
    EXPECT_EQ(records.size(), 0U) << "Malformed entry must be silently skipped";
    EXPECT_EQ(wal.record_count(), 0U);
}

TEST_F(WalClassTest, TruncateBelowDeletesConsumedSegmentsAndKeepsTheRest) {
    constexpr size_t small_segment = 128; // a few records per segment -> several segments

    {
        Wal wal;
        wal.open(dir_, small_segment);
        for (int i = 1; i <= 10; ++i) {
            uint8_t payload[sizeof(uint32_t)];
            const auto value = static_cast<uint32_t>(i * 100);
            std::memcpy(payload, &value, sizeof(value));
            wal.append(i, 1, payload, static_cast<int>(sizeof(payload)), static_cast<int64_t>(i) * 1000, 0);
        }
        wal.truncate_below(7); // records every subscriber has consumed are 1..6
    }

    // Re-open and replay: everything at/after 7 is retained; the oldest records were reclaimed.
    Wal wal;
    std::vector<CapturedRecord> records;
    wal.open(dir_, small_segment, capture(records));

    std::vector<int64_t> seq_nos;
    seq_nos.reserve(records.size());
    for (const auto& record : records) {
        seq_nos.push_back(record.seq_no);
    }
    for (const int64_t retained : {7, 8, 9, 10}) {
        EXPECT_NE(std::find(seq_nos.begin(), seq_nos.end(), retained), seq_nos.end()) << "record " << retained << " should be retained";
    }
    EXPECT_EQ(std::find(seq_nos.begin(), seq_nos.end(), int64_t{1}), seq_nos.end()) << "record 1 should have been truncated";
    EXPECT_FALSE(std::filesystem::exists(dir_ + "/wal_000000.log")) << "the oldest segment should be deleted";
}

TEST_F(WalClassTest, TruncateBelowIsNoOpWhenNothingToReclaim) {
    Wal wal;
    wal.open(dir_, segment_size);
    for (int i = 1; i <= 3; ++i) {
        uint8_t payload[sizeof(uint32_t)]{};
        wal.append(i, 1, payload, static_cast<int>(sizeof(payload)), 0, 0);
    }
    wal.truncate_below(1); // nothing lives before the first record
    EXPECT_TRUE(std::filesystem::exists(dir_ + "/wal_000000.log"));
}

// Discarding the records after a point, as a rejoining sequencer follower does.

namespace {

void append_records(Wal& wal, int64_t first, int64_t last, uint8_t fill) {
    const std::vector<uint8_t> payload(100, fill);
    for (int64_t seq_no = first; seq_no <= last; ++seq_no) {
        wal.append(seq_no, 1000, payload.data(), static_cast<int>(payload.size()), seq_no, 0);
    }
}

std::vector<CapturedRecord> read_back(const std::string& dir) {
    std::vector<CapturedRecord> records;
    Wal wal;
    wal.open(dir, segment_size, capture(records), WalOpenMode{WalOpenMode::IgnoreSnapshot});
    return records;
}

} // un-named namespace

TEST_F(WalClassTest, TruncateAfterKeepsTheRecordsUpToThePointAndNoMore) {
    {
        Wal wal;
        wal.open(dir_, segment_size);
        append_records(wal, 1, 10, 0xAA);
        wal.truncate_after(6);
        EXPECT_EQ(wal.last_seq_no(), 6);
        EXPECT_EQ(wal.record_count(), 6U);
    }
    const auto records = read_back(dir_);
    ASSERT_EQ(records.size(), 6U);
    EXPECT_EQ(records.back().seq_no, 6);
}

TEST_F(WalClassTest, RecordsAppendedAfterTruncatingFollowTheKeptOnes) {
    {
        Wal wal;
        wal.open(dir_, segment_size);
        append_records(wal, 1, 10, 0xAA);
        wal.truncate_after(4);
        append_records(wal, 5, 7, 0xBB);
    }
    const auto records = read_back(dir_);
    ASSERT_EQ(records.size(), 7U);
    for (size_t i = 0; i < records.size(); ++i) {
        EXPECT_EQ(records[i].seq_no, static_cast<int64_t>(i + 1));
    }
    EXPECT_EQ(records[4].payload.front(), 0xBB) << "record 5 is the one appended after truncating, not the one discarded";
}

TEST_F(WalClassTest, AnOlderEntryBeyondTheNewEndIsNeverReadAgain) {
    // A record appended after truncating, exactly as long as the discarded record it replaces, ends
    // exactly where the next discarded record begins. Unless everything after the new end was zeroed,
    // that record and the ones after it would be read again as if they followed.
    {
        Wal wal;
        wal.open(dir_, segment_size);
        append_records(wal, 1, 20, 0xAA);
        wal.truncate_after(5);
        append_records(wal, 6, 6, 0xBB);
    }
    const auto records = read_back(dir_);
    ASSERT_EQ(records.size(), 6U);
    EXPECT_EQ(records.back().seq_no, 6);
    EXPECT_EQ(records.back().payload.front(), 0xBB);
}

TEST_F(WalClassTest, TruncateAfterRemovesLaterSegments) {
    // A segment of 4096 bytes holds a few dozen of these records, so 200 span several segments.
    {
        Wal wal;
        wal.open(dir_, segment_size);
        append_records(wal, 1, 200, 0xAA);
        wal.truncate_after(3);
        append_records(wal, 4, 5, 0xBB);
    }
    const auto records = read_back(dir_);
    ASSERT_EQ(records.size(), 5U);
    EXPECT_EQ(records.back().payload.front(), 0xBB);
}

TEST_F(WalClassTest, TruncateAfterZeroKeepsNothing) {
    {
        Wal wal;
        wal.open(dir_, segment_size);
        append_records(wal, 1, 50, 0xAA);
        wal.truncate_after(0);
        EXPECT_EQ(wal.last_seq_no(), 0);
        append_records(wal, 1, 2, 0xBB);
    }
    const auto records = read_back(dir_);
    ASSERT_EQ(records.size(), 2U);
    EXPECT_EQ(records.front().payload.front(), 0xBB);
}

TEST_F(WalClassTest, TruncateAfterZeroKeepsNothingWhenTheFirstSegmentFileIsMissing) {
    // A segment of 4096 bytes holds a few dozen of these records, so 200 span several segments.
    {
        Wal wal;
        wal.open(dir_, segment_size);
        append_records(wal, 1, 200, 0xAA);
    }
    ASSERT_TRUE(std::filesystem::remove(dir_ + "/wal_000000.log"));
    {
        Wal wal;
        ASSERT_EQ(wal.open(dir_, segment_size), 200) << "the records in the later segments are still read";
        wal.truncate_after(0);
        EXPECT_EQ(wal.last_seq_no(), 0);
        append_records(wal, 1, 2, 0xBB);
    }
    const auto records = read_back(dir_);
    ASSERT_EQ(records.size(), 2U);
    EXPECT_EQ(records.front().seq_no, 1);
    EXPECT_EQ(records.front().payload.front(), 0xBB);
}

TEST_F(WalClassTest, TruncateAfterRemovesASnapshotThatCouldPointBeyondTheNewEnd) {
    Wal wal;
    wal.open(dir_, segment_size);
    append_records(wal, 1, 10, 0xAA);
    wal.take_snapshot();
    ASSERT_TRUE(std::filesystem::exists(snapshot_path()));
    wal.truncate_after(5);
    EXPECT_FALSE(std::filesystem::exists(snapshot_path()));
}

TEST_F(WalClassTest, ReadingFromTheScanStartReachesTheRecordWithoutReadingEarlierSegments) {
    Wal wal;
    wal.open(dir_, segment_size);
    append_records(wal, 1, 200, 0xAA);
    const WalPosition start = wal.scan_start_for(150);
    EXPECT_GT(start.segment, 0U) << "200 records span several segments, so record 150 is not in the first";
    WalCursor cursor;
    cursor.open(dir_, start);
    int64_t record_id = 0;
    const uint8_t* payload = nullptr;
    size_t size = 0;
    ASSERT_TRUE(cursor.read_next(record_id, payload, size));
    EXPECT_LE(record_id, 150) << "the segment found starts after the record";
    bool reached = record_id == 150;
    while (!reached && cursor.read_next(record_id, payload, size)) {
        reached = record_id == 150;
    }
    EXPECT_TRUE(reached);
    EXPECT_EQ(wal.scan_start_for(1).segment, 0U);
}

namespace {

// The first record of each segment of the WAL in @p directory, segment 0 first, up to the first segment that does not
// exist or holds no record.
std::vector<int64_t> first_record_of_each_segment(const std::string& directory) {
    std::vector<int64_t> firsts;
    for (uint64_t segment = 0;; ++segment) {
        if (!std::filesystem::exists(fmt::format("{}/wal_{:06}.log", directory, segment))) {
            return firsts;
        }
        WalCursor cursor;
        cursor.open(directory, WalPosition{segment, 0});
        int64_t record_id = 0;
        const uint8_t* payload = nullptr;
        size_t size = 0;
        if (!cursor.read_next(record_id, payload, size) || cursor.position().segment != segment) {
            return firsts;
        }
        firsts.push_back(record_id);
    }
}

} // namespaces

// The scan start is found by a binary search on each segment's first record; it must be the last segment whose first
// record is at or below the record, for every record, as reading every segment's first record in turn finds.
TEST_F(WalClassTest, TheScanStartIsTheLastSegmentWhoseFirstRecordIsAtOrBelowTheRecord) {
    Wal wal;
    wal.open(dir_, segment_size);
    append_records(wal, 1, 400, 0xAA);
    const std::vector<int64_t> firsts = first_record_of_each_segment(dir_);
    ASSERT_GT(firsts.size(), 4U) << "400 records span several segments";
    for (int64_t record = 1; record <= 400; ++record) {
        uint64_t expected = 0;
        for (uint64_t segment = 0; segment < firsts.size(); ++segment) {
            if (firsts[segment] <= record) {
                expected = segment;
            }
        }
        const WalPosition start = wal.scan_start_for(record);
        EXPECT_EQ(start.segment, expected) << "record " << record;
        EXPECT_EQ(start.offset, 0U) << "record " << record;
    }
    EXPECT_EQ(wal.scan_start_for(401).segment, firsts.size() - 1) << "a record not yet written is looked for in the last segment";
}

// Once the start of the log is discarded, its segments no longer exist; a record still held is found, and one that is
// not gives the start of the log, where a cursor finds the first segment that remains.
TEST_F(WalClassTest, TheScanStartIsFoundAfterTheStartOfTheLogIsDiscarded) {
    Wal wal;
    wal.open(dir_, segment_size);
    append_records(wal, 1, 400, 0xAA);
    wal.truncate_below(200);
    ASSERT_FALSE(std::filesystem::exists(dir_ + "/wal_000000.log"));
    const WalPosition start = wal.scan_start_for(300);
    WalCursor cursor;
    cursor.open(dir_, start);
    int64_t record_id = 0;
    const uint8_t* payload = nullptr;
    size_t size = 0;
    ASSERT_TRUE(cursor.read_next(record_id, payload, size));
    EXPECT_LE(record_id, 300);
    EXPECT_GT(record_id, 100) << "the search starts in the segment that holds the record, not at the first that remains";

    EXPECT_EQ(wal.scan_start_for(1).segment, 0U);
    EXPECT_EQ(wal.scan_start_for(1).offset, 0U);
    WalCursor from_the_start;
    from_the_start.open(dir_, WalPosition{0, 0});
    ASSERT_TRUE(from_the_start.read_next(record_id, payload, size));
    EXPECT_LE(record_id, 200) << "the first segment that remains holds record 200";
    EXPECT_GT(record_id, 1);
}

TEST_F(WalClassTest, TruncateAfterARecordNotInTheLogIsRefused) {
    Wal wal;
    wal.open(dir_, segment_size);
    append_records(wal, 1, 10, 0xAA);
    EXPECT_THROW(wal.truncate_after(11), PreconditionAssertion);
    EXPECT_THROW(wal.truncate_after(-1), PreconditionAssertion);
}

// Each record keeps the epoch of the leadership that numbered it, which is how a rejoining follower's
// WAL is repaired without the library reading the application's messages.
TEST_F(WalClassTest, EachRecordKeepsTheEpochOfTheLeadershipThatNumberedIt) {
    {
        Wal wal;
        wal.open(dir_, segment_size);
        const uint8_t payload[] = {0x01, 0x02};
        wal.append(1, 1000, payload, static_cast<int>(sizeof(payload)), 11, 3);
        wal.append(2, 1000, payload, static_cast<int>(sizeof(payload)), 22, 3);
        wal.append(3, 1001, payload, static_cast<int>(sizeof(payload)), 33, 7);
    }

    std::vector<CapturedRecord> records;
    Wal wal;
    wal.open(dir_, segment_size, capture(records), WalOpenMode{WalOpenMode::IgnoreSnapshot});
    ASSERT_EQ(records.size(), 3U);
    EXPECT_EQ(records[0].leader_epoch, 3);
    EXPECT_EQ(records[1].leader_epoch, 3);
    EXPECT_EQ(records[2].leader_epoch, 7);
    EXPECT_EQ(records[2].pdu_id, 1001);
    EXPECT_EQ(records[2].wall_time_ns, 33);
    EXPECT_EQ(records[2].payload, (std::vector<uint8_t>{0x01, 0x02}));
}

// An entry too short to hold the fields Wal::append stores is refused rather than read past its end.
TEST(WalEntryContentsTest, AnEntryShorterThanTheFieldsBeforeTheBytesIsRefused) {
    std::vector<uint8_t> entry(wal_entry_header_size - 1);
    EXPECT_FALSE(read_wal_entry_contents(entry.data(), entry.size()).has_value());
}

TEST(WalEntryContentsTest, WhatIsWrittenIsReadBack) {
    std::vector<uint8_t> entry(wal_entry_header_size + 3);
    write_wal_entry_header(entry.data(), 123'456'789, 42, 1000);
    entry[wal_entry_header_size] = 0xAA;
    const std::optional<WalEntryContents> contents = read_wal_entry_contents(entry.data(), entry.size());
    if (!contents.has_value()) {
        FAIL() << "contents has no value";
    }
    EXPECT_EQ(contents->wall_time_ns, 123'456'789);
    EXPECT_EQ(contents->leader_epoch, 42);
    EXPECT_EQ(contents->pdu_id, 1000);
    EXPECT_EQ(contents->size, 3U);
    EXPECT_EQ(contents->bytes[0], 0xAA);
}

#ifdef PUBSUB_ITC_FW_THREAD_CHECKS
// One thread owns a log, and only that thread appends to it (principle F1 in docs/design_principles.md).
// A second thread that appends is refused; nothing offers a way to count it instead.
TEST_F(WalClassTest, ASecondThreadThatAppendsIsRefused) {
    Wal wal;
    wal.open(dir_, segment_size);
    const uint8_t payload[] = {0x01};
    wal.append(1, 1000, payload, 1, 0, 0);

    bool refused = false;
    std::thread second_writer([&wal, &payload, &refused]() {
        try {
            wal.append(2, 1000, payload, 1, 0, 0);
        } catch (const PreconditionAssertion&) {
            refused = true;
        }
    });
    second_writer.join();
    EXPECT_TRUE(refused) << "a second thread was allowed to append to the log";
}
#endif

namespace {

/// Makes every write that would take a file past @p limit_bytes fail, as a full disk makes a write fail, for as long as it
/// lives. A test cannot fill a real disk without the rights to make a small one, so this lowers the process's limit on
/// the size of a file (RLIMIT_FSIZE) instead: the write then fails with "File too large" where a full disk gives "No
/// space left on device", and both reach the WAL writer as a write that returned an error. Writing past the limit
/// otherwise sends the process SIGXFSZ, which would kill it, so that is ignored meanwhile.
class FileSizeLimit {
  public:
    ~FileSizeLimit() {
        static_cast<void>(::setrlimit(RLIMIT_FSIZE, &previous_limit_));
        static_cast<void>(std::signal(SIGXFSZ, previous_handler_));
    }
    explicit FileSizeLimit(rlim_t limit_bytes) : previous_handler_(std::signal(SIGXFSZ, SIG_IGN)) {
        static_cast<void>(::getrlimit(RLIMIT_FSIZE, &previous_limit_));
        rlimit lowered = previous_limit_;
        lowered.rlim_cur = limit_bytes;
        applied_ = ::setrlimit(RLIMIT_FSIZE, &lowered) == 0;
    }
    FileSizeLimit(const FileSizeLimit&) = delete;
    FileSizeLimit& operator=(const FileSizeLimit&) = delete;
    FileSizeLimit(FileSizeLimit&&) = delete;
    FileSizeLimit& operator=(FileSizeLimit&&) = delete;

    [[nodiscard]] bool applied() const {
        return applied_;
    }

  private:
    rlimit previous_limit_{};
    void (*previous_handler_)(int){nullptr};
    bool applied_{false};
};

} // un-named namespace

// The WAL's disk filling during the day (docs/bug_list.md, BUG-0048). The append that needs a new segment the disk cannot
// hold throws, which the owning thread does not catch, so the component stops with the failure logged
// (ApplicationThread::run). What this checks is what is left behind: the append that failed wrote nothing, every record
// before it is read back whole, and once there is room again the WAL takes records after them.
TEST_F(WalClassTest, AnAppendTheDiskCannotHoldThrowsAndLeavesEveryEarlierRecordWhole) {
    const std::array<uint8_t, 200> payload{};
    int64_t appended = 0;
    {
        Wal wal;
        wal.open(dir_, segment_size);
        wal.append(1, 1000, payload.data(), static_cast<int>(payload.size()), 1, 0);
        appended = 1;
        bool refused = false;
        std::string reason;
        {
            const FileSizeLimit limit{segment_size / 4};
            ASSERT_TRUE(limit.applied());
            // Enough appends to use up every segment made ready before the limit, so that one must be made under it.
            constexpr int64_t most_appends = 1000;
            while (!refused && appended < most_appends) {
                try {
                    wal.append(appended + 1, 1000, payload.data(), static_cast<int>(payload.size()), appended + 1, 0);
                    ++appended;
                } catch (const PubSubItcException& exception) {
                    refused = true;
                    reason = exception.what();
                }
            }
        }
        ASSERT_TRUE(refused) << "the WAL went on taking records with no room for a new segment";
        EXPECT_NE(reason.find("File too large"), std::string::npos) << reason;
        EXPECT_GT(appended, 1) << "the first segment had room for more than one record";
    }

    std::vector<CapturedRecord> records;
    {
        Wal wal;
        EXPECT_EQ(wal.open(dir_, segment_size, capture(records)), appended);
        wal.append(appended + 1, 1000, payload.data(), static_cast<int>(payload.size()), appended + 1, 0);
    }
    ASSERT_EQ(static_cast<int64_t>(records.size()), appended) << "a record was lost or the failed one was written";
    for (size_t index = 0; index < records.size(); ++index) {
        EXPECT_EQ(records[index].seq_no, static_cast<int64_t>(index) + 1);
        EXPECT_EQ(records[index].payload.size(), payload.size());
    }

    std::vector<CapturedRecord> after_room_was_made;
    Wal wal;
    EXPECT_EQ(wal.open(dir_, segment_size, capture(after_room_was_made)), appended + 1) << "the WAL did not take a record once there was room";
}

} // namespaces

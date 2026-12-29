#pragma once

// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <chrono>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <vector>

#include <pubsub_itc_fw/WalEntryContents.hpp>
#include <pubsub_itc_fw/WalWriter.hpp>

namespace pubsub_itc_fw {

/**
 * @brief Controls whether Wal::open() uses the snapshot as a
 *        starting anchor or replays all records from segment 0.
 */
class WalOpenMode {
  public:
    enum WalOpenModeTag : uint8_t {
        UseSnapshot = 0,   ///< Normal crash-recovery open; starts from the snapshot anchor.
        IgnoreSnapshot = 1 ///< Full replay; reads every record from segment 0 regardless of snapshot.
    };

    explicit WalOpenMode(WalOpenModeTag value) : value_{value} {}

    [[nodiscard]] bool is_equal(const WalOpenMode& rhs) const {
        return value_ == rhs.value_;
    }
    [[nodiscard]] bool is_equal(const WalOpenModeTag& rhs) const {
        return value_ == rhs;
    }
    [[nodiscard]] WalOpenModeTag value() const {
        return value_;
    }

  private:
    WalOpenModeTag value_;
};

inline bool operator==(const WalOpenMode& lhs, const WalOpenMode& rhs) {
    return lhs.is_equal(rhs);
}
inline bool operator==(const WalOpenMode& lhs, const WalOpenMode::WalOpenModeTag& rhs) {
    return lhs.is_equal(rhs);
}
inline bool operator==(const WalOpenMode::WalOpenModeTag& lhs, const WalOpenMode& rhs) {
    return rhs.is_equal(lhs);
}

/**
 * @brief On-disk snapshot header written by Wal::take_snapshot().
 *
 * Written atomically (write to .tmp then rename) to `snapshot.bin` in the WAL
 * directory. On startup, if a valid snapshot is found, WAL replay begins from
 * the snapshot's WAL anchor rather than from segment 0.
 *
 * Layout (48 bytes, no implicit padding):
 *   magic(4) | version(4) | last_seq_no(8) | record_count(8) |
 *   wal_segment(8) | wal_offset(8) | checksum(4) | filler(4)
 *
 * checksum = CRC-32C over the first 40 bytes (everything before checksum).
 */
struct WalSnapshotHeader {
    uint32_t magic;        ///< Must equal Wal::snapshot_magic.
    uint32_t version;      ///< Must equal Wal::snapshot_version.
    int64_t last_seq_no;   ///< Highest seq_no committed when snapshot was taken.
    uint64_t record_count; ///< Total records committed when snapshot was taken.
    uint64_t wal_segment;  ///< WalWriter::current_position().segment at snapshot time.
    uint64_t wal_offset;   ///< WalWriter::current_position().offset at snapshot time.
    uint32_t checksum;     ///< CRC-32C over the 40 bytes above.
    uint32_t filler;       ///< Reserved; always zero.
};
static_assert(sizeof(WalSnapshotHeader) == 48, "WalSnapshotHeader must be 48 bytes");

/**
 * @brief Application write-ahead log built on WalWriter / WalReader.
 *
 * Extends the framework's generic WAL with the application-level payload
 * format and snapshot management. Used by both the sequencer and MEP.
 *
 * Payload format stored in each WAL entry:
 *   [ wall_time_ns (int64_t, 8 bytes) | pdu_id (int16_t, 2 bytes) | PDU payload bytes ]
 *
 * wall_time_ns is the wall time (nanoseconds since the Unix epoch) at which the
 * leader sequenced the record. It is identical to the sequenced_at field stamped
 * on the NOS/OCR PDU forwarded to the matching engine, enabling exact timestamp
 * reconstruction during WAL replay.
 *
 * The framework WalEntryHeader carries seq_no as `record_id`; pdu_id travels
 * in the application payload so the framework header remains generic.
 *
 * Threading: single-writer at any given time.
 */
class Wal {
  public:
    static constexpr uint32_t snapshot_magic = 0xC0DEBA5EU;
    static constexpr uint32_t snapshot_version = 1;

    /**
     * @brief Callback invoked once per replayed WAL record during open().
     *
     * @param seq_no       Sequence number stamped by the sequencer.
     * @param pdu_id       DSL message type identifier.
     * @param payload      Pointer to the raw PDU payload bytes (valid only during this call).
     * @param payload_size Number of PDU payload bytes (excludes the header prefix).
     * @param wall_time_ns Wall time at which the leader sequenced this record (nanoseconds
     *                     since the Unix epoch).
     * @param leader_epoch The epoch of the leadership that numbered the record, or zero.
     */
    using ReplayCallback =
        std::function<void(int64_t seq_no, int16_t pdu_id, const uint8_t* payload, size_t payload_size, int64_t wall_time_ns, int32_t leader_epoch)>;

    ~Wal() = default;

    Wal() = default;

    Wal(const Wal&) = delete;
    Wal& operator=(const Wal&) = delete;

    /**
     * @brief The smallest segment that can hold a record of a given size, with what the WAL stores around it.
     *
     * A configuration loader uses it to refuse, at start-up, a segment size too small for the largest record the component
     * can write. Otherwise append() throws when the first such record is written, which may be in the middle of a trading day.
     *
     * @param[in] largest_record The size in bytes of the largest record that will be given to append().
     * @return The segment size in bytes.
     */
    [[nodiscard]] static size_t smallest_segment_size_for(size_t largest_record);

    /**
     * @brief Opens (or creates) the WAL and replays any uncommitted records.
     *
     * Loads the snapshot (if present), replays post-snapshot WAL entries to
     * recover committed state, then opens the writer at the correct resume
     * position. For each replayed entry `replay_callback` is invoked (if provided).
     *
     * @param[in] directory    Directory for segment files. Created if absent.
     * @param[in] segment_size Pre-allocation size of each segment in bytes.
     * @param[in] replay_callback    Optional callback invoked per replayed record.
     * @param[in] open_mode    WalOpenMode::UseSnapshot (default) uses the snapshot
     *                         anchor for crash-recovery. WalOpenMode::IgnoreSnapshot
     *                         replays every record from segment 0; ReplicatedWal uses it, to see every record of the day.
     * @return Highest seq_no found during replay, or 0 if the WAL was empty.
     *         Raises PubSubItcException on I/O failure.
     */
    int64_t open(const std::string& directory, size_t segment_size, ReplayCallback replay_callback = nullptr,
                 WalOpenMode open_mode = WalOpenMode{WalOpenMode::UseSnapshot});

    /**
     * @brief Appends one record to the WAL.
     *
     * What is stored is described in WalEntryContents.hpp, which also reads it back. The framework
     * WalWriter handles segmentation, mmap, and CRC.
     *
     * @param[in] seq_no       Stamped sequence number (stored as record_id).
     * @param[in] pdu_id       DSL message type.
     * @param[in] payload      Raw inbound PDU payload bytes.
     * @param[in] size         Number of payload bytes.
     * @param[in] wall_time_ns Wall time at which this record is being sequenced.
     * @param[in] leader_epoch The epoch of the leadership that numbered the record, or zero where there is none.
     */
    void append(int64_t seq_no, int16_t pdu_id, const uint8_t* payload, int size, int64_t wall_time_ns, int32_t leader_epoch);

    /**
     * @brief Writes a snapshot then deletes superseded WAL segments.
     *
     * Captures last_seq_no, record_count, and the current WalWriter position.
     * Written atomically via write-to-tmp-then-rename.
     * Raises PubSubItcException on I/O failure.
     */
    // Record where the log has reached. This does NOT delete anything.
    //
    // It used to unlink every segment before the current one, which is how the log came to
    // retain about thirty seconds of history while claiming fifty million records. A component
    // recovering from a checkpoint asks for everything after the position it holds, and that
    // deletion is what made the answer unavailable -- silently, and worse the busier the venue
    // was. Discarding history is truncate_below()'s job, and it takes the position below which
    // nothing will be asked for; a snapshot has no idea what that is.
    void take_snapshot();

    /**
     * @brief Reclaim disk by deleting WAL segments fully consumed by all subscribers.
     *
     * Deletes every segment that contains only records with seq_no < safe_seq_no --
     * i.e. records every subscriber has already acknowledged. The segment holding the
     * first record at/after safe_seq_no, and everything after it, is kept. A no-op if
     * nothing can be reclaimed.
     *
     * Safe to call while subscribers are streaming: their read cursors are at or above
     * safe_seq_no, so no segment they still need is removed (and an unlink of a segment
     * a cursor still has mmap'd is harmless -- the mapping stays valid until unmapped).
     *
     * @param[in] safe_seq_no The lowest seq_no any subscriber still needs.
     */
    void truncate_below(int64_t safe_seq_no);

    /**
     * @brief Discard every record after @p seq_no, so that the next record appended follows it.
     *
     * Used by a sequencer follower whose log holds records its leader does not, or that follow a gap,
     * before it writes the records its leader sends it (docs/availability/follower_log_repair.md).
     * Everything after the record in its segment is overwritten with zeros, so that a reader stops
     * there and no older entry beyond it can be read again once new records are appended; every later
     * segment is deleted; and the snapshot is removed, because it may point beyond the new end. The
     * writer is reopened after the record.
     *
     * When @p seq_no is zero and the log has lost its first segment file, as a log whose first record
     * is not record 1 may have, there is nothing to zero, and the first segment is created afresh.
     *
     * @param[in] seq_no The last record to keep, or zero to keep none. Must be in the log.
     */
    void truncate_after(int64_t seq_no);

    /**
     * @brief Where to start reading to reach record @p seq_no without reading the log from its start.
     *
     * The start of the last segment whose first record is numbered @p seq_no or below, found by
     * reading only the first entry of each segment. Records are numbered in rising order through the
     * segments, so the record, if the log holds it, is in that segment or a later one.
     */
    [[nodiscard]] WalPosition scan_start_for(int64_t seq_no) const;

    /**
     * @brief The numbers of the log's segment files, in ascending order.
     *
     * For a reader that reads one segment at a time with WalReader::replay_segment, such as one that
     * works backwards from the newest. A segment created ahead of the writer is included, and holds
     * nothing until the writer reaches it.
     */
    [[nodiscard]] std::vector<uint64_t> segments_on_disk() const {
        return segment_numbers();
    }

    /// The path of segment file @p segment.
    [[nodiscard]] std::string segment_path(uint64_t segment) const {
        return segment_path_for_delete(segment);
    }

    /// The sequence number of the first record the log holds, or zero if it holds none.
    [[nodiscard]] int64_t first_seq_no() const;

    /**
     * @brief The wall time stored with the first record the log holds, or nothing if it holds none.
     *
     * Read from the start of the earliest segment, as first_seq_no is: one small read, not a scan of
     * the log. The sequencer takes the trading date from it.
     */
    [[nodiscard]] std::optional<int64_t> first_wall_time_ns() const;

    /**
     * @brief The contents of the first entry the log holds, as WalReader delivers them, or nothing if it holds none.
     *
     * Read from the start of the earliest segment, as first_wall_time_ns is; read_wal_entry_contents() reads what it
     * holds. The entry's checksum is not checked. A component reads it on starting to learn which trading day the log
     * belongs to.
     */
    [[nodiscard]] std::optional<std::vector<uint8_t>> first_entry() const;

    /**
     * @brief The position just after the last record written: where the next record will begin.
     *
     * A reader on another thread that never reads at or past this position reads only records that are
     * completely written. See WalFollowingPositions, which publishes it.
     */
    [[nodiscard]] WalPosition write_position() const {
        return writer_.current_position();
    }

    [[nodiscard]] size_t record_count() const {
        return record_count_;
    }
    [[nodiscard]] int64_t last_seq_no() const {
        return last_seq_no_;
    }

    /**
     * @brief Says which processors the log's segment-preparing helper thread may run on.
     *
     * @param[in] cores Processors the helper may use. Empty leaves it wherever it lands.
     *
     * Must be called before open(), which starts the helper. A component with a CPU layout
     * should pass the background processors: the helper inherits the mask of whichever thread
     * opens the log, which is a hot-path thread, and it has no business on a hot-path
     * processor. See WalWriter::set_helper_cores().
     */
    void set_helper_cores(const std::vector<CpuId>& cores) {
        writer_.set_helper_cores(cores);
    }

    [[nodiscard]] bool is_open() const {
        return writer_.is_open();
    }

    /// The directory the WAL was opened in; empty before open().
    [[nodiscard]] const std::string& directory() const {
        return directory_;
    }

    /**
     * @brief How many segments the writer created itself rather than adopting a prepared one.
     *
     * Expected to be one, for the first segment, which nothing can prepare in advance. A rising
     * count means preparation is not keeping pace with appends. See WalWriter.
     */
    [[nodiscard]] uint64_t segments_filled_inline() const {
        return writer_.segments_filled_inline();
    }

    /// How many segments the log's helper keeps ready ahead of the one being written; at least one. Before
    /// open(). See WalWriter::set_segments_kept_ready() and docs/durability/keeping_segments_ready.md.
    void set_segments_kept_ready(size_t count) {
        writer_.set_segments_kept_ready(count);
    }

    /// Has the log's helper thread sync it to disk every @p interval, which must be above zero; false when there is no
    /// helper to do it. On the writing thread. See WalWriter::sync_to_disk_every().
    bool sync_to_disk_every(std::chrono::milliseconds interval) {
        return writer_.sync_to_disk_every(interval);
    }

    /// Stops the helper syncing the log to disk at an interval. On the writing thread. See WalWriter::stop_syncing_to_disk().
    void stop_syncing_to_disk() {
        writer_.stop_syncing_to_disk();
    }

    /// How many syncs the helper has finished, and since the last call the slowest and the first failure. On the
    /// writing thread. See WalWriter::sync_report().
    [[nodiscard]] WalWriter::SyncReport sync_report() {
        return writer_.sync_report();
    }

    /// Where the log says it had to make a segment on the writing thread, or found a short segment when
    /// opened; the owner logs it at Warning. Before open(). See WalWriter::set_warning_sink().
    void set_warning_sink(std::function<void(const std::string&)> sink) {
        writer_.set_warning_sink(std::move(sink));
    }

  private:
    static constexpr size_t snapshot_checksum_offset = 40;

    [[nodiscard]] std::string snapshot_path() const;
    [[nodiscard]] std::string segment_path_for_delete(uint64_t seg_num) const;
    bool load_snapshot(WalPosition& out_position);
    void delete_segments_before(uint64_t seg_num) const;
    void delete_segments_after(uint64_t seg_num) const;
    // Writes zeros over segment file @p fd, named @p segment, from @p from_offset to its end, and syncs it to disk.
    void zero_from(int fd, const std::string& segment, size_t from_offset) const;
    [[nodiscard]] std::vector<uint64_t> segment_numbers() const;

    std::string directory_;
    size_t segment_size_{0};

    WalWriter writer_;

    size_t record_count_{0};
    int64_t last_seq_no_{0};
};

} // namespaces

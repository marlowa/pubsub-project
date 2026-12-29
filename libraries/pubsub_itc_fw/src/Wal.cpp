// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <pubsub_itc_fw/Wal.hpp>

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <optional>
#include <string>
#include <vector>

#include <fmt/format.h>

#include <dirent.h>
#include <fcntl.h>
#include <sys/types.h>
#include <unistd.h>

#include <pubsub_itc_fw/Crc32c.hpp>
#include <pubsub_itc_fw/PreconditionAssertion.hpp>
#include <pubsub_itc_fw/PubSubItcException.hpp>
#include <pubsub_itc_fw/StringUtils.hpp>
#include <pubsub_itc_fw/WalCursor.hpp>
#include <pubsub_itc_fw/WalEntryChecks.hpp>
#include <pubsub_itc_fw/WalEntryContents.hpp>
#include <pubsub_itc_fw/WalPosition.hpp>
#include <pubsub_itc_fw/WalReader.hpp>

namespace pubsub_itc_fw {

std::string Wal::snapshot_path() const {
    return directory_ + "/snapshot.bin";
}

std::string Wal::segment_path_for_delete(uint64_t seg_num) const {
    return directory_ + fmt::format("/wal_{:06}.log", seg_num);
}

size_t Wal::smallest_segment_size_for(size_t largest_record) {
    // WalWriter puts its own header before each entry and a checksum after it, and Wal puts its header before the record.
    return sizeof(wal_entry_checks::EntryHeader) + wal_entry_header_size + largest_record + sizeof(uint32_t);
}

int64_t Wal::open(const std::string& directory, size_t segment_size, ReplayCallback replay_callback, WalOpenMode open_mode) {
    directory_ = directory;
    segment_size_ = segment_size;

    WalPosition anchor{0, 0};
    if (open_mode == WalOpenMode::UseSnapshot) {
        load_snapshot(anchor);
    }

    WalReader::EntryCallback entry_callback;
    if (replay_callback) {
        entry_callback = [this, &replay_callback](int64_t record_id, const void* payload, size_t size) {
            const std::optional<WalEntryContents> contents = read_wal_entry_contents(payload, size);
            if (!contents.has_value()) {
                return;
            }

            ++record_count_;
            last_seq_no_ = record_id;

            replay_callback(record_id, contents->pdu_id, contents->bytes, contents->size, contents->wall_time_ns, contents->leader_epoch);
        };
    } else {
        entry_callback = [this](int64_t record_id, const void* /*payload*/, size_t /*size*/) {
            ++record_count_;
            last_seq_no_ = record_id;
        };
    }

    const WalPosition end = WalReader::replay(directory_, anchor, entry_callback);

    writer_.open(directory_, segment_size_, end);

    return last_seq_no_;
}

bool Wal::load_snapshot(WalPosition& out_position) {
    const std::string path = snapshot_path();

    const int fd = ::open(path.c_str(), O_RDONLY);
    if (fd < 0) {
        if (errno == ENOENT) {
            return false;
        }
        throw PubSubItcException("Wal: load_snapshot open(" + path + "): " + StringUtils::get_errno_string());
    }

    WalSnapshotHeader header{};
    const ssize_t n = ::read(fd, &header, sizeof(header));
    ::close(fd);

    if (n != static_cast<ssize_t>(sizeof(header))) {
        return false;
    }
    if (header.magic != snapshot_magic || header.version != snapshot_version) {
        return false;
    }

    Crc32c crc;
    crc.feed(&header, snapshot_checksum_offset);
    if (crc.finalize() != header.checksum) {
        return false;
    }

    last_seq_no_ = header.last_seq_no;
    record_count_ = static_cast<size_t>(header.record_count);
    out_position = {header.wal_segment, header.wal_offset};
    return true;
}

void Wal::take_snapshot() {
    const WalPosition position = writer_.current_position();

    WalSnapshotHeader header{};
    header.magic = snapshot_magic;
    header.version = snapshot_version;
    header.last_seq_no = last_seq_no_;
    header.record_count = static_cast<uint64_t>(record_count_);
    header.wal_segment = position.segment;
    header.wal_offset = position.offset;
    header.filler = 0;

    Crc32c crc;
    crc.feed(&header, snapshot_checksum_offset);
    header.checksum = crc.finalize();

    const std::string tmp = snapshot_path() + ".tmp";
    const std::string final_path = snapshot_path();

    const int fd = ::open(tmp.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) {
        throw PubSubItcException("Wal: take_snapshot open(" + tmp + "): " + StringUtils::get_errno_string());
    }

    const ssize_t written = ::write(fd, &header, sizeof(header));
    ::close(fd);

    if (written != static_cast<ssize_t>(sizeof(header))) {
        throw PubSubItcException("Wal: take_snapshot write to " + tmp + " incomplete");
    }

    if (::rename(tmp.c_str(), final_path.c_str()) != 0) {
        throw PubSubItcException("Wal: take_snapshot rename(" + tmp + " -> " + final_path + "): " + StringUtils::get_errno_string());
    }
}

void Wal::append(int64_t seq_no, int16_t pdu_id, const uint8_t* payload, int size, int64_t wall_time_ns, int32_t leader_epoch) {
    // The entry header and the caller's bytes go to the writer as two pieces, and it copies each straight into the
    // mapped segment, so a record is copied once and nothing is allocated whatever its size (principle F5).
    uint8_t entry_header[wal_entry_header_size];
    write_wal_entry_header(entry_header, wall_time_ns, leader_epoch, pdu_id);

    writer_.append(seq_no, entry_header, wal_entry_header_size, payload, static_cast<size_t>(size));

    last_seq_no_ = seq_no;
    ++record_count_;
}

void Wal::truncate_below(int64_t safe_seq_no) {
    // Find the segment holding the first record at/after safe_seq_no; every segment
    // before it contains only already-consumed records and can be deleted.
    WalCursor cursor;
    cursor.open(directory_, WalPosition{0, 0});
    int64_t record_id = 0;
    const uint8_t* payload = nullptr;
    size_t size = 0;
    while (cursor.read_next(record_id, payload, size)) {
        if (record_id >= safe_seq_no) {
            // position().segment is the segment this record lives in (the offset has
            // advanced past the record but not yet rolled to the next segment).
            delete_segments_before(cursor.position().segment);
            return;
        }
    }
    // No record at/after safe_seq_no: everything is consumed but nothing is safe to
    // reclaim yet (the current segment is still being written), so leave it.
}

void Wal::truncate_after(int64_t seq_no) {
    if (seq_no < 0 || seq_no > last_seq_no_) {
        throw PreconditionAssertion(fmt::format("Wal::truncate_after: record {} is not in a log whose last record is {}", seq_no, last_seq_no_), __FILE__,
                                    __LINE__);
    }
    if (seq_no == last_seq_no_) {
        return;
    }

    // Where the record to keep ends, and how many records follow it. Reading starts at the segment
    // that holds the record, not at the start of the log.
    WalPosition end{0, 0};
    size_t discarded = record_count_;
    if (seq_no > 0) {
        WalCursor cursor;
        cursor.open(directory_, scan_start_for(seq_no));
        int64_t record_id = 0;
        const uint8_t* payload = nullptr;
        size_t size = 0;
        bool found = false;
        while (cursor.read_next(record_id, payload, size)) {
            if (record_id == seq_no) {
                end = cursor.position();
                found = true;
                break;
            }
        }
        if (!found) {
            throw PubSubItcException(fmt::format("Wal::truncate_after: record {} was not found in {}", seq_no, directory_));
        }
        discarded = 0;
        while (cursor.read_next(record_id, payload, size)) {
            ++discarded;
        }
    }

    writer_.close();

    // Zero the rest of the segment the record ends in. Zeroing only the next entry's header would not
    // do: a record appended later could end part way through an older entry, and an older entry
    // after that could then be read as if it followed.
    //
    // When no record is kept, the records end at the start of the first segment, and a log that has
    // lost its first segment file has no such file. There is then nothing to zero: the writer creates
    // the segment afresh, filled with zeros, when it is reopened below.
    const std::string segment = segment_path_for_delete(end.segment);
    const int fd = ::open(segment.c_str(), O_WRONLY | O_CLOEXEC);
    if (fd < 0 && (errno != ENOENT || seq_no != 0)) {
        throw PubSubItcException("Wal::truncate_after: open(" + segment + "): " + StringUtils::get_errno_string());
    }
    if (fd >= 0) {
        zero_from(fd, segment, end.offset);
    }

    delete_segments_after(end.segment);
    ::unlink(snapshot_path().c_str());

    last_seq_no_ = seq_no;
    record_count_ = discarded > record_count_ ? 0 : record_count_ - discarded;
    writer_.open(directory_, segment_size_, end);
}

void Wal::zero_from(int fd, const std::string& segment, size_t from_offset) const {
    std::vector<uint8_t> zeros(64 * 1024, 0);
    for (size_t offset = from_offset; offset < segment_size_;) {
        const size_t chunk = std::min(zeros.size(), segment_size_ - offset);
        const ssize_t written = ::pwrite(fd, zeros.data(), chunk, static_cast<off_t>(offset));
        if (written < 0) {
            if (errno == EINTR) {
                continue;
            }
            const std::string reason = StringUtils::get_errno_string();
            ::close(fd);
            throw PubSubItcException(fmt::format("Wal::truncate_after: pwrite({}): {}", segment, reason));
        }
        offset += static_cast<size_t>(written);
    }
    ::fsync(fd);
    ::close(fd);
}

WalPosition Wal::scan_start_for(int64_t seq_no) const {
    // Records are numbered in rising order through the segments, and the segments on disk are numbered without
    // gaps up to the one being written, so the segment wanted is found by a binary search on each segment's first
    // record, reading one header for each step. A day's WAL holds thousands of segments, and reading the first
    // header of each in turn would take tens of milliseconds on the thread that calls this.
    //
    // A segment comes before the one wanted when it does not exist (the log lost it from its start) or its first
    // record is numbered seq_no or below. It comes after when its first record is numbered above seq_no, or it
    // holds no record yet. That divides the segments into those before and those after, in that order.
    const auto comes_before = [this, seq_no](uint64_t segment) {
        const int fd = ::open(segment_path_for_delete(segment).c_str(), O_RDONLY | O_CLOEXEC);
        if (fd < 0) {
            return true;
        }
        // The first entry's header: magic (4 bytes), payload size (4), record id (8), reserved (8).
        std::array<uint8_t, 24> header{};
        const ssize_t got = ::pread(fd, header.data(), header.size(), 0);
        ::close(fd);
        uint32_t magic = 0;
        int64_t record_id = 0;
        std::memcpy(&magic, header.data(), sizeof(magic));
        std::memcpy(&record_id, header.data() + 8, sizeof(record_id));
        return got == static_cast<ssize_t>(header.size()) && magic == WalWriter::entry_magic && record_id <= seq_no;
    };
    const uint64_t last = writer_.current_position().segment;
    if (!comes_before(0)) {
        return WalPosition{0, 0};
    }
    // The last segment that comes before, between low (which does) and last.
    uint64_t low = 0;
    uint64_t high = last;
    while (low < high) {
        const uint64_t middle = low + (high - low + 1) / 2;
        if (comes_before(middle)) {
            low = middle;
        } else {
            high = middle - 1;
        }
    }
    // A segment that does not exist holds no record, so the search found none at or below seq_no: start at the
    // start of the log, wherever that is.
    if (::access(segment_path_for_delete(low).c_str(), F_OK) != 0) {
        return WalPosition{0, 0};
    }
    return WalPosition{low, 0};
}

int64_t Wal::first_seq_no() const {
    for (const uint64_t segment : segment_numbers()) {
        const int fd = ::open(segment_path_for_delete(segment).c_str(), O_RDONLY | O_CLOEXEC);
        if (fd < 0) {
            continue;
        }
        // The first entry's header: magic (4 bytes), payload size (4), record id (8), reserved (8).
        std::array<uint8_t, 24> header{};
        const ssize_t got = ::pread(fd, header.data(), header.size(), 0);
        ::close(fd);
        uint32_t magic = 0;
        int64_t record_id = 0;
        std::memcpy(&magic, header.data(), sizeof(magic));
        std::memcpy(&record_id, header.data() + 8, sizeof(record_id));
        if (got == static_cast<ssize_t>(header.size()) && magic == WalWriter::entry_magic) {
            return record_id;
        }
    }
    return 0;
}

std::optional<int64_t> Wal::first_wall_time_ns() const {
    for (const uint64_t segment : segment_numbers()) {
        const int fd = ::open(segment_path_for_delete(segment).c_str(), O_RDONLY | O_CLOEXEC);
        if (fd < 0) {
            continue;
        }
        // The first entry's header, as first_seq_no reads it, followed by the start of its payload, where Wal::append
        // stores the wall time (WalEntryContents).
        std::array<uint8_t, 24 + sizeof(int64_t)> header{};
        const ssize_t got = ::pread(fd, header.data(), header.size(), 0);
        ::close(fd);
        uint32_t magic = 0;
        uint32_t payload_size = 0;
        int64_t wall_time_ns = 0;
        std::memcpy(&magic, header.data(), sizeof(magic));
        std::memcpy(&payload_size, header.data() + 4, sizeof(payload_size));
        std::memcpy(&wall_time_ns, header.data() + 24, sizeof(wall_time_ns));
        if (got == static_cast<ssize_t>(header.size()) && magic == WalWriter::entry_magic && payload_size >= wal_entry_header_size) {
            return wall_time_ns;
        }
    }
    return std::nullopt;
}

std::optional<std::vector<uint8_t>> Wal::first_entry() const {
    for (const uint64_t segment : segment_numbers()) {
        const int fd = ::open(segment_path_for_delete(segment).c_str(), O_RDONLY | O_CLOEXEC);
        if (fd < 0) {
            continue;
        }
        // The entry's header, as first_seq_no reads it: its magic and the size of what follows the header.
        std::array<uint8_t, 24> header{};
        uint32_t magic = 0;
        uint32_t payload_size = 0;
        const bool header_read = ::pread(fd, header.data(), header.size(), 0) == static_cast<ssize_t>(header.size());
        std::memcpy(&magic, header.data(), sizeof(magic));
        std::memcpy(&payload_size, header.data() + 4, sizeof(payload_size));
        if (!header_read || magic != WalWriter::entry_magic || payload_size < wal_entry_header_size) {
            ::close(fd);
            continue;
        }
        std::vector<uint8_t> contents(payload_size);
        const bool contents_read = ::pread(fd, contents.data(), contents.size(), sizeof(header)) == static_cast<ssize_t>(contents.size());
        ::close(fd);
        if (contents_read) {
            return contents;
        }
    }
    return std::nullopt;
}

std::vector<uint64_t> Wal::segment_numbers() const {
    std::vector<uint64_t> numbers;
    DIR* dir = ::opendir(directory_.c_str());
    if (dir == nullptr) {
        return numbers;
    }
    while (const dirent* entry = ::readdir(dir)) {
        const std::optional<uint64_t> number = segment_number_from_file_name(entry->d_name);
        if (number.has_value()) {
            numbers.push_back(*number);
        }
    }
    ::closedir(dir);
    std::sort(numbers.begin(), numbers.end());
    return numbers;
}

void Wal::delete_segments_after(uint64_t seg_num) const {
    for (const uint64_t segment : segment_numbers()) {
        if (segment > seg_num) {
            ::unlink(segment_path_for_delete(segment).c_str());
        }
    }
}

void Wal::delete_segments_before(uint64_t seg_num) const {
    for (uint64_t i = 0; i < seg_num; ++i) {
        ::unlink(segment_path_for_delete(i).c_str());
    }
}

} // namespaces

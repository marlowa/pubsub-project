// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <pubsub_itc_fw/MappedRecordRing.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#include <pubsub_itc_fw/ExclusiveUse.hpp>
#include <pubsub_itc_fw/PreconditionAssertion.hpp>
#include <pubsub_itc_fw/PubSubItcException.hpp>
#include <pubsub_itc_fw/StringUtils.hpp>

namespace pubsub_itc_fw {

namespace {
constexpr uint32_t ring_magic = 0x52494E47U; // "RING"
constexpr uint32_t ring_version = 1;
constexpr size_t page_size = 4096;
constexpr size_t header_bytes = page_size;
constexpr uint32_t kind_record = 1;
constexpr uint32_t kind_filler = 2; // fills the space at the end of the ring that a record did not fit into

size_t whole_records(size_t bytes) {
    return (bytes + MappedRecordRing::record_alignment_bytes - 1) & ~(MappedRecordRing::record_alignment_bytes - 1);
}
} // namespaces

// Positions are counted in bytes from the first record ever written to the ring, and never go back: the byte at a
// position is at that position modulo the capacity. So a record's position also says whether it can still be held.
struct MappedRecordRing::Header {
    uint32_t magic;
    uint32_t version;
    uint32_t record_format;
    uint32_t unused;
    uint64_t capacity_bytes;
    // Where the newest complete record ends. Written after the record, so a record before it is whole.
    std::atomic<uint64_t> written_through;
    // How far the writing of the record after it is about to reach. Written before the record, so that a process that
    // dies part way through leaves a reader knowing which bytes may hold neither the old records nor the new one.
    std::atomic<uint64_t> writing_through;
    std::atomic<int64_t> owner_values[owner_value_count];
};

// Before each record. Its length follows it, in the record's last eight bytes.
struct MappedRecordRing::RecordHeader {
    uint64_t position;
    int64_t key;
    uint32_t size;
    uint32_t kind;
};

MappedRecordRing::~MappedRecordRing() {
    close();
}

MappedRecordRing::Header* MappedRecordRing::header() {
    return static_cast<Header*>(base_);
}

const MappedRecordRing::Header* MappedRecordRing::header() const {
    return static_cast<const Header*>(base_);
}

uint8_t* MappedRecordRing::at(uint64_t position) {
    return static_cast<uint8_t*>(base_) + header_bytes + (position % capacity_bytes_);
}

const uint8_t* MappedRecordRing::at(uint64_t position) const {
    return static_cast<const uint8_t*>(base_) + header_bytes + (position % capacity_bytes_);
}

size_t MappedRecordRing::largest_record_bytes() const {
    return capacity_bytes_ / 4 - record_overhead_bytes;
}

void MappedRecordRing::check_existing_header(int fd, const std::string& path, size_t capacity_bytes, uint32_t record_format) {
    // Read from the file rather than through a mapping, so that nothing about a file that is refused changes.
    std::array<uint8_t, sizeof(Header)> bytes{};
    const ssize_t got = ::pread(fd, bytes.data(), bytes.size(), 0);
    if (got < 0) {
        throw PubSubItcException("MappedRecordRing: reading the header of " + path + ": " + StringUtils::get_errno_string());
    }
    if (static_cast<size_t>(got) < bytes.size()) {
        throw PubSubItcException("MappedRecordRing: " + path + " is not a ring this understands: it holds " + std::to_string(got) +
                                 " byte(s), fewer than a ring's header");
    }
    uint32_t found_magic = 0;
    uint32_t found_version = 0;
    uint32_t found_format = 0;
    uint64_t found_capacity = 0;
    std::memcpy(&found_magic, bytes.data() + offsetof(Header, magic), sizeof(found_magic));
    std::memcpy(&found_version, bytes.data() + offsetof(Header, version), sizeof(found_version));
    std::memcpy(&found_format, bytes.data() + offsetof(Header, record_format), sizeof(found_format));
    std::memcpy(&found_capacity, bytes.data() + offsetof(Header, capacity_bytes), sizeof(found_capacity));
    if (found_magic != ring_magic) {
        throw PubSubItcException("MappedRecordRing: " + path + " is not a ring this understands: it begins " + std::to_string(found_magic) +
                                 " where a ring begins " + std::to_string(ring_magic));
    }
    if (found_version != ring_version || found_format != record_format || found_capacity != capacity_bytes) {
        throw PubSubItcException("MappedRecordRing: " + path + " holds version/record format/capacity " + std::to_string(found_version) + "/" +
                                 std::to_string(found_format) + "/" + std::to_string(found_capacity) + ", and this asks for " + std::to_string(ring_version) +
                                 "/" + std::to_string(record_format) + "/" + std::to_string(capacity_bytes));
    }
}

bool MappedRecordRing::open(const std::string& path, size_t capacity_bytes, uint32_t record_format) {
    if (capacity_bytes == 0 || capacity_bytes % record_alignment_bytes != 0) {
        throw PreconditionAssertion("MappedRecordRing: the capacity must be a non-zero whole number of " + std::to_string(record_alignment_bytes) +
                                        " bytes, and is " + std::to_string(capacity_bytes),
                                    __FILE__, __LINE__);
    }
    capacity_bytes_ = capacity_bytes;
    mapped_size_ = (header_bytes + capacity_bytes + page_size - 1) & ~(page_size - 1);

    struct stat st {};
    const bool existed = ::stat(path.c_str(), &st) == 0 && st.st_size > 0;

    // Before anything in the file is changed.
    auto exclusive_use = std::make_unique<ExclusiveUse>(path);
    const int fd = ::open(path.c_str(), O_RDWR | O_CREAT, 0644);
    if (fd < 0) {
        throw PubSubItcException("MappedRecordRing: open(" + path + "): " + StringUtils::get_errno_string());
    }
    if (existed) {
        try {
            check_existing_header(fd, path, capacity_bytes, record_format);
        } catch (...) {
            ::close(fd);
            throw;
        }
    }
    if (::ftruncate(fd, static_cast<off_t>(mapped_size_)) != 0) {
        const std::string reason = StringUtils::get_errno_string();
        ::close(fd);
        throw PubSubItcException("MappedRecordRing: ftruncate(" + path + "): " + reason);
    }
    base_ = ::mmap(nullptr, mapped_size_, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    ::close(fd);
    if (base_ == MAP_FAILED) {
        base_ = nullptr;
        throw PubSubItcException("MappedRecordRing: mmap(" + path + "): " + StringUtils::get_errno_string());
    }
    exclusive_use_ = std::move(exclusive_use);
    if (existed) {
        return true;
    }
    Header* ring_header = header();
    ring_header->magic = ring_magic;
    ring_header->version = ring_version;
    ring_header->record_format = record_format;
    ring_header->unused = 0;
    ring_header->capacity_bytes = capacity_bytes;
    ring_header->written_through.store(0, std::memory_order_relaxed);
    ring_header->writing_through.store(0, std::memory_order_relaxed);
    for (std::atomic<int64_t>& value : ring_header->owner_values) {
        value.store(0, std::memory_order_relaxed);
    }
    return false;
}

void MappedRecordRing::close() {
    if (base_ != nullptr) {
        ::munmap(base_, mapped_size_);
        base_ = nullptr;
    }
    exclusive_use_.reset();
    mapped_size_ = 0;
}

void MappedRecordRing::warm() const {
    // Writes rather than reads, for the reason given in MappedSlotStore::warm(): a read of a hole in a new file allocates
    // nothing, and the first write to each page would then be paid on the path that writes records.
    volatile uint8_t* p = static_cast<uint8_t*>(base_);
    for (size_t offset = 0; offset < mapped_size_; offset += page_size) {
        p[offset] = p[offset];
    }
}

int MappedRecordRing::lock_in_memory() const {
    if (::mlock(base_, mapped_size_) != 0) {
        return errno;
    }
    return 0;
}

void MappedRecordRing::write_frame(uint64_t position, int64_t key, uint32_t size, uint32_t kind, size_t total) {
    static_assert(sizeof(RecordHeader) + sizeof(uint64_t) == record_overhead_bytes, "a record's header and the length after it must be record_overhead_bytes");
    const RecordHeader record_header{position, key, size, kind};
    std::memcpy(at(position), &record_header, sizeof(record_header));
    const uint64_t length = total;
    std::memcpy(at(position + total - sizeof(length)), &length, sizeof(length));
}

bool MappedRecordRing::append(int64_t key, const uint8_t* first, size_t first_size, const uint8_t* second, size_t second_size) {
    const size_t size = first_size + second_size;
    if (size > largest_record_bytes()) {
        return false;
    }
    Header* ring_header = header();
    const size_t total = whole_records(size + record_overhead_bytes);
    uint64_t position = ring_header->written_through.load(std::memory_order_relaxed);
    // A record never runs past the end of the ring, so that it can be read in one piece: the space left is filled, and
    // the record starts again at the beginning. The space left is a whole number of records, so it holds a filler.
    const size_t left_before_end = capacity_bytes_ - (position % capacity_bytes_);
    const size_t filler = left_before_end < total ? left_before_end : 0;
    // Never lowered. After a death part way through a record, the bytes that record may have written reach further than
    // this record will, and the reader must go on distrusting the oldest records those bytes may have written over.
    const uint64_t reach = position + filler + total;
    if (reach > ring_header->writing_through.load(std::memory_order_relaxed)) {
        ring_header->writing_through.store(reach, std::memory_order_release);
    }
    if (filler != 0) {
        write_frame(position, 0, static_cast<uint32_t>(filler - record_overhead_bytes), kind_filler, filler);
        position += filler;
    }
    write_frame(position, key, static_cast<uint32_t>(size), kind_record, total);
    uint8_t* bytes = at(position) + sizeof(RecordHeader);
    if (first_size != 0) {
        std::memcpy(bytes, first, first_size);
    }
    if (second_size != 0) {
        std::memcpy(bytes + first_size, second, second_size);
    }
    ring_header->written_through.store(position + total, std::memory_order_release);
    return true;
}

bool MappedRecordRing::has_written_over() const {
    const Header* ring_header = header();
    return std::max(ring_header->written_through.load(std::memory_order_acquire), ring_header->writing_through.load(std::memory_order_acquire)) >
           capacity_bytes_;
}

std::vector<MappedRecordRing::HeldRecord> MappedRecordRing::held_records() const {
    const Header* ring_header = header();
    const uint64_t newest_end = ring_header->written_through.load(std::memory_order_acquire);
    // The bytes up to writing_through may have been written by a record that was never finished, over the oldest records,
    // so a record that begins less than one capacity before that point may be damaged.
    const uint64_t reached = std::max(newest_end, ring_header->writing_through.load(std::memory_order_acquire));
    const uint64_t oldest_whole = reached > capacity_bytes_ ? reached - capacity_bytes_ : 0;

    std::vector<uint64_t> starts;
    uint64_t end = newest_end;
    while (end > oldest_whole) {
        uint64_t length = 0;
        std::memcpy(&length, at(end - sizeof(length)), sizeof(length));
        if (length < record_overhead_bytes || length > end - oldest_whole || length % record_alignment_bytes != 0) {
            break;
        }
        const uint64_t start = end - length;
        RecordHeader record_header{};
        std::memcpy(&record_header, at(start), sizeof(record_header));
        if (record_header.position != start || whole_records(record_header.size + record_overhead_bytes) != length) {
            break;
        }
        starts.push_back(start);
        end = start;
    }

    std::vector<HeldRecord> held;
    held.reserve(starts.size());
    for (auto it = starts.rbegin(); it != starts.rend(); ++it) {
        RecordHeader record_header{};
        std::memcpy(&record_header, at(*it), sizeof(record_header));
        if (record_header.kind == kind_record) {
            held.push_back(HeldRecord{record_header.key, at(*it) + sizeof(RecordHeader), record_header.size});
        }
    }
    return held;
}

void MappedRecordRing::set_owner_value(size_t index, int64_t value) {
    if (index >= owner_value_count) {
        throw PreconditionAssertion("MappedRecordRing::set_owner_value: index " + std::to_string(index) + " is not below " + std::to_string(owner_value_count),
                                    __FILE__, __LINE__);
    }
    header()->owner_values[index].store(value, std::memory_order_relaxed);
}

int64_t MappedRecordRing::owner_value(size_t index) const {
    if (index >= owner_value_count) {
        throw PreconditionAssertion("MappedRecordRing::owner_value: index " + std::to_string(index) + " is not below " + std::to_string(owner_value_count),
                                    __FILE__, __LINE__);
    }
    return header()->owner_values[index].load(std::memory_order_relaxed);
}

} // namespaces

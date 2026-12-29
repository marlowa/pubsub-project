// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include <pubsub_itc_fw/ExclusiveUse.hpp>

namespace pubsub_itc_fw {

/**
 * @brief A file, mapped into memory, holding the most recent records written to it, of any length, oldest first, in a
 *        fixed number of bytes: when it is full, each record written takes the place of the oldest.
 *
 * **What it is for.** Keeping a copy of what a component has recently sent, so that a process started again after the
 * last one died can send again what may not have arrived. The matching engine keeps its recent execution reports in one
 * (docs/availability/reports_kept_in_the_region.md).
 *
 * **What it survives.** The process dying, not the machine dying, for the same reason as MappedSlotStore: nothing here
 * flushes, because flushing on the path that writes records would cost the latency the arrangement exists to protect.
 *
 * **Writing never reads old records.** Each record is followed by its own length, so a process opening the ring again
 * finds the records by walking back from the newest, and the writer never has to read the oldest record to make room
 * for a new one. A read of the oldest record, far from where the last was written, would cost a cache miss for every
 * record written.
 *
 * **A death part way through writing a record loses that record and nothing else.** Before writing, the writer records
 * how far its writing is about to reach. A process opening the ring again trusts no record in the bytes between where
 * the last complete record ended and that point, nor any record that those bytes may have written over.
 *
 * Every number in the file is a value, never an address, because the file is mapped again wherever the operating
 * system puts it. Not thread-safe: one writer, the component that owns the records.
 */
class MappedRecordRing {
  public:
    /// The bytes the ring adds to each record: its position and key before it, its length after it.
    static constexpr size_t record_overhead_bytes = 32;

    /// Every record takes a whole number of this many bytes, so that the space left before the end of the ring is never
    /// too small to hold the record that fills it.
    static constexpr size_t record_alignment_bytes = 32;

    /// How many values of the owner's the ring's header keeps. See set_owner_value().
    static constexpr size_t owner_value_count = 4;

    ~MappedRecordRing();
    MappedRecordRing() = default;

    MappedRecordRing(const MappedRecordRing&) = delete;
    MappedRecordRing& operator=(const MappedRecordRing&) = delete;
    MappedRecordRing(MappedRecordRing&&) = delete;
    MappedRecordRing& operator=(MappedRecordRing&&) = delete;

    /**
     * @brief Opens the ring at @p path, creating it if it is not there.
     * @param[in] path           The file.
     * @param[in] capacity_bytes How many bytes of records the ring holds: a whole number of record_alignment_bytes, and
     *                           at least four times the largest record that will be written.
     * @param[in] record_format  What the owner's records mean, as a number the owner raises whenever that changes.
     *                           Written into a new ring, and compared on opening an existing one.
     * @return true when an existing ring was opened, false when one was created.
     *
     * Throws PubSubItcException when the file exists but is not a ring written with this capacity, record format and
     * version, leaving the file exactly as it was found, and when the file cannot be opened, given its length or mapped.
     * Throws PreconditionAssertion for a capacity that is zero or not a whole number of record_alignment_bytes.
     */
    bool open(const std::string& path, size_t capacity_bytes, uint32_t record_format);

    void close();

    [[nodiscard]] bool is_open() const {
        return base_ != nullptr;
    }

    [[nodiscard]] size_t capacity_bytes() const {
        return capacity_bytes_;
    }

    /// The most bytes one record may hold: a quarter of the ring, less what the ring adds to it.
    [[nodiscard]] size_t largest_record_bytes() const;

    /// How many bytes the ring maps, its header included: what lock_in_memory() locks.
    [[nodiscard]] size_t mapped_bytes() const {
        return mapped_size_;
    }

    /// Takes the delays of first use now, by writing a byte back to every page, as MappedSlotStore::warm() does.
    void warm() const;

    /// Locks every page of the mapping into memory with mlock. @return Zero, or the errno mlock failed with.
    [[nodiscard]] int lock_in_memory() const;

    /**
     * @brief Writes one record, made of @p first followed by @p second, under @p key, taking the place of the oldest
     *        records if the ring is full.
     * @param[in] key A number of the owner's, kept with the record and given back with it: the matching engine's is the
     *                command that produced the report.
     * @param[in] first The first part of the record.
     * @param[in] first_size How many bytes of @p first to write.
     * @param[in] second The second part of the record, written straight after the first; may be null when @p second_size is zero.
     * @param[in] second_size How many bytes of @p second to write.
     * @return false, writing nothing, when the record is larger than largest_record_bytes().
     *
     * Either part may be empty. Writing two parts lets an owner put a fixed header of its own before bytes it already
     * holds, without copying them together first.
     */
    bool append(int64_t key, const uint8_t* first, size_t first_size, const uint8_t* second, size_t second_size);

    /// A record held in the ring, as held_records() gives it: its bytes point into the mapping.
    struct HeldRecord {
        int64_t key{0};
        const uint8_t* bytes{nullptr};
        size_t size{0};
    };

    /**
     * @brief Every record the ring holds whole, oldest first.
     *
     * For a process that has just opened the ring, before it writes anything. It walks back from the newest record, so
     * it costs time in proportion to the records held, and allocates.
     */
    [[nodiscard]] std::vector<HeldRecord> held_records() const;

    /// Whether any record has ever been written over, so that some written to this ring are no longer held.
    [[nodiscard]] bool has_written_over() const;

    /// Keeps a value of the owner's in the ring's header, which the ring does not interpret. A new ring holds zero in
    /// each. An @p index not below owner_value_count is refused with a PreconditionAssertion.
    void set_owner_value(size_t index, int64_t value);

    /// The value last given to set_owner_value() for @p index, or zero if none ever was.
    [[nodiscard]] int64_t owner_value(size_t index) const;

  private:
    struct Header;
    struct RecordHeader;

    static void check_existing_header(int fd, const std::string& path, size_t capacity_bytes, uint32_t record_format);

    [[nodiscard]] Header* header();
    [[nodiscard]] const Header* header() const;
    [[nodiscard]] uint8_t* at(uint64_t position);
    [[nodiscard]] const uint8_t* at(uint64_t position) const;

    /// Writes a record's header and its length after it, at @p position, which is where the record begins.
    void write_frame(uint64_t position, int64_t key, uint32_t size, uint32_t kind, size_t total);

    void* base_{nullptr};
    // Held while the ring is open, so that a second copy of the program is refused.
    std::unique_ptr<ExclusiveUse> exclusive_use_;

    size_t mapped_size_{0};
    size_t capacity_bytes_{0};
};

} // namespaces

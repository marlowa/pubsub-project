// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>

#include <pubsub_itc_fw/ExclusiveUse.hpp>

namespace pubsub_itc_fw {

/**
 * @brief Fixed-size records in a memory-mapped file, outliving the process that wrote them.
 *
 * A store of equally sized slots, each either free or live, held in a file the operating
 * system maps into the process. Writing a slot is writing memory; the kernel writes the
 * pages back on its own schedule. When the process dies the pages remain, so the next
 * process to map the same file finds the records already there.
 *
 * **What it is for.** A component whose state exists only in its own memory loses that
 * state when it dies. Rebuilding it by replaying a log costs time proportional to
 * everything that has happened, where this costs time proportional to what is currently
 * held. See `docs/durability/open_order_checkpoint.md`.
 *
 * **What it survives.** The process dying. Not the machine dying and not power loss:
 * nothing here flushes, deliberately, because flushing on the path that writes records
 * would cost the latency the arrangement exists to protect. Surviving a machine is what a
 * second machine is for.
 *
 * **Why nothing here is a pointer.** Every reference between slots is an index, and the
 * free list lives in the file as indices. A file mapped again lands wherever the operating
 * system puts it, so an address written by one process means nothing to the next. That is
 * also why the live structures of a component cannot simply be persisted as they stand.
 *
 * **The order of writes is the whole of the safety, and belongs to the caller:**
 *
 *   1. `acquire()` a slot
 *   2. write the record into `payload()`
 *   3. `commit()` it with the sequence number it belongs to
 *   4. do whatever the record makes true -- send a message, answer somebody
 *   5. `publish()` the sequence number
 *
 * A death before step 5 leaves the record above the published position, where a reader
 * ignores it, and whatever produced the record is expected to produce it again. A death
 * between 4 and 5 therefore repeats step 4, which is why a caller that sends messages must
 * be able to mark a repeat. Publishing before step 4 would trade that repeat for a record
 * held with nobody told about it.
 *
 * **The free list is a hint and is never trusted after a crash.** It is mutated on every
 * acquire and release, so a process dying mid-update can leave it holding a dangling index
 * or a cycle. A reader scans the slots and calls `rebuild_free_list()`, which costs nothing
 * extra because the scan is happening anyway.
 *
 * Not thread-safe. One writer, which is the component that owns the state. Everything
 * except open(), close() and is_open() requires an open store.
 */
class MappedSlotStore {
  public:
    using SlotIndex = uint32_t;

    /// Returned by acquire() when every slot is in use.
    static constexpr SlotIndex no_slot = 0xFFFFFFFFU;

    ~MappedSlotStore();
    MappedSlotStore() = default;

    MappedSlotStore(const MappedSlotStore&) = delete;
    MappedSlotStore& operator=(const MappedSlotStore&) = delete;
    MappedSlotStore(MappedSlotStore&&) = delete;
    MappedSlotStore& operator=(MappedSlotStore&&) = delete;

    /**
     * @brief Open the store at @p path, creating it if it is not there.
     *
     * @return true when an existing store was opened, false when one was created. A caller
     *         that gets true has records to recover and must scan before acquiring
     *         anything; one that gets false has an empty store.
     *
     * Throws when the file exists but was written with a different record size, slot count,
     * record format or version -- a store that cannot be read as the caller expects is refused
     * rather than reinterpreted, because reinterpreting it silently produces records that are
     * wrong in ways nothing downstream can detect. A file that is refused is left exactly as it
     * was found: it is checked before it is given its length or mapped.
     *
     * When the file is a valid store with the record size, record format and version asked for,
     * and only its slot count differs, the exception is a StoreCapacityDiffersException: the store
     * is intact, and the caller may want to say so rather than treat it as damaged. Every other
     * refusal, and a file that cannot be opened, given its length or mapped, throws
     * PubSubItcException.
     *
     * @param[in] path           The file.
     * @param[in] payload_size   The size of each record, in bytes.
     * @param[in] slot_count     How many records the store holds.
     * @param[in] payload_format What the caller's records mean, as a number the caller raises
     *                           whenever that changes. A record whose meaning changes without its
     *                           size changing would otherwise be read as though it were the old
     *                           one. Written into a new store, and compared on opening an existing
     *                           one. Zero for a caller that states no format.
     */
    bool open(const std::string& path, uint32_t payload_size, SlotIndex slot_count, uint32_t payload_format = 0);

    void close();

    [[nodiscard]] bool is_open() const {
        return base_ != nullptr;
    }
    [[nodiscard]] SlotIndex capacity() const;
    [[nodiscard]] uint32_t payload_size() const;

    /// Take the delays of first use now rather than later, by writing a byte back to every page.
    ///
    /// It writes rather than reads, and that is the whole point: the region is sparse, and a read
    /// of a hole allocates nothing, so reading leaves the cost exactly where it was -- on the
    /// first write to each slot, which is on the order path. Writing allocates the block and
    /// takes the write fault. The byte written is the byte read, so no content changes.
    ///
    /// Call it before the region is in use. It is safe to call on a region holding records, but
    /// it assumes nothing else is writing to it, and it dirties the whole mapping.
    void warm() const;

    /// How many bytes the store maps: a whole number of pages, the records and the header. What lock_in_memory() locks.
    [[nodiscard]] size_t mapped_bytes() const;

    /**
     * @brief Locks every page of the mapping into memory with mlock, so that the kernel never drops one and reads it back
     *        from the file later.
     * @return Zero, or the errno that mlock failed with, which is ENOMEM when the process's limit on locked memory
     *         (RLIMIT_MEMLOCK) is too low or the memory is not there, and EPERM when the limit is zero.
     *
     * Locking reads in each page the kernel does not already hold. It does not take the fault of the first write to a
     * page of a shared file mapping, so call warm() as well. Pages stay locked until the store is closed. Nothing is
     * changed on failure that matters to a caller: any pages that were locked stay locked until close().
     */
    [[nodiscard]] int lock_in_memory() const;

    // ---- writing -----------------------------------------------------------------

    /// Take a free slot, or no_slot when the store is full. The slot is not live until
    /// commit(); a process dying in between leaks it, and the next scan reclaims it.
    [[nodiscard]] SlotIndex acquire();

    /// The record's bytes. payload_size() of them.
    [[nodiscard]] uint8_t* payload(SlotIndex slot_index);
    [[nodiscard]] const uint8_t* payload(SlotIndex slot_index) const;

    /// Make the slot live, stamped with the sequence number the record belongs to.
    /// Call after the payload is written and before publish().
    void commit(SlotIndex slot_index, int64_t seq_no);

    /// Return a live slot to the free list.
    void release(SlotIndex slot_index);

    /// Say that everything at or below @p seq_no is settled. Read back by whoever opens
    /// the store next, which trusts no slot stamped above it.
    void publish(int64_t seq_no);

    /**
     * @brief Says that what the store holds must not be used again: the next open() throws, as for a file that is not a
     *        store. This process may go on using it.
     *
     * For an owner that has found what it holds untrustworthy, such as a matching engine whose reports differ from its
     * peer's, so that the process that opens it next rebuilds what it held from elsewhere. Written to the mapping as the
     * records are, so it survives the death of the process, as they do.
     */
    void mark_unusable();

    /// How many values of the owner's the store's header keeps. See set_owner_value().
    static constexpr size_t owner_value_count = 4;

    /// Keep a value of the owner's in the store's header, beside the published position.
    ///
    /// Nothing here interprets it. It is for state of the owner's that belongs with the records,
    /// so that the next process to open the store finds it as it was left. The header keeps
    /// owner_value_count of them, numbered from zero, each the owner's to give a meaning to. Set one
    /// before publishing the position it belongs with: the store keeps writes in the order they
    /// were made, so whoever opens it after a death between the two finds the value set and the
    /// position not yet published, and produces the change again. A new store holds zero in each.
    /// An @p index not below owner_value_count is refused with a PreconditionAssertion.
    void set_owner_value(size_t index, int64_t value);

    // ---- reading, after opening an existing store ---------------------------------

    [[nodiscard]] int64_t published() const;

    /// The value last given to set_owner_value() for @p index, or zero if none ever was. An @p index not
    /// below owner_value_count is refused with a PreconditionAssertion.
    [[nodiscard]] int64_t owner_value(size_t index) const;
    [[nodiscard]] bool is_live(SlotIndex slot_index) const;
    [[nodiscard]] int64_t slot_seq_no(SlotIndex slot_index) const;

    /// Live, and stamped at or below the published position. Slots above it were written
    /// by work that had not finished and are for whoever produced them to produce again.
    /// Sequence numbers are counted from one; a slot stamped zero is not recoverable,
    /// because a new store publishes zero and would otherwise trust it.
    [[nodiscard]] bool is_recoverable(SlotIndex slot_index) const;

    /// Rebuild the free list from every slot that is not recoverable, and return how many
    /// are. Call once after opening an existing store and before acquiring anything.
    SlotIndex rebuild_free_list();

  private:
    struct Header;
    struct SlotHeader;

    /// Reads an existing file's header and throws, as open() describes, unless it is a store written as asked.
    static void check_existing_header(int fd, const std::string& path, uint32_t payload_size, SlotIndex slot_count, uint32_t payload_format);

    [[nodiscard]] Header* header();
    [[nodiscard]] const Header* header() const;
    [[nodiscard]] SlotHeader* slot(SlotIndex index);
    [[nodiscard]] const SlotHeader* slot(SlotIndex index) const;

    void* base_{nullptr};
    // Held while the store is open, so that a second copy of the program is refused.
    std::unique_ptr<ExclusiveUse> exclusive_use_;

    size_t mapped_size_{0};
    uint32_t payload_size_{0};
    SlotIndex slot_count_{0};
    size_t slot_stride_{0};
};

} // namespaces

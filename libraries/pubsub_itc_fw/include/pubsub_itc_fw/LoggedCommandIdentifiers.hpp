#pragma once

// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <string_view>
#include <utility>

#include <tsl/robin_map.h>

#include <pubsub_itc_fw/AllocationGrowthReporter.hpp>
#include <pubsub_itc_fw/MemoryLockingAllocator.hpp>
#include <pubsub_itc_fw/PreconditionAssertion.hpp>
#include <pubsub_itc_fw/WalPosition.hpp>

namespace pubsub_itc_fw {

/**
 * @brief The identities of the commands a WAL holds, each with the position of the command in the WAL, so
 *        that the WAL can tell whether it already holds a command.
 *
 * A command's identity is the bytes CommandIdentityInterface gives for it. Each is held as a 64-bit number
 * made from those bytes (`identifier`). Two different identities can, rarely, give the same number, so a
 * number alone says only that the WAL may hold the command. Beside each number the record keeps the
 * position of the command that gave it, so that the WAL can read that one record and compare the
 * identities exactly (docs/availability/one_check_against_sequencing_twice.md, section 3.2).
 *
 * The record keeps the first position it is given for a number, and a later command with the same number
 * does not change it. So a record at the position that holds a different identity does not mean the WAL
 * lacks the command: two commands may have given the same number, or the WAL may have been cut back and
 * the command written again elsewhere. The WAL then searches for the command instead.
 *
 * **New orders, and each order's first cancel.** A new order takes an entry (`add`). A cancel takes one only if the
 * order it names has an entry and no cancel yet (`add_cancel`), and the order's entry is then marked as having one, in
 * the top bit of its packed position. A further cancel for the same order, or a cancel for an order the record does
 * not hold, takes no entry. So the entries are at most two for each new order, however many cancels are sent, and the
 * record is sized by new orders (docs/availability/the_record_of_commands_never_stops_trading.md, section 3). A cancel's
 * own entry says that it is a cancel's, so a cancel that names another cancel, and not an order, takes no entry either.
 *
 * **A cancel that was refused while its order stayed open.** The order's mark is removed (`free_order`), so that it can be
 * sent another cancel. The refused cancel keeps its entry, because the WAL still holds it and it must be recognised if it
 * arrives again. The owner limits how many times this is done
 * (docs/availability/another_cancel_after_a_refusal.md).
 *
 * **The storage is reserved when the record is created and never grows.** The map is a `tsl::robin_map`,
 * which grows by rehashing every entry in one operation, and a rehash at this size would stall the thread
 * that sequences orders for seconds. So it is reserved for the capacity given, and once it holds that many
 * identities it accepts no more and says so (`Added::full`). Reserving writes to the whole table, so no
 * insert during the day waits for the kernel to supply a page. A slot is 24 bytes: with the capacity the
 * venue uses, 200 million, the table is 2^28 slots, 6 GiB.
 *
 * **The table may be locked into memory**, so that the kernel never swaps it out and a lookup on the thread that
 * sequences orders never waits for a page to be read back from disk. Given a MemoryLockRecord, the record's allocator
 * locks the table as it allocates it, and records there whether it could; table_bytes_for() says beforehand how much
 * that is, so that the owner can compare it with the process's limit on locked memory before building the record
 * (docs/venue/the_sequencer_holds_its_memory_from_the_start.md).
 *
 * Every trading day starts with an empty WAL, so the record holds one day at most.
 *
 * One thread calls every member function.
 */
class LoggedCommandIdentifiers {
  public:
    /// How an identity becomes a number. Replaceable only so that a test can make two identities collide.
    using NumberFunction = uint64_t (*)(std::string_view identity);

    // The numbers are already well mixed, so the map uses them as they are.
    struct UseAsHash {
        size_t operator()(uint64_t value) const {
            return static_cast<size_t>(value);
        }
    };
    using Allocator = MemoryLockingAllocator<std::pair<uint64_t, uint64_t>>;
    using Map = tsl::robin_map<uint64_t, uint64_t, UseAsHash, std::equal_to<>, Allocator>;
    /// One slot of the table, as `tsl::robin_map` lays it out: the entry and the distance it lies from its ideal slot.
    using Slot = tsl::detail_robin_hash::bucket_entry<std::pair<uint64_t, uint64_t>, false>;

    // Robin Hood hashing stays fast close to full, which is what lets 200 million identities fit in 2^28
    // slots rather than 2^29.
    static constexpr float max_load_factor = 0.9F;

    /// The number of bits of a packed position that hold the offset within a segment: segments of up to 4 GiB.
    static constexpr unsigned offset_bits = 32U;

    /// The number of bits that hold the segment: over a thousand million segments.
    static constexpr unsigned segment_bits = 30U;

    /// The top bit of an entry's value. On a new order's entry, set while a cancel for it has an entry of its own and has
    /// not been refused. On a cancel's entry, set once its refusal has freed its order (free_order()).
    static constexpr uint64_t has_cancel_bit = uint64_t{1} << 63U;
    static constexpr uint64_t freed_its_order_bit = has_cancel_bit;

    /// Set on a cancel's entry, and not on a new order's.
    static constexpr uint64_t is_cancel_bit = uint64_t{1} << 62U;

    /// The bits of an entry's value that hold its packed position.
    static constexpr uint64_t position_bits = is_cancel_bit - 1;

    /// A packed position that stands for none: a position too large to pack.
    static constexpr uint64_t no_position = position_bits;

    /**
     * @param[in] capacity        How many identities to reserve room for; at least one.
     * @param[in] growth_reporter Told of the table's allocation, so that its size appears with the process's
     *                            other large allocations. May be null.
     * @param[in] number_function How an identity becomes a number.
     * @param[in] lock_record     Where the locking of the table into memory is recorded; null to leave it unlocked.
     *                            Not owned; it must outlive the record.
     */
    LoggedCommandIdentifiers(size_t capacity, AllocationGrowthReporter* growth_reporter, NumberFunction number_function = &identifier,
                             MemoryLockRecord* lock_record = nullptr)
        : capacity_(capacity), number_of_(number_function), map_(make_map(capacity, growth_reporter, lock_record)) {}

    /**
     * @brief The bytes of the table a record of @p capacity identities reserves, worked out without reserving it.
     *
     * As `tsl::robin_map::reserve` sizes it: room for @p capacity entries at the maximum load factor, rounded up to a
     * power of two slots, in one allocation.
     */
    [[nodiscard]] static size_t table_bytes_for(size_t capacity) {
        const auto slots_needed = static_cast<size_t>(std::ceil(static_cast<float>(capacity) / max_load_factor));
        size_t slots = 1;
        while (slots < slots_needed) {
            slots <<= 1U;
        }
        return slots * sizeof(Slot);
    }

    /// The 64-bit number that stands for @p identity.
    [[nodiscard]] static uint64_t identifier(std::string_view identity) {
        return mix(std::hash<std::string_view>{}(identity) ^ identity.size());
    }

    /// The number this record uses for @p identity.
    [[nodiscard]] uint64_t number_of(std::string_view identity) const {
        return number_of_(identity);
    }

    /// A position as one 64-bit number, or no_position when it is too large to pack.
    [[nodiscard]] static uint64_t pack(WalPosition position) {
        if (position.segment >= (uint64_t{1} << segment_bits) || position.offset >= (uint64_t{1} << offset_bits)) {
            return no_position;
        }
        return (position.segment << offset_bits) | position.offset;
    }

    /// The position a packed number stands for. Not to be called with no_position.
    [[nodiscard]] static WalPosition unpack(uint64_t packed) {
        const uint64_t position = packed & position_bits;
        return WalPosition{position >> offset_bits, position & ((uint64_t{1} << offset_bits) - 1)};
    }

    enum class Added : uint8_t { added, already_present, full };

    /// Adds the number @p id, with the position of the command that gave it, unless the number is already
    /// present, when its first position is kept, or the record holds as many as it was reserved for.
    Added add(uint64_t id, WalPosition position) {
        if (map_.size() >= capacity_) {
            return map_.count(id) != 0 ? Added::already_present : Added::full;
        }
        return map_.try_emplace(id, pack(position)).second ? Added::added : Added::already_present;
    }

    enum class CancelAdded : uint8_t {
        /// The cancel has an entry, and its order's entry is marked as having a cancel.
        added,
        /// The record holds no order with that number, so the cancel takes no entry. A cancel's number is not an order's.
        order_not_held,
        /// The order already has a cancel, so this one takes no entry.
        order_has_cancel,
        /// The cancel's own number is already held; its first position is kept.
        already_present,
        /// The record holds as many as it was reserved for.
        full
    };

    /**
     * @brief Adds the cancel numbered @p cancel_id, at @p position, if the order numbered @p order_id has an entry and no
     *        cancel yet, and marks that order's entry as having one.
     *
     * The same rule decides it when the WAL is written and when the record is built again from the WAL, so the two
     * always agree on which cancels have entries.
     *
     * @param[in] cancel_id The number made from the cancel's own identity.
     * @param[in] order_id The number made from the identity of the order the cancel names.
     * @param[in] position Where in the WAL the cancel is.
     * @return What was done, as CancelAdded says.
     */
    CancelAdded add_cancel(uint64_t cancel_id, uint64_t order_id, WalPosition position) {
        if (map_.count(cancel_id) != 0) {
            return CancelAdded::already_present;
        }
        const auto order = map_.find(order_id);
        if (order == map_.end() || (order->second & is_cancel_bit) != 0) {
            return CancelAdded::order_not_held;
        }
        if ((order->second & has_cancel_bit) != 0) {
            return CancelAdded::order_has_cancel;
        }
        if (map_.size() >= capacity_) {
            return CancelAdded::full;
        }
        // Marked before the insertion, which may move the order's entry within the table.
        order.value() |= has_cancel_bit;
        map_.emplace(cancel_id, pack(position) | is_cancel_bit);
        return CancelAdded::added;
    }

    enum class OrderFreed : uint8_t {
        /// The order's mark is removed, so it can be sent another cancel.
        freed,
        /// This cancel's refusal freed the order before, so nothing is done: the order's mark, if it has one, is for a
        /// later cancel.
        freed_before,
        /// The record holds no such cancel, or no such order, so nothing is done.
        not_held
    };

    /**
     * @brief Takes note that the cancel numbered @p cancel_id was refused and the order it named stays open: removes the
     *        mark from the order's entry, so that another cancel for the order is given an entry.
     *
     * A matching engine can report one refusal twice, the second time after the member has sent another cancel. Only the
     * first report frees the order; the cancel's entry says that it has.
     *
     * @param[in] cancel_id The number made from the refused cancel's identity.
     * @param[in] order_id  The number made from the identity of the order it named.
     * @return What was done, as OrderFreed says.
     */
    OrderFreed free_order(uint64_t cancel_id, uint64_t order_id) {
        const auto cancel = map_.find(cancel_id);
        const auto order = map_.find(order_id);
        if (cancel == map_.end() || (cancel->second & is_cancel_bit) == 0 || order == map_.end() || (order->second & is_cancel_bit) != 0) {
            return OrderFreed::not_held;
        }
        if ((cancel->second & freed_its_order_bit) != 0) {
            return OrderFreed::freed_before;
        }
        cancel.value() |= freed_its_order_bit;
        order.value() &= ~has_cancel_bit;
        return OrderFreed::freed;
    }

    /// What the record knows of a number.
    struct Lookup {
        /// False means the WAL certainly does not hold a command with this number, unless the record is full.
        bool may_hold{false};
        /// Whether a position is known for it.
        bool position_known{false};
        /// The position of the first command with this number, when known.
        WalPosition position{};
        /// For a new order, whether a cancel for it has an entry and has not been refused. Never true of a cancel.
        bool has_cancel{false};
        /// For a cancel, whether its refusal has freed its order (free_order()). Never true of a new order.
        bool freed_its_order{false};
    };

    [[nodiscard]] Lookup find(uint64_t id) const {
        const auto found = map_.find(id);
        if (found == map_.end()) {
            return Lookup{};
        }
        const bool has_cancel = (found->second & is_cancel_bit) == 0 && (found->second & has_cancel_bit) != 0;
        const bool freed_its_order = (found->second & is_cancel_bit) != 0 && (found->second & freed_its_order_bit) != 0;
        if ((found->second & position_bits) == no_position) {
            return Lookup{true, false, {}, has_cancel, freed_its_order};
        }
        return Lookup{true, true, unpack(found->second), has_cancel, freed_its_order};
    }

    [[nodiscard]] size_t size() const {
        return map_.size();
    }

    [[nodiscard]] size_t capacity() const {
        return capacity_;
    }

    /// Whether the record holds as many identities as it was reserved for, and so takes no more.
    [[nodiscard]] bool full() const {
        return map_.size() >= capacity_;
    }

    /// The number of slots in the table, which is what its memory is.
    [[nodiscard]] size_t slot_count() const {
        return map_.bucket_count();
    }

  private:
    // The final mixing step of SplitMix64: spreads every input bit across every output bit, so that the
    // low bits the table uses to pick a slot depend on the whole identity.
    [[nodiscard]] static uint64_t mix(uint64_t value) {
        value ^= value >> 30U;
        value *= 0xbf58476d1ce4e5b9ULL;
        value ^= value >> 27U;
        value *= 0x94d049bb133111ebULL;
        value ^= value >> 31U;
        return value;
    }

    [[nodiscard]] static Map make_map(size_t capacity, AllocationGrowthReporter* growth_reporter, MemoryLockRecord* lock_record) {
        if (capacity == 0) {
            throw PreconditionAssertion("LoggedCommandIdentifiers: the capacity must be at least one", __FILE__, __LINE__);
        }
        Map map(0, UseAsHash{}, std::equal_to<>{}, Allocator{growth_reporter, lock_record});
        map.max_load_factor(max_load_factor);
        map.reserve(capacity);
        return map;
    }

    size_t capacity_;
    NumberFunction number_of_;
    Map map_;
};

} // namespaces

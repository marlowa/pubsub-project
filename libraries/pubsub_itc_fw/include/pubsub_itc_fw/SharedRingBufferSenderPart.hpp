#pragma once

// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <cstddef>
#include <cstdint>

#include <atomic>
#include <new>

#include <pubsub_itc_fw/PreconditionAssertion.hpp>

namespace pubsub_itc_fw {

/** @ingroup messaging_subsystem */

/**
 * @brief The part of a ring buffer in shared memory that the sending program writes, and the receiving program only reads
 *        (docs/framework/shared_memory_between_programs.md).
 *
 * This object lies at the start of the memory. After it come the marks, one for each slot, and after them the slots. The
 * marks have places of their own so that the bytes of an old message can never be taken for one.
 *
 * Every value is a lock-free atomic, because two programs use the memory at once. A message is copied in and out as 8-byte
 * words, also atomic: if the memory is damaged a slot may be overwritten while it is being read, and that must be something
 * the reader can detect and not undefined behaviour.
 *
 * The number of slots is given to each function that needs it, and not read from the memory again, so that damage to it
 * after the connection is made changes nothing.
 */
class SharedRingBufferSenderPart {
  public:
    /// Changed whenever the arrangement of the memory or the meaning of anything in it changes. Two programs may use the
    /// memory together only if both were built with the same version.
    static constexpr int64_t current_layout_version = 1;

    static constexpr int64_t slot_bytes = 64;
    static constexpr int64_t words_in_slot = slot_bytes / 8;
    /// Each message begins with its length and its check value.
    static constexpr int64_t header_words = 2;
    static constexpr int64_t header_bytes = header_words * 8;
    static constexpr int64_t smallest_slot_count = 2;

    ~SharedRingBufferSenderPart() = default;
    SharedRingBufferSenderPart(const SharedRingBufferSenderPart&) = delete;
    SharedRingBufferSenderPart& operator=(const SharedRingBufferSenderPart&) = delete;

    /**
     * @brief The memory a ring buffer needs.
     * @param[in] slot_count How many slots: a power of two, and at least smallest_slot_count.
     */
    [[nodiscard]] static int64_t bytes_needed(int64_t slot_count) {
        check_slot_count(slot_count);
        return offset_of_slots(slot_count) + slot_count * slot_bytes;
    }

    /**
     * @brief Makes an empty ring buffer in memory that nothing else is using yet.
     * @param[in] memory At least bytes_needed(slot_count) bytes, aligned to 64.
     * @param[in] slot_count How many slots.
     */
    [[nodiscard]] static SharedRingBufferSenderPart& create(void* memory, int64_t slot_count) {
        check_slot_count(slot_count);
        if (memory == nullptr || reinterpret_cast<uintptr_t>(memory) % slot_bytes != 0) {
            throw PreconditionAssertion("SharedRingBufferSenderPart: the memory must be aligned to 64 bytes", __FILE__, __LINE__);
        }
        auto* part = new (memory) SharedRingBufferSenderPart(slot_count);
        for (int64_t index = 0; index < slot_count; ++index) {
            new (part->marks() + index) std::atomic<int64_t>(0);
        }
        for (int64_t index = 0; index < slot_count * words_in_slot; ++index) {
            new (part->words(slot_count) + index) std::atomic<uint64_t>(0);
        }
        return *part;
    }

    /// The longest message that can be sent through this many slots.
    [[nodiscard]] static int64_t longest_message(int64_t slot_count) {
        return slot_count * slot_bytes - header_bytes;
    }

    /// The slots a message of this many bytes takes, its header included.
    [[nodiscard]] static int64_t slots_for(int64_t message_bytes) {
        return (header_bytes + message_bytes + slot_bytes - 1) / slot_bytes;
    }

    /**
     * @brief The check value of a message. It depends on the position, so that a header left from an earlier message is
     *        refused, on the length, so that a damaged length is, and on the content, so that a damaged message is, or one
     *        made of parts of two. It is not zero for memory never written to.
     *
     * It is a guard against accidents. Whoever can write the message can work it out.
     *
     * @param[in] position Where the message starts.
     * @param[in] length Its length in bytes.
     * @param[in] content_checksum The CRC-32C of its content.
     */
    [[nodiscard]] static uint64_t check_value(int64_t position, int64_t length, uint32_t content_checksum) {
        // Every bit of either number changes about half the bits of the result (the final steps of the SplitMix64 generator).
        uint64_t mixed = (static_cast<uint64_t>(position + 1) * 0x9e3779b97f4a7c15ULL) ^ static_cast<uint64_t>(length);
        mixed = (mixed ^ (mixed >> 30U)) * 0xbf58476d1ce4e5b9ULL;
        mixed = (mixed ^ (mixed >> 27U)) * 0x94d049bb133111ebULL;
        return mixed ^ (mixed >> 31U) ^ content_checksum;
    }

    /// The marks. A mark holds one more than the position of the complete message starting in its slot, and zero if there has been none.
    [[nodiscard]] std::atomic<int64_t>* marks() {
        return reinterpret_cast<std::atomic<int64_t>*>(reinterpret_cast<uint8_t*>(this) + sizeof(SharedRingBufferSenderPart));
    }
    [[nodiscard]] const std::atomic<int64_t>* marks() const {
        return reinterpret_cast<const std::atomic<int64_t>*>(reinterpret_cast<const uint8_t*>(this) + sizeof(SharedRingBufferSenderPart));
    }

    /// The slots, as words.
    [[nodiscard]] std::atomic<uint64_t>* words(int64_t slot_count) {
        return reinterpret_cast<std::atomic<uint64_t>*>(reinterpret_cast<uint8_t*>(this) + offset_of_slots(slot_count));
    }
    [[nodiscard]] const std::atomic<uint64_t>* words(int64_t slot_count) const {
        return reinterpret_cast<const std::atomic<uint64_t>*>(reinterpret_cast<const uint8_t*>(this) + offset_of_slots(slot_count));
    }

    /// The slot a position is in. The number of slots is a power of two, so this is the remainder without a division.
    [[nodiscard]] static size_t slot_of(int64_t position, int64_t slot_count) {
        return static_cast<size_t>(position) & static_cast<size_t>(slot_count - 1);
    }

    /// Where among the words a word of the message at a position is, going on from the last slot to the first.
    [[nodiscard]] static size_t word_of(int64_t position, int64_t index, int64_t slot_count) {
        return static_cast<size_t>(position * words_in_slot + index) & static_cast<size_t>(slot_count * words_in_slot - 1);
    }

    static void check_slot_count(int64_t slot_count) {
        if (slot_count < smallest_slot_count || (static_cast<uint64_t>(slot_count) & static_cast<uint64_t>(slot_count - 1)) != 0) {
            throw PreconditionAssertion("SharedRingBufferSenderPart: the number of slots must be a power of two, and at least 2", __FILE__, __LINE__);
        }
    }

    std::atomic<int64_t> layout_version{current_layout_version};
    std::atomic<int64_t> slot_count_when_made;

    /// Up to which position slots have been reserved, for the reader to see. A copy: the writer reserves from a position in
    /// its own memory, so that damage here cannot make it overwrite messages that have not been read.
    alignas(slot_bytes) std::atomic<int64_t> published_reserved_position{0};

    /// Whether the writer is about to sleep, or sleeping, until there is room.
    /// Zero means no and any other value yes. It is a number and not a bool because the other program could put any byte
    /// here, and what a bool that is neither true nor false does is undefined.
    alignas(slot_bytes) std::atomic<uint64_t> writer_waits_for_room{0};

  private:
    explicit SharedRingBufferSenderPart(int64_t slot_count) : slot_count_when_made(slot_count) {}

    [[nodiscard]] static int64_t offset_of_slots(int64_t slot_count) {
        const int64_t end_of_marks = static_cast<int64_t>(sizeof(SharedRingBufferSenderPart)) + slot_count * 8;
        return (end_of_marks + slot_bytes - 1) / slot_bytes * slot_bytes;
    }
};

static_assert(std::atomic<int64_t>::is_always_lock_free && std::atomic<uint64_t>::is_always_lock_free,
              "a lock inside an atomic would not work between two programs");
static_assert(sizeof(std::atomic<int64_t>) == 8 && sizeof(std::atomic<uint64_t>) == 8, "the marks and the words are arrays of 8-byte values");

} // namespaces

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
 * @brief The part of a ring buffer that the sending program writes. It holds the messages, and what the receiving program needs to know
 *        to find them.
 *
 * **What a ring buffer is.** It is a fixed piece of memory used over and over to pass messages from one program to another. It is divided into
 * slots of 64 bytes. The sender puts each message into the next free slots, as many as the message needs. When it reaches the last slot it goes
 * on from the first, which the receiver has emptied by then. If the receiver has not, the ring buffer is full, and the sender has to wait.
 *
 * **Why it is in two parts.** Each program can write only to memory that it made itself, so that neither can damage what belongs to the
 * other. The sender therefore writes this part, and the receiver writes a much smaller part, SharedRingBufferReaderPart, in which
 * it says how far it has read. Each program only reads the part that the other one writes.
 *
 * **Positions.** A position is the number of slots that were used before this one since the ring buffer was made. It only ever goes up, and
 * never goes back to zero when the ring buffer goes round. The slot it refers to is the remainder after dividing it by the number of slots.
 *
 * **What is in the memory, in order:**
 *
 * 1. This object. It holds the version of this arrangement, the number of slots, the position up to which the sender has reserved slots, and whether
 *    the sender is waiting for room.
 * 2. The marks, one for each slot. The sender sets the mark of a message's first slot as the very last step of sending it, so the mark tells
 *    the receiver that the message is complete. The mark holds the position of the message, plus one. So a mark left from
 *    the last time round has a lower number, and the receiver does not take it for a new one.
 * 3. The slots, which hold the messages. Each message begins with its length and a check value, which the receiver uses to find out
 *    whether the message has been damaged.
 *
 * The marks are kept apart from the messages for a reason. If a mark were among the slots, the bytes of some old message might
 * happen to look like a mark, and the receiver would take them for a complete message.
 *
 * **Why every value is atomic, even the bytes of the messages.** Two programs use this memory at the same time. In ordinary use, a slot is never
 * written while it is being read. But if the memory has been damaged it could be, and in C++ that is undefined behaviour for ordinary
 * variables: the program could do anything. With atomic variables the receiver simply reads a mixture of old and new, which
 * the check value then shows to be wrong. Messages are copied in pieces of 8 bytes, because the processor can read or write that much at once.
 *
 * **Why the number of slots is passed to the functions.** It is also stored in the memory, but it is never read from there. If it were damaged there and then
 * used, the program would read or write outside the memory. So each program uses its own copy.
 *
 * The design, and the reasons for it, are in docs/framework/shared_memory_between_programs.md.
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

#pragma once

// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <cstddef>
#include <cstdint>
#include <cstring>

#include <atomic>
#include <functional>
#include <utility>

#include <pubsub_itc_fw/PreconditionAssertion.hpp>
#include <pubsub_itc_fw/SharedRingBufferOutcome.hpp>
#include <pubsub_itc_fw/SharedRingBufferReaderPart.hpp>
#include <pubsub_itc_fw/SharedRingBufferSenderPart.hpp>
#include <pubsub_itc_fw/SharedRingBufferStep.hpp>
#include <pubsub_itc_fw/SimpleSpan.hpp>

namespace pubsub_itc_fw {

/** @ingroup messaging_subsystem */

/**
 * @brief One thread's means of sending messages through a ring buffer in shared memory
 *        (docs/framework/shared_memory_between_programs.md).
 *
 * Each sending thread has a writer of its own. The writers of one ring buffer share the reserved position, which is in the
 * sending program's own memory, and use no lock: each reserves slots for its message with a compare-and-exchange, and the
 * reader takes messages in the order their slots were reserved.
 *
 * **The order of the steps matters**, and docs/framework/tla/findings.md says what goes wrong in any other:
 *
 * 1. The slots are reserved, and the new reserved position is published before anything is written into them, so that a
 *    reader copying an old message out of them can tell.
 * 2. The message is written, then its header, then its mark. Each write is a release, so whoever sees one sees those before it.
 * 3. The mark is written, and then the reader's flag is read, both sequentially consistent. The reader does the opposite, so
 *    at least one of them sees what the other did, and a reader never sleeps with a message waiting.
 *
 * @tparam Observer Called at each SharedRingBufferStep. For tests: the default does nothing.
 */
template <typename Observer = NoSharedRingBufferObserver> class SharedRingBufferWriter {
  public:
    ~SharedRingBufferWriter() = default;
    SharedRingBufferWriter(const SharedRingBufferWriter&) = delete;
    SharedRingBufferWriter& operator=(const SharedRingBufferWriter&) = delete;

    /**
     * @param[in] sender_part The part of the memory this program writes.
     * @param[in] reader_part The part of the memory the reader's program writes.
     * @param[in] slot_count The number of slots the ring buffer was made with.
     * @param[in,out] reserved_position Shared by the writers of this ring buffer, and zero before the first is made.
     * @param[in] writer_number Which writer this is: 0 or 1. No two writers have the same.
     * @param[in] wake_reader Wakes the reader. Called on the sending thread, when the reader has said that it sleeps.
     * @param[in] observer Called at each step.
     */
    SharedRingBufferWriter(SharedRingBufferSenderPart& sender_part, const SharedRingBufferReaderPart& reader_part, int64_t slot_count,
                           std::atomic<int64_t>& reserved_position, size_t writer_number, std::function<void()> wake_reader, Observer observer = Observer())
        : sender_part_(sender_part)
        , reader_part_(reader_part)
        , marks_(sender_part.marks())
        , words_(sender_part.words(slot_count))
        , slot_count_(slot_count)
        , reserved_position_(reserved_position)
        , writer_number_(writer_number)
        , wake_reader_(std::move(wake_reader))
        , observer_(std::move(observer)) {
        SharedRingBufferSenderPart::check_slot_count(slot_count);
        if (writer_number >= SharedRingBufferSenderPart::most_writers || !wake_reader_) {
            throw PreconditionAssertion("SharedRingBufferWriter: needs a writer number of 0 or 1, and a way to wake the reader", __FILE__, __LINE__);
        }
    }

    /**
     * @brief Sends one message, or says why it cannot be sent. Never waits.
     * @param[in] message At least one byte, and at most SharedRingBufferSenderPart::longest_message(slot_count).
     */
    [[nodiscard]] SharedRingBufferSendOutcome send(SimpleSpan<const uint8_t> message) {
        const auto length = static_cast<int64_t>(message.size());
        const int64_t slots = slots_checked(length);
        int64_t position = 0;
        const SharedRingBufferSendOutcome outcome = reserve(slots, position);
        if (outcome != SharedRingBufferSendOutcome::Sent) {
            return outcome;
        }
        observer_(SharedRingBufferStep::WriterReservedSlots);
        publish(position + slots);
        observer_(SharedRingBufferStep::WriterPublishedPosition);
        copy_in(position, message);
        observer_(SharedRingBufferStep::WriterCopiedMessage);
        store(word(position, 0), static_cast<uint64_t>(length), std::memory_order_release);
        store(word(position, 1), SharedRingBufferSenderPart::check_value(position, length), std::memory_order_release);
        observer_(SharedRingBufferStep::WriterWroteHeader);
        store(marks_[SharedRingBufferSenderPart::slot_of(position, slot_count_)], position + 1, std::memory_order_seq_cst);
        observer_(SharedRingBufferStep::WriterSetMark);
        if (load(reader_part_.reader_sleeps, std::memory_order_seq_cst)) {
            wake_reader_();
        }
        return SharedRingBufferSendOutcome::Sent;
    }

    /**
     * @brief Says that this thread is about to sleep until there is room for a message, and looks once more whether there is.
     *
     * The reader wakes the thread when half the slots are free, and may do so when there is still not enough room, so after
     * waking the thread calls stopped_waiting_for_room and tries again. It must also wake by itself now and then, and try again:
     * if the flag this sets were damaged, the reader would not wake it.
     *
     * @param[in] message_bytes The length of the message it wants to send.
     * @return Whether there is still no room, so that the thread may sleep. If not, stopped_waiting_for_room has been called.
     */
    [[nodiscard]] bool may_wait_for_room(int64_t message_bytes) {
        const int64_t slots = slots_checked(message_bytes);
        store(waiting_flag(), true, std::memory_order_seq_cst);
        observer_(SharedRingBufferStep::SleeperSetFlag);
        const int64_t read = load(reader_part_.read_position, std::memory_order_seq_cst);
        const int64_t reserved = load(reserved_position_, std::memory_order_seq_cst);
        // A position that cannot be right is not used in a sum, which it could overflow, nor slept on. The next send refuses it.
        const bool believable = read >= last_read_position_ && read <= reserved;
        if (believable && reserved + slots > read + slot_count_) {
            return true;
        }
        stopped_waiting_for_room();
        return false;
    }

    /// The thread is no longer waiting for room, so the reader need not wake it.
    void stopped_waiting_for_room() {
        store(waiting_flag(), false, std::memory_order_seq_cst);
    }

  private:
    /*
     * Every use of the shared memory goes through one of these, so that a test can act before each one. check_standards.py refuses
     * any other.
     */
    template <typename Value> [[nodiscard]] Value load(const std::atomic<Value>& shared, std::memory_order order) {
        observer_(SharedRingBufferStep::AboutToUseSharedMemory);
        const Value value = shared.load(order);
        observer_.loaded(static_cast<uint64_t>(value));
        return value;
    }

    template <typename Value> void store(std::atomic<Value>& shared, Value value, std::memory_order order) {
        observer_(SharedRingBufferStep::AboutToUseSharedMemory);
        shared.store(value, order);
    }

    [[nodiscard]] bool exchange(std::atomic<int64_t>& shared, int64_t& expected, int64_t value, std::memory_order order) {
        observer_(SharedRingBufferStep::AboutToUseSharedMemory);
        const bool exchanged = shared.compare_exchange_strong(expected, value, order);
        observer_.loaded(exchanged ? 1 : 0);
        observer_.loaded(static_cast<uint64_t>(expected));
        return exchanged;
    }

    [[nodiscard]] int64_t slots_checked(int64_t length) const {
        if (length < 1 || length > SharedRingBufferSenderPart::longest_message(slot_count_)) {
            throw PreconditionAssertion("SharedRingBufferWriter: the message is empty, or longer than the ring buffer can hold", __FILE__, __LINE__);
        }
        return SharedRingBufferSenderPart::slots_for(length);
    }

    [[nodiscard]] SharedRingBufferSendOutcome reserve(int64_t slots, int64_t& position) {
        while (true) {
            // In this order. The reader cannot have read past what was reserved when it did, so a position reserved that is read
            // afterwards is never less than the one it has read, unless the memory is damaged.
            const int64_t read = load(reader_part_.read_position, std::memory_order_acquire);
            int64_t reserved = load(reserved_position_, std::memory_order_acquire);
            if (read < last_read_position_ || read > reserved) {
                return SharedRingBufferSendOutcome::ReaderPositionDamaged;
            }
            last_read_position_ = read;
            if (reserved + slots > read + slot_count_) {
                // The slots may be held by a thread that stopped for ever before it published them. The reader's time limit
                // starts only once they are published, so this thread does it.
                publish(reserved);
                return SharedRingBufferSendOutcome::Full;
            }
            observer_(SharedRingBufferStep::WriterFoundRoom);
            if (exchange(reserved_position_, reserved, reserved + slots, std::memory_order_acq_rel)) {
                position = reserved;
                return SharedRingBufferSendOutcome::Sent;
            }
        }
    }

    /// Raises the published position to at least this. Another writer may have reserved later slots and published them already.
    void publish(int64_t end) {
        int64_t published = load(sender_part_.published_reserved_position, std::memory_order_relaxed);
        while (published < end && !exchange(sender_part_.published_reserved_position, published, end, std::memory_order_seq_cst)) {}
    }

    void copy_in(int64_t position, SimpleSpan<const uint8_t> message) {
        const size_t whole_words = message.size() / 8;
        for (size_t index = 0; index < whole_words; ++index) {
            uint64_t value = 0;
            std::memcpy(&value, message.data() + index * 8, 8);
            store(word(position, SharedRingBufferSenderPart::header_words + static_cast<int64_t>(index)), value, std::memory_order_release);
        }
        const size_t bytes_left = message.size() % 8;
        if (bytes_left != 0) {
            uint64_t value = 0;
            std::memcpy(&value, message.data() + whole_words * 8, bytes_left);
            store(word(position, SharedRingBufferSenderPart::header_words + static_cast<int64_t>(whole_words)), value, std::memory_order_release);
        }
    }

    [[nodiscard]] std::atomic<uint64_t>& word(int64_t position, int64_t index) {
        return words_[SharedRingBufferSenderPart::word_of(position, index, slot_count_)];
    }

    [[nodiscard]] std::atomic<bool>& waiting_flag() {
        return sender_part_.writer_waits_for_room.at(writer_number_);
    }

    SharedRingBufferSenderPart& sender_part_;
    const SharedRingBufferReaderPart& reader_part_;
    std::atomic<int64_t>* marks_;
    std::atomic<uint64_t>* words_;
    int64_t slot_count_;
    std::atomic<int64_t>& reserved_position_;
    size_t writer_number_;
    std::function<void()> wake_reader_;
    Observer observer_;
    int64_t last_read_position_{0};
};

} // namespaces

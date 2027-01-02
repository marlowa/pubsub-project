#pragma once

// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <cstddef>
#include <cstdint>
#include <cstring>

#include <atomic>
#include <functional>
#include <utility>

#include <pubsub_itc_fw/Crc32c.hpp>
#include <pubsub_itc_fw/PreconditionAssertion.hpp>
#include <pubsub_itc_fw/SharedRingBufferOutcome.hpp>
#include <pubsub_itc_fw/SharedRingBufferReaderPart.hpp>
#include <pubsub_itc_fw/SharedRingBufferSenderPart.hpp>
#include <pubsub_itc_fw/SharedRingBufferStep.hpp>
#include <pubsub_itc_fw/SimpleSpan.hpp>

namespace pubsub_itc_fw {

/** @ingroup messaging_subsystem */

/**
 * @brief Sends messages through a ring buffer in shared memory to another program. It is used by the program that sends.
 *
 * SharedRingBufferSenderPart explains what a ring buffer is and what its memory holds. Read that first.
 *
 * **How it is used.** Call send() for each message. It copies the message into the memory and returns Sent, or returns Full if there is no room for
 * the message. It never waits. If the receiving program is asleep, send() wakes it, by calling the function that was given to the
 * constructor for that.
 *
 * A thread that must wait for room calls may_wait_for_room(). If that returns true, the thread can sleep until the receiving program wakes it,
 * and then calls stopped_waiting_for_room() and tries again.
 *
 * **Only one thread at a time may use it.** Two threads sending at once would put their messages in the same slots. Nothing in this class
 * notices that: the receiver would find the damage and the connection would be closed. One thread may hand the writer over to another, but it
 * must have finished with it first, and must tell the other thread in a way that makes sure the other sees everything it wrote. Putting
 * a message on the other thread's queue does that.
 *
 * **How a message is sent.** The order of these steps must not be changed:
 *
 * 1. The slots are reserved: the position up to which slots are in use is moved on and written to the memory, before anything is written into
 *    the slots. Suppose that the memory is damaged, and the receiver is still copying an old message out of those slots. After
 *    its copy it looks at this position, sees that the slots have been reserved again, and throws the copy away.
 * 2. The message is written into the slots, then its length and check value, and last of all its mark. The receiver looks at the mark first, so it
 *    never sees a message that is only partly written.
 * 3. The writer looks whether the receiver has said that it is asleep, and wakes it if so. A receiver does the opposite: it first says that it
 *    is going to sleep, and then looks once more for a mark. Whichever of the two comes second sees what the other did, so a receiver never sleeps
 *    while a message is waiting. This works only if the processor does not change the order of the write and the read,
 *    which is what memory_order_seq_cst is for.
 *
 * docs/framework/tla/findings.md shows what goes wrong if the steps are done in any other order.
 *
 * @tparam Observer Is told before each step, so that a test can stop the writer at any point or change the memory there. In ordinary use
 *         the default is used, which does nothing.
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
     * @param[in] wake_reader Wakes the reader. Called on the sending thread, when the reader has said that it sleeps.
     * @param[in] observer Called at each step.
     */
    SharedRingBufferWriter(SharedRingBufferSenderPart& sender_part, const SharedRingBufferReaderPart& reader_part, int64_t slot_count,
                           std::function<void()> wake_reader, Observer observer = Observer())
        : sender_part_(sender_part)
        , reader_part_(reader_part)
        , marks_(sender_part.marks())
        , words_(sender_part.words(slot_count))
        , slot_count_(slot_count)
        , wake_reader_(std::move(wake_reader))
        , observer_(std::move(observer)) {
        SharedRingBufferSenderPart::check_slot_count(slot_count);
        if (!wake_reader_) {
            throw PreconditionAssertion("SharedRingBufferWriter: needs a way to wake the reader", __FILE__, __LINE__);
        }
    }

    /**
     * @brief Sends one message, or says why it cannot be sent. Never waits.
     * @param[in] message At least one byte, and at most SharedRingBufferSenderPart::longest_message(slot_count).
     */
    [[nodiscard]] SharedRingBufferSendOutcome send(SimpleSpan<const uint8_t> message) {
        const auto length = static_cast<int64_t>(message.size());
        const int64_t slots = slots_checked(length);
        const int64_t read = load(reader_part_.read_position, std::memory_order_acquire);
        if (!believable(read)) {
            return SharedRingBufferSendOutcome::ReaderPositionDamaged;
        }
        last_read_position_ = read;
        const int64_t position = reserved_position_;
        if (position + slots > read + slot_count_) {
            return SharedRingBufferSendOutcome::Full;
        }
        // Worked out from the message itself and not from the copy, so that damage done while copying is found too.
        const uint32_t content_checksum = Crc32c::compute(message.data(), message.size());
        reserved_position_ += slots;
        observer_(SharedRingBufferStep::WriterReservedSlots);
        store(sender_part_.published_reserved_position, reserved_position_, std::memory_order_seq_cst);
        observer_(SharedRingBufferStep::WriterPublishedPosition);
        copy_in(position, message);
        observer_(SharedRingBufferStep::WriterCopiedMessage);
        store(word(position, 0), static_cast<uint64_t>(length), std::memory_order_release);
        store(word(position, 1), SharedRingBufferSenderPart::check_value(position, length, content_checksum), std::memory_order_release);
        observer_(SharedRingBufferStep::WriterWroteHeader);
        store(marks_[SharedRingBufferSenderPart::slot_of(position, slot_count_)], position + 1, std::memory_order_seq_cst);
        observer_(SharedRingBufferStep::WriterSetMark);
        if (load(reader_part_.reader_sleeps, std::memory_order_seq_cst) != 0) {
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
        store(sender_part_.writer_waits_for_room, uint64_t{1}, std::memory_order_seq_cst);
        observer_(SharedRingBufferStep::SleeperSetFlag);
        const int64_t read = load(reader_part_.read_position, std::memory_order_seq_cst);
        // A position that cannot be right is not used in a sum, which it could overflow, nor slept on. The next send refuses it.
        if (believable(read) && reserved_position_ + slots > read + slot_count_) {
            return true;
        }
        stopped_waiting_for_room();
        return false;
    }

    /// The thread is no longer waiting for room, so the reader need not wake it.
    void stopped_waiting_for_room() {
        store(sender_part_.writer_waits_for_room, uint64_t{0}, std::memory_order_seq_cst);
    }

    /// Up to which position slots have been reserved.
    [[nodiscard]] int64_t reserved_position() const {
        return reserved_position_;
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

    [[nodiscard]] int64_t slots_checked(int64_t length) const {
        if (length < 1 || length > SharedRingBufferSenderPart::longest_message(slot_count_)) {
            throw PreconditionAssertion("SharedRingBufferWriter: the message is empty, or longer than the ring buffer can hold", __FILE__, __LINE__);
        }
        return SharedRingBufferSenderPart::slots_for(length);
    }

    /// Whether the reader can have read up to this position: no further than has been reserved, and no less far than before.
    [[nodiscard]] bool believable(int64_t read) const {
        return read >= last_read_position_ && read <= reserved_position_;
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

    SharedRingBufferSenderPart& sender_part_;
    const SharedRingBufferReaderPart& reader_part_;
    std::atomic<int64_t>* marks_;
    std::atomic<uint64_t>* words_;
    int64_t slot_count_;
    std::function<void()> wake_reader_;
    Observer observer_;
    /// Up to which position slots have been reserved. In this program's own memory, and only published in the shared memory.
    int64_t reserved_position_{0};
    int64_t last_read_position_{0};
};

} // namespaces

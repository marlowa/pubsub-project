#pragma once

// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <cstddef>
#include <cstdint>

#include <atomic>
#include <chrono>
#include <functional>
#include <limits>
#include <utility>
#include <vector>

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
 * @brief Receives messages through a ring buffer in shared memory from another program. It is used by the program that receives.
 *
 * SharedRingBufferSenderPart explains what a ring buffer is and what its memory holds. Read that first.
 *
 * **How it is used.** Call take(). If it returns Message, message() holds the next one, and stays as it is until take() is called again. If
 * it returns Nothing, there is no complete message yet. take() never waits. Only one thread may use this object.
 *
 * A thread with nothing else to do calls may_sleep(). If that returns true, the thread can sleep until the sending program wakes it, and then calls
 * stopped_sleeping() and takes messages again. It must also wake by itself from time to time and look for a message, because
 * if the memory has been damaged the sender may not know that it is asleep.
 *
 * **It trusts nothing that it finds in the memory.** The other program may have a fault, and may have written something wrong. So a message is first
 * copied into this program's own memory, where the other cannot change it any more. Its length is checked before the copy, so that
 * the copy cannot go outside the memory. After the copy its check value is worked out again and compared. A message is given to the caller only
 * if all of that is right.
 *
 * **When the memory is damaged.** take() returns Damaged, and damage() says what was wrong. From then on take() returns nothing but Damaged,
 * because after one wrong value there is no telling where the next message begins. The connection must be closed.
 *
 * **When the sender stops part of the way through a message.** That message never becomes complete, and nothing after it can be received.
 * time_waiting_for_reserved_message() says how long the receiver has been waiting for it, so that the caller can close
 * the connection when it has been too long.
 *
 * **When the connection has closed.** Call connection_closed(). What the sender had completed can still be taken, but never more than the ring
 * buffer can hold, so a program that goes on writing cannot keep this one reading for ever.
 *
 * The design, and the reasons for it, are in docs/framework/shared_memory_between_programs.md.
 *
 * @tparam Observer Is told before each step, so that a test can stop the reader at any point or change the memory there. In ordinary use
 *         the default is used, which does nothing.
 */
template <typename Observer = NoSharedRingBufferObserver> class SharedRingBufferReader {
  public:
    ~SharedRingBufferReader() = default;
    SharedRingBufferReader(const SharedRingBufferReader&) = delete;
    SharedRingBufferReader& operator=(const SharedRingBufferReader&) = delete;

    /**
     * @param[in] sender_part The part of the memory the sending program writes.
     * @param[in] reader_part The part of the memory this program writes.
     * @param[in] slot_count The number of slots the ring buffer was made with.
     * @param[in] longest_message The longest message the connection carries. A longer one is taken as damage.
     * @param[in] wake_writer Wakes the writer. Called on the reading thread, when the writer has said that it waits for room.
     * @param[in] observer Called at each step.
     */
    SharedRingBufferReader(const SharedRingBufferSenderPart& sender_part, SharedRingBufferReaderPart& reader_part, int64_t slot_count, int64_t longest_message,
                           std::function<void()> wake_writer, Observer observer = Observer())
        : sender_part_(sender_part)
        , reader_part_(reader_part)
        , marks_(sender_part.marks())
        , words_(sender_part.words(slot_count))
        , slot_count_(slot_count)
        , longest_message_(longest_message)
        , wake_writer_(std::move(wake_writer))
        , observer_(std::move(observer)) {
        SharedRingBufferSenderPart::check_slot_count(slot_count);
        if (longest_message < 1 || longest_message > SharedRingBufferSenderPart::longest_message(slot_count)) {
            throw PreconditionAssertion("SharedRingBufferReader: the ring buffer cannot hold the longest message", __FILE__, __LINE__);
        }
        if (!wake_writer_) {
            throw PreconditionAssertion("SharedRingBufferReader: needs a way to wake the writer", __FILE__, __LINE__);
        }
        copy_.resize(static_cast<size_t>(longest_message + 7) / 8);
    }

    /// Takes the next message, if it is complete. Never waits. After Message, message() holds it.
    [[nodiscard]] SharedRingBufferTakeOutcome take() {
        if (damage_ != SharedRingBufferDamage::None) {
            return SharedRingBufferTakeOutcome::Damaged;
        }
        if (position_ >= stop_at_position_) {
            return SharedRingBufferTakeOutcome::Nothing;
        }
        const int64_t mark = load(marks_[SharedRingBufferSenderPart::slot_of(position_, slot_count_)], std::memory_order_acquire);
        if (mark != position_ + 1) {
            return nothing_unless_damaged(mark);
        }
        observer_(SharedRingBufferStep::ReaderFoundMark);
        const auto length = static_cast<int64_t>(load(word(0), std::memory_order_acquire));
        const uint64_t check_value = load(word(1), std::memory_order_acquire);
        if (length < 1 || length > longest_message_) {
            return damaged(SharedRingBufferDamage::ImpossibleLength);
        }
        observer_(SharedRingBufferStep::ReaderReadHeader);
        // Each word is read with acquire, so if one was written for a later message, the reserved position read below is at
        // least the one published before that message was written.
        const auto word_count = static_cast<size_t>(length + 7) / 8;
        for (size_t index = 0; index < word_count; ++index) {
            copy_[index] = load(word(SharedRingBufferSenderPart::header_words + static_cast<int64_t>(index)), std::memory_order_acquire);
        }
        observer_(SharedRingBufferStep::ReaderCopiedMessage);
        if (load(sender_part_.published_reserved_position, std::memory_order_acquire) > position_ + slot_count_) {
            return damaged(SharedRingBufferDamage::ReservedAgainWhileCopying);
        }
        if (check_value != SharedRingBufferSenderPart::check_value(position_, length, Crc32c::compute(copy_.data(), static_cast<size_t>(length)))) {
            return damaged(SharedRingBufferDamage::WrongCheckValue);
        }
        length_ = length;
        position_ += SharedRingBufferSenderPart::slots_for(length);
        store(reader_part_.read_position, position_, std::memory_order_seq_cst);
        observer_(SharedRingBufferStep::ReaderFreedSlots);
        wake_writer_waiting_for_room();
        return SharedRingBufferTakeOutcome::Message;
    }

    /**
     * @brief The connection has closed. The messages already complete can still be taken, and no more than the ring buffer holds.
     *
     * The limit is worked out from this program's own numbers. A sender that is still running, and goes on writing, whatever it
     * writes, cannot keep this program reading. Calling this again changes nothing.
     */
    void connection_closed() {
        if (stop_at_position_ == no_limit) {
            stop_at_position_ = position_ + slot_count_;
        }
    }

    /// The message last taken. It stays as it is until the next call of take.
    [[nodiscard]] SimpleSpan<const uint8_t> message() const {
        return SimpleSpan<const uint8_t>(reinterpret_cast<const uint8_t*>(copy_.data()), static_cast<size_t>(length_));
    }

    /// What was wrong with the memory, or None.
    [[nodiscard]] SharedRingBufferDamage damage() const {
        return damage_;
    }

    /// The position up to which messages have been taken.
    [[nodiscard]] int64_t position() const {
        return position_;
    }

    /**
     * @brief Says that this thread is about to sleep until there is a message, and looks once more whether there is.
     * The thread must also wake by itself now and then, and take again: if the flag this sets were damaged, no writer would
     * wake it.
     *
     * @return Whether there is still none, so that the thread may sleep. If not, stopped_sleeping has been called.
     */
    [[nodiscard]] bool may_sleep() {
        store(reader_part_.reader_sleeps, uint64_t{1}, std::memory_order_seq_cst);
        observer_(SharedRingBufferStep::SleeperSetFlag);
        if (load(marks_[SharedRingBufferSenderPart::slot_of(position_, slot_count_)], std::memory_order_seq_cst) <= position_) {
            return true;
        }
        stopped_sleeping();
        return false;
    }

    /// The thread is awake, so a writer need not wake it.
    void stopped_sleeping() {
        store(reader_part_.reader_sleeps, uint64_t{0}, std::memory_order_seq_cst);
    }

    /**
     * @brief How long slots have been reserved for the next message without its being completed. To be asked after take has
     *        found nothing, so that a sending thread that has stopped part of the way through a message does not hold up
     *        the connection for ever.
     *
     * The time is counted from the first time this is asked while waiting for that message, so it must be asked now and then.
     *
     * @param[in] now The time.
     * @return Zero if no slots are reserved for a next message.
     */
    [[nodiscard]] std::chrono::nanoseconds time_waiting_for_reserved_message(std::chrono::steady_clock::time_point now) {
        if (load(sender_part_.published_reserved_position, std::memory_order_acquire) == position_) {
            waiting_for_position_ = no_position;
            return std::chrono::nanoseconds::zero();
        }
        if (waiting_for_position_ != position_) {
            waiting_for_position_ = position_;
            waiting_since_ = now;
        }
        return now - waiting_since_;
    }

  private:
    static constexpr int64_t no_position = -1;
    static constexpr int64_t no_limit = std::numeric_limits<int64_t>::max();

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

    [[nodiscard]] SharedRingBufferTakeOutcome damaged(SharedRingBufferDamage damage) {
        damage_ = damage;
        return SharedRingBufferTakeOutcome::Damaged;
    }

    /**
     * There is no message, so a writer that waits for room must be able to see that everything has been read. If the position
     * published for it has been damaged, and to one it can believe, it would wait for room and the reader for a message, for ever.
     */
    [[nodiscard]] SharedRingBufferTakeOutcome nothing_unless_damaged(int64_t mark) {
        if (mark > position_ + 1) {
            return damaged(SharedRingBufferDamage::LaterMark);
        }
        if (load(reader_part_.read_position, std::memory_order_relaxed) != position_) {
            return damaged(SharedRingBufferDamage::PublishedReadPositionChanged);
        }
        return SharedRingBufferTakeOutcome::Nothing;
    }

    /// Wakes the writer if it waits, once half the slots are free, so that it is not woken for every message.
    void wake_writer_waiting_for_room() {
        const int64_t reserved = load(sender_part_.published_reserved_position, std::memory_order_seq_cst);
        // Compared with a sum of this program's own numbers, because one made with a hostile program's number could overflow.
        if (reserved > position_ + slot_count_ / 2) {
            return;
        }
        if (load(sender_part_.writer_waits_for_room, std::memory_order_seq_cst) != 0) {
            wake_writer_();
        }
    }

    /// A word of the message at the reader's position.
    [[nodiscard]] const std::atomic<uint64_t>& word(int64_t index) const {
        return words_[SharedRingBufferSenderPart::word_of(position_, index, slot_count_)];
    }

    const SharedRingBufferSenderPart& sender_part_;
    SharedRingBufferReaderPart& reader_part_;
    const std::atomic<int64_t>* marks_;
    const std::atomic<uint64_t>* words_;
    int64_t slot_count_;
    int64_t longest_message_;
    std::function<void()> wake_writer_;
    Observer observer_;
    std::vector<uint64_t> copy_;
    int64_t position_{0};
    int64_t length_{0};
    /// No message that starts here or later is taken.
    int64_t stop_at_position_{no_limit};
    int64_t waiting_for_position_{no_position};
    std::chrono::steady_clock::time_point waiting_since_;
    SharedRingBufferDamage damage_{SharedRingBufferDamage::None};
};

} // namespaces

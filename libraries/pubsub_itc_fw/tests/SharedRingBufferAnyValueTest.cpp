// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <cstddef>
#include <cstdint>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstring>
#include <limits>
#include <set>
#include <string>
#include <vector>

#include <gtest/gtest.h>

#include <pubsub_itc_fw/Crc32c.hpp>
#include <pubsub_itc_fw/SharedRingBufferOutcome.hpp>
#include <pubsub_itc_fw/SharedRingBufferReader.hpp>
#include <pubsub_itc_fw/SharedRingBufferSenderPart.hpp>
#include <pubsub_itc_fw/SharedRingBufferStep.hpp>
#include <pubsub_itc_fw/SharedRingBufferWriter.hpp>
#include <pubsub_itc_fw/SimpleSpan.hpp>
#include <pubsub_itc_fw/tests_common/SharedRingBufferForTest.hpp>

/*
 * One of the two programs is hostile, and may change everything in its part of the memory at once, before every single read the
 * other makes. The other program learns nothing of the memory but what its reads return, so whatever a hostile program does is the
 * same as each read returning a value of its choice. These tests try every combination of such values, two messages deep.
 *
 * A value can be any of 2 to the power of 64, so for each read eight are tried: the right one, and those at and beyond each
 * limit it is compared with, where the code could go one way or the other.
 */

namespace pubsub_itc_fw::tests {

namespace {

using tests_common::SharedRingBufferForTest;

constexpr size_t values_tried = 8;
using Values = std::array<uint64_t, values_tried>;

constexpr int64_t slot_count = 2;
/// Its header included, a message of this length takes both slots.
constexpr int64_t longest_message = 56;
/// With its header, a message of this length fills one slot exactly.
constexpr int64_t fills_one_slot = SharedRingBufferSenderPart::slot_bytes - SharedRingBufferSenderPart::header_bytes;
constexpr int64_t smallest_number = std::numeric_limits<int64_t>::min();
constexpr int64_t largest_number = std::numeric_limits<int64_t>::max();
/// No call may use the shared memory more often than this, whatever it finds there.
constexpr int most_uses_in_one_call = 20;
/// Zero is no, and anything else is yes.
constexpr Values flags{0, 1, 2, 0x100, 0x100000000ULL, 0x8000000000000000ULL, std::numeric_limits<uint64_t>::max(), 0xffULL};

Values from_signed(const std::array<int64_t, 8>& numbers) {
    Values values{};
    std::transform(numbers.begin(), numbers.end(), values.begin(), [](int64_t number) { return static_cast<uint64_t>(number); });
    return values;
}

/// Thrown out of a read that returned a value already tried there, because all that would follow has been tried.
struct AlreadyTried {};

/// Which of the values each read returns, so that every combination is tried once.
class EveryCombination {
  public:
    void start_again() {
        reads_ = 0;
        uses_ = 0;
        history_.clear();
    }

    /// Which of the eight values the next read is to return.
    [[nodiscard]] size_t choice() const {
        return reads_ < choices_.size() ? choices_[reads_] : 0;
    }

    void used() {
        ++uses_;
    }

    void loaded(uint64_t value) {
        const bool first_time_here = reads_ == choices_.size();
        if (first_time_here) {
            choices_.push_back(0);
            tried_.emplace_back();
        }
        const bool choice_is_new = reads_ + 1 == choices_.size();
        ++reads_;
        history_.push_back(value);
        if (choice_is_new && !tried_.back().insert(value).second) {
            throw AlreadyTried{};
        }
    }

    /// Goes on to the next combination. False when every one has been tried.
    [[nodiscard]] bool next() {
        while (!choices_.empty() && choices_.back() + 1 == values_tried) {
            choices_.pop_back();
            tried_.pop_back();
        }
        if (choices_.empty()) {
            return false;
        }
        ++choices_.back();
        return true;
    }

    /// What has been read since start_again, in order.
    [[nodiscard]] const std::vector<uint64_t>& history() const {
        return history_;
    }

    [[nodiscard]] int uses() const {
        return uses_;
    }

  private:
    std::vector<size_t> choices_;
    std::vector<std::set<uint64_t>> tried_;
    std::vector<uint64_t> history_;
    size_t reads_{0};
    int uses_{0};
};

/// Changes the memory before each use of it.
template <typename Change> class ChangesMemory {
  public:
    ChangesMemory(EveryCombination& combination, Change& change) : combination_(&combination), change_(&change) {}

    void operator()(SharedRingBufferStep step) const {
        if (step == SharedRingBufferStep::AboutToUseSharedMemory) {
            combination_->used();
            (*change_)(combination_->choice());
        }
    }

    void loaded(uint64_t value) const {
        combination_->loaded(value);
    }

  private:
    EveryCombination* combination_;
    Change* change_;
};

/// The words of a message whose first word and whose others are each one of two. Words after the second never vary.
uint64_t content_word(int64_t index, size_t choice) {
    return index < 2 && choice % 2 == 1 ? 0x0101010101010101ULL : 0x7f7f7f7f7f7f7f7fULL;
}

uint64_t right_check_value(int64_t position, int64_t length, size_t first_word, size_t second_word) {
    std::array<uint64_t, static_cast<size_t>(longest_message / 8)> content{};
    for (size_t index = 0; index < content.size(); ++index) {
        content.at(index) = content_word(static_cast<int64_t>(index), index == 0 ? first_word : second_word);
    }
    return SharedRingBufferSenderPart::check_value(position, length, Crc32c::compute(content.data(), static_cast<size_t>(length)));
}

/// Gives every value in the sender's part one of the eight that matter to a reader at a position.
void change_sender_part(SharedRingBufferForTest& buffer, const EveryCombination& combination, int64_t position, size_t choice) {
    static const Values lengths = from_signed({1, fills_one_slot, longest_message, longest_message + 1, 0, -1, smallest_number, largest_number});
    const Values marks = from_signed({position + 1, 0, position, position + 2, position + 1 + slot_count, -1, smallest_number, largest_number});
    const Values reserved = from_signed({position + 1, position, position + slot_count, position + slot_count + 1, 0, -1, smallest_number, largest_number});
    // The check value is read next after the length, so the last value read is the length it has to be for.
    const auto last_read = combination.history().empty() ? 0 : static_cast<int64_t>(combination.history().back());
    uint64_t check_value = choice == 6 ? 0 : std::numeric_limits<uint64_t>::max();
    if (last_read >= 1 && last_read <= longest_message && choice < 6) {
        const int64_t for_position = choice == 4 ? position + slot_count : position;
        const int64_t for_length = choice == 5 ? last_read - 1 : last_read;
        check_value = right_check_value(for_position, for_length, choice % 2, choice / 2 % 2);
    }
    buffer.mark(position).store(static_cast<int64_t>(marks.at(choice)));
    buffer.word(position, 0).store(lengths.at(choice));
    buffer.word(position, 1).store(check_value);
    for (int64_t index = 0; index < longest_message / 8; ++index) {
        buffer.word(position, SharedRingBufferSenderPart::header_words + index).store(content_word(index, choice));
    }
    buffer.sender_part().published_reserved_position.store(static_cast<int64_t>(reserved.at(choice)));
    buffer.sender_part().writer_waits_for_room.store(flags.at(choice));
}

} // namespaces

TEST(SharedRingBufferAnyValueTest, WhateverEachReadReturnsTheReaderTakesOnlyTheNextMessageWhole) {
    EveryCombination combination;
    std::array<int64_t, 6> damage_found{};
    int64_t combinations = 0;
    int64_t messages = 0;
    int64_t nothing_found = 0;
    int64_t writer_woken = 0;
    do {
        ++combinations;
        combination.start_again();
        SharedRingBufferForTest buffer(slot_count);
        int64_t position = 0;
        auto change = [&](size_t choice) { change_sender_part(buffer, combination, position, choice); };
        using Observer = ChangesMemory<decltype(change)>;
        SharedRingBufferReader<Observer> reader(
            buffer.sender_part(), buffer.reader_part(), slot_count, longest_message, [&] { ++writer_woken; }, Observer(combination, change));
        try {
            for (int message = 0; message < 2; ++message) {
                const size_t reads_before = combination.history().size();
                const int uses_before = combination.uses();
                const SharedRingBufferTakeOutcome outcome = reader.take();
                ASSERT_LE(combination.uses() - uses_before, most_uses_in_one_call);
                if (outcome == SharedRingBufferTakeOutcome::Message) {
                    ++messages;
                    const uint64_t* read = combination.history().data() + reads_before;
                    const SimpleSpan<const uint8_t> content = reader.message();
                    const auto length = static_cast<int64_t>(content.size());
                    ASSERT_EQ(read[0], static_cast<uint64_t>(position + 1)) << "the mark was not for the next message";
                    ASSERT_EQ(read[1], static_cast<uint64_t>(length));
                    ASSERT_LE(length, longest_message);
                    ASSERT_EQ(std::memcmp(content.data(), read + 3, content.size()), 0) << "not the bytes that were read";
                    ASSERT_EQ(read[2], SharedRingBufferSenderPart::check_value(position, length, Crc32c::compute(content.data(), content.size())));
                    ASSERT_EQ(reader.position(), position + SharedRingBufferSenderPart::slots_for(length)) << "went past a message not taken";
                    position = reader.position();
                } else if (outcome == SharedRingBufferTakeOutcome::Damaged) {
                    ++damage_found.at(static_cast<size_t>(reader.damage()));
                    const int uses = combination.uses();
                    ASSERT_EQ(reader.take(), SharedRingBufferTakeOutcome::Damaged);
                    ASSERT_EQ(combination.uses(), uses) << "looked at memory known to be damaged";
                    break;
                } else {
                    ++nothing_found;
                    ASSERT_GE(reader.time_waiting_for_reserved_message(std::chrono::steady_clock::time_point{}).count(), 0);
                    if (reader.may_sleep()) {
                        reader.stopped_sleeping();
                    }
                    break;
                }
                ASSERT_EQ(buffer.reader_part().read_position.load(), position);
            }
            ASSERT_EQ(reader.position(), position) << "moved on without a message";
        } catch (const AlreadyTried&) {
            --combinations;
        }
    } while (combination.next());

    RecordProperty("combinations", std::to_string(combinations));
    EXPECT_GT(combinations, 100'000);
    EXPECT_GT(messages, 0);
    EXPECT_GT(nothing_found, 0);
    EXPECT_GT(writer_woken, 0);
    for (const SharedRingBufferDamage damage : {SharedRingBufferDamage::LaterMark, SharedRingBufferDamage::ImpossibleLength,
                                                SharedRingBufferDamage::WrongCheckValue, SharedRingBufferDamage::ReservedAgainWhileCopying}) {
        EXPECT_GT(damage_found.at(static_cast<size_t>(damage)), 0) << static_cast<int>(damage);
    }
    EXPECT_EQ(damage_found.at(static_cast<size_t>(SharedRingBufferDamage::PublishedReadPositionChanged)), 0) << "only the reader can write that";
}

TEST(SharedRingBufferAnyValueTest, WhateverEachReadReturnsTheWriterNeverOverwritesWhatTheReaderHasNotFreed) {
    int64_t combinations = 0;
    int64_t sent = 0;
    int64_t full = 0;
    int64_t refused = 0;
    int64_t reader_woken = 0;
    for (int lengths = 0; lengths < 8; ++lengths) {
        EveryCombination combination;
        do {
            ++combinations;
            combination.start_again();
            SharedRingBufferForTest buffer(slot_count);
            int64_t reserved = 0;
            auto change = [&](size_t choice) {
                const Values positions = from_signed({reserved, 0, reserved - slot_count, reserved - 1, reserved + 1, -1, smallest_number, largest_number});
                buffer.reader_part().read_position.store(static_cast<int64_t>(positions.at(choice)));
                buffer.reader_part().reader_sleeps.store(flags.at(choice));
            };
            using Observer = ChangesMemory<decltype(change)>;
            SharedRingBufferWriter<Observer> writer(
                buffer.sender_part(), buffer.reader_part(), slot_count, [&] { ++reader_woken; }, Observer(combination, change));
            int64_t freed = 0;
            try {
                for (int message = 0; message < 3; ++message) {
                    const std::vector<uint8_t> content(
                        ((lengths >> message) & 1) == 0 ? static_cast<size_t>(fills_one_slot) : static_cast<size_t>(longest_message), 7);
                    const int64_t slots = SharedRingBufferSenderPart::slots_for(static_cast<int64_t>(content.size()));
                    const size_t reads_before = combination.history().size();
                    const int uses_before = combination.uses();
                    const SharedRingBufferSendOutcome outcome = writer.send(content);
                    ASSERT_LE(combination.uses() - uses_before, most_uses_in_one_call);
                    const auto read_position = static_cast<int64_t>(combination.history().at(reads_before));
                    if (outcome == SharedRingBufferSendOutcome::Sent) {
                        ++sent;
                        ASSERT_GE(read_position, freed) << "believed a reader that went back";
                        ASSERT_LE(read_position, reserved) << "believed a reader that had read what was not sent";
                        ASSERT_LE(reserved + slots, read_position + slot_count) << "overwrote what had not been read";
                        freed = read_position;
                        reserved += slots;
                    } else if (outcome == SharedRingBufferSendOutcome::ReaderPositionDamaged) {
                        ++refused;
                        ASSERT_TRUE(read_position < freed || read_position > reserved);
                        break;
                    } else {
                        ++full;
                        freed = read_position;
                        if (writer.may_wait_for_room(static_cast<int64_t>(content.size()))) {
                            writer.stopped_waiting_for_room();
                        }
                    }
                    ASSERT_EQ(writer.reserved_position(), reserved);
                }
            } catch (const AlreadyTried&) {
                --combinations;
            }
        } while (combination.next());
    }
    RecordProperty("combinations", std::to_string(combinations));
    EXPECT_GT(combinations, 1000);
    EXPECT_GT(sent, 0);
    EXPECT_GT(full, 0);
    EXPECT_GT(refused, 0);
    EXPECT_GT(reader_woken, 0);
}

} // namespaces

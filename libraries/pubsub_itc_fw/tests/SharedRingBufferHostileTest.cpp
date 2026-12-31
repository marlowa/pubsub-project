// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <cstddef>
#include <cstdint>

#include <array>
#include <atomic>
#include <chrono>
#include <limits>
#include <random>
#include <thread>
#include <vector>

#include <gtest/gtest.h>

#include <pubsub_itc_fw/SharedRingBufferOutcome.hpp>
#include <pubsub_itc_fw/SharedRingBufferSenderPart.hpp>
#include <pubsub_itc_fw/SharedRingBufferStep.hpp>
#include <pubsub_itc_fw/SimpleSpan.hpp>
#include <pubsub_itc_fw/tests_common/SharedRingBufferForTest.hpp>

/*
 * One of the two programs is hostile. It writes whatever it likes into its own part of the memory, between any two steps of the
 * other, and knows how the check value is worked out. It can send false messages, as it could over a socket. It must not be able
 * to make the other read or write outside the memory, overflow a sum, or go on for ever. Building the tests with
 * -fsanitize=address,undefined is what shows the first two.
 */

namespace pubsub_itc_fw::tests {

namespace {

using std::chrono::steady_clock;

using tests_common::SharedRingBufferForTest;

constexpr int64_t slot_count = 8;
constexpr int rounds = 20'000;
constexpr int takes_each_round = 6;

/// Chooses values that are likely to be believed, or to break arithmetic.
class HostileValues {
  public:
    explicit HostileValues(uint64_t seed) : random_(seed) {}

    [[nodiscard]] int64_t near(int64_t position) {
        static constexpr std::array<int64_t, 6> extremes{std::numeric_limits<int64_t>::min(),     std::numeric_limits<int64_t>::min() + 1, -1, 0,
                                                         std::numeric_limits<int64_t>::max() - 1, std::numeric_limits<int64_t>::max()};
        if (below(4) == 0) {
            return extremes.at(below(extremes.size()));
        }
        return position + static_cast<int64_t>(below(2 * slot_count + 3)) - slot_count - 1;
    }

    [[nodiscard]] size_t below(size_t limit) {
        return static_cast<size_t>(random_() % limit);
    }

  private:
    std::mt19937_64 random_;
};

void write_anything_in_sender_part(SharedRingBufferForTest& buffer, HostileValues& values, int64_t position) {
    const auto slot = static_cast<int64_t>(values.below(slot_count));
    const size_t choice = values.below(5);
    if (choice == 0) {
        buffer.mark(slot).store(values.near(position));
    } else if (choice == 1) {
        buffer.word(slot, 0).store(static_cast<uint64_t>(values.near(0)));
    } else if (choice == 2) {
        buffer.sender_part().published_reserved_position.store(values.near(position));
    } else if (choice == 3) {
        buffer.sender_part().writer_waits_for_room.store(static_cast<uint64_t>(values.near(0)));
    } else {
        // A forged message that is right in every way but its content.
        const auto length = static_cast<int64_t>(1 + values.below(static_cast<size_t>(SharedRingBufferSenderPart::longest_message(slot_count))));
        buffer.word(position, 0).store(static_cast<uint64_t>(length));
        buffer.word(position, 1).store(buffer.check_value_of(position, length));
        buffer.mark(position).store(position + 1);
    }
}

} // namespaces

TEST(SharedRingBufferHostileTest, AHostileSenderCanOnlySendFalseMessagesOrBeRefused) {
    int messages = 0;
    int refusals = 0;
    for (int round = 0; round < rounds; ++round) {
        SharedRingBufferForTest buffer(slot_count);
        HostileValues values(static_cast<uint64_t>(round));
        int64_t position = 0;
        auto reader =
            buffer.reader(SharedRingBufferForTest::nothing_to_wake, [&](SharedRingBufferStep) { write_anything_in_sender_part(buffer, values, position); });
        for (int attempt = 0; attempt < takes_each_round; ++attempt) {
            write_anything_in_sender_part(buffer, values, position);
            const SharedRingBufferTakeOutcome outcome = reader.take();
            if (outcome == SharedRingBufferTakeOutcome::Message) {
                ++messages;
                const SimpleSpan<const uint8_t> message = reader.message();
                ASSERT_GE(message.size(), 1U);
                ASSERT_LE(message.size(), static_cast<size_t>(SharedRingBufferSenderPart::longest_message(slot_count)));
                // Every byte is looked at, so that one outside the reader's own copy would be reported.
                uint64_t sum = 0;
                for (const uint8_t byte : message) {
                    sum += byte;
                }
                ASSERT_LE(sum, message.size() * 255);
            } else if (outcome == SharedRingBufferTakeOutcome::Damaged) {
                ++refusals;
                ASSERT_EQ(reader.take(), SharedRingBufferTakeOutcome::Damaged);
                break;
            } else if (reader.may_sleep()) {
                reader.stopped_sleeping();
            }
            EXPECT_GE(reader.time_waiting_for_reserved_message(steady_clock::now()).count(), 0);
            ASSERT_GE(reader.position(), position);
            position = reader.position();
        }
    }
    EXPECT_GT(messages, rounds / 10);
    EXPECT_GT(refusals, rounds / 10);
}

TEST(SharedRingBufferHostileTest, AHostileReaderCanOnlyStopTheSender) {
    int sent = 0;
    int refusals = 0;
    for (int round = 0; round < rounds; ++round) {
        SharedRingBufferForTest buffer(slot_count);
        HostileValues values(static_cast<uint64_t>(round));
        int64_t position = 0;
        const auto write_anything = [&] {
            buffer.reader_part().read_position.store(values.near(position));
            buffer.reader_part().reader_sleeps.store(static_cast<uint64_t>(values.near(0)));
        };
        auto writer = buffer.writer(SharedRingBufferForTest::nothing_to_wake, [&](SharedRingBufferStep) { write_anything(); });
        for (int attempt = 0; attempt < takes_each_round; ++attempt) {
            write_anything();
            const std::vector<uint8_t> message(1 + values.below(static_cast<size_t>(SharedRingBufferSenderPart::longest_message(slot_count))));
            const SharedRingBufferSendOutcome outcome = writer.send(message);
            if (outcome == SharedRingBufferSendOutcome::Sent) {
                ++sent;
                position += SharedRingBufferSenderPart::slots_for(static_cast<int64_t>(message.size()));
            } else if (outcome == SharedRingBufferSendOutcome::ReaderPositionDamaged) {
                ++refusals;
            } else if (writer.may_wait_for_room(static_cast<int64_t>(message.size()))) {
                writer.stopped_waiting_for_room();
            }
        }
    }
    EXPECT_GT(sent, rounds / 10);
    EXPECT_GT(refusals, rounds / 10);
}

TEST(SharedRingBufferHostileTest, AHostileSenderWritingAllTheTimeOnAnotherThreadCanDoNoMore) {
    constexpr int connections = 400;
    int messages = 0;
    for (int connection = 0; connection < connections; ++connection) {
        SharedRingBufferForTest buffer(slot_count);
        std::atomic<int64_t> position{0};
        std::atomic<bool> stop{false};
        std::thread hostile([&] {
            HostileValues values(static_cast<uint64_t>(connection));
            while (!stop.load()) {
                write_anything_in_sender_part(buffer, values, position.load());
            }
        });
        auto reader = buffer.reader();
        for (int attempt = 0; attempt < 5000; ++attempt) {
            const SharedRingBufferTakeOutcome outcome = reader.take();
            if (outcome == SharedRingBufferTakeOutcome::Damaged) {
                break;
            }
            if (outcome == SharedRingBufferTakeOutcome::Message) {
                ++messages;
                EXPECT_LE(reader.message().size(), static_cast<size_t>(SharedRingBufferSenderPart::longest_message(slot_count)));
                position.store(reader.position());
            }
        }
        stop.store(true);
        hostile.join();
    }
    EXPECT_GT(messages, 0);
}

TEST(SharedRingBufferHostileTest, AHostileSenderThatGoesOnWritingAfterTheConnectionClosedCannotKeepTheReaderReading) {
    for (int64_t taken_before = 0; taken_before < 2 * slot_count; ++taken_before) {
        SharedRingBufferForTest buffer(slot_count);
        auto writer = buffer.writer();
        auto reader = buffer.reader();
        const std::vector<uint8_t> message(1, 7);
        // Says that no end of messages has been reserved, and has the next one ready whenever the reader looks.
        const auto take_the_next = [&] {
            EXPECT_EQ(writer.send(message), SharedRingBufferSendOutcome::Sent);
            buffer.sender_part().published_reserved_position.store(reader.position() + slot_count);
            return reader.take();
        };
        for (int64_t count = 0; count < taken_before; ++count) {
            ASSERT_EQ(take_the_next(), SharedRingBufferTakeOutcome::Message);
        }
        reader.connection_closed();
        for (int64_t count = 0; count < slot_count; ++count) {
            ASSERT_EQ(take_the_next(), SharedRingBufferTakeOutcome::Message);
            reader.connection_closed();
        }
        EXPECT_EQ(take_the_next(), SharedRingBufferTakeOutcome::Nothing);
        EXPECT_EQ(reader.take(), SharedRingBufferTakeOutcome::Nothing);
    }
}

TEST(SharedRingBufferHostileTest, EveryMessageCompleteWhenTheConnectionClosedIsTaken) {
    SharedRingBufferForTest buffer(slot_count);
    auto writer = buffer.writer();
    auto reader = buffer.reader();
    const std::vector<uint8_t> message(1, 7);
    for (int64_t count = 0; count < slot_count; ++count) {
        ASSERT_EQ(writer.send(message), SharedRingBufferSendOutcome::Sent);
    }
    ASSERT_EQ(writer.send(message), SharedRingBufferSendOutcome::Full);
    reader.connection_closed();
    for (int64_t count = 0; count < slot_count; ++count) {
        ASSERT_EQ(reader.take(), SharedRingBufferTakeOutcome::Message);
    }
    EXPECT_EQ(reader.take(), SharedRingBufferTakeOutcome::Nothing);
}

} // namespaces

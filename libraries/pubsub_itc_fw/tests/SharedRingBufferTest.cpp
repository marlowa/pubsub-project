// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <cstddef>
#include <cstdint>

#include <chrono>
#include <string>
#include <string_view>

#include <gtest/gtest.h>

#include <pubsub_itc_fw/PreconditionAssertion.hpp>
#include <pubsub_itc_fw/SharedRingBufferOutcome.hpp>
#include <pubsub_itc_fw/SharedRingBufferSenderPart.hpp>
#include <pubsub_itc_fw/SharedRingBufferStep.hpp>
#include <pubsub_itc_fw/SimpleSpan.hpp>
#include <pubsub_itc_fw/tests_common/SharedRingBufferForTest.hpp>

namespace pubsub_itc_fw::tests {

namespace {

using tests_common::SharedRingBufferForTest;

using SendOutcome = SharedRingBufferSendOutcome;
using TakeOutcome = SharedRingBufferTakeOutcome;
using Damage = SharedRingBufferDamage;
using Step = SharedRingBufferStep;

SimpleSpan<const uint8_t> bytes_of(std::string_view text) {
    return SimpleSpan<const uint8_t>(reinterpret_cast<const uint8_t*>(text.data()), text.size());
}

std::string text_of(const SharedRingBufferForTest::Reader& reader) {
    const SimpleSpan<const uint8_t> message = reader.message();
    return std::string(message.begin(), message.end());
}

/// A message that takes this many slots.
std::string message_of_slots(int64_t slots, char letter) {
    return std::string(static_cast<size_t>(SharedRingBufferSenderPart::longest_message(slots)), letter);
}

} // namespaces

TEST(SharedRingBufferTest, MessagesOfEveryLengthArriveWholeAndInOrderAsTheBufferGoesRound) {
    SharedRingBufferForTest buffer(4);
    auto writer = buffer.writer(0);
    auto reader = buffer.reader();
    for (int round = 0; round < 3; ++round) {
        for (int64_t length = 1; length <= buffer.longest_message(); ++length) {
            const std::string sent(static_cast<size_t>(length), static_cast<char>('a' + (length + round) % 26));
            ASSERT_EQ(writer.send(bytes_of(sent)), SendOutcome::Sent) << length;
            ASSERT_EQ(reader.take(), TakeOutcome::Message) << length;
            ASSERT_EQ(text_of(reader), sent);
            ASSERT_EQ(reader.take(), TakeOutcome::Nothing);
        }
    }
}

TEST(SharedRingBufferTest, AMessageGoesOnFromTheLastSlotToTheFirst) {
    // The example in docs/framework/shared_memory_between_programs.md, with a buffer of four slots: A, B and then C, which wraps round.
    SharedRingBufferForTest buffer(4);
    auto writer = buffer.writer(0);
    auto reader = buffer.reader();
    ASSERT_EQ(writer.send(bytes_of(message_of_slots(2, 'A'))), SendOutcome::Sent);
    ASSERT_EQ(writer.send(bytes_of(message_of_slots(1, 'B'))), SendOutcome::Sent);
    ASSERT_EQ(writer.send(bytes_of(message_of_slots(3, 'C'))), SendOutcome::Full);
    ASSERT_EQ(reader.take(), TakeOutcome::Message);
    ASSERT_EQ(writer.send(bytes_of(message_of_slots(3, 'C'))), SendOutcome::Sent);
    ASSERT_EQ(writer.send(bytes_of(message_of_slots(1, 'D'))), SendOutcome::Full);
    ASSERT_EQ(reader.take(), TakeOutcome::Message);
    EXPECT_EQ(text_of(reader), message_of_slots(1, 'B'));
    ASSERT_EQ(reader.take(), TakeOutcome::Message);
    EXPECT_EQ(text_of(reader), message_of_slots(3, 'C'));
    EXPECT_EQ(reader.position(), 6);
}

TEST(SharedRingBufferTest, AMessageIsNotTakenAtAnyStepBeforeItsMarkIsSet) {
    SharedRingBufferForTest buffer(4);
    auto reader = buffer.reader();
    int looks_before_the_mark = 0;
    bool taken = false;
    auto writer = buffer.writer(0, SharedRingBufferForTest::nothing_to_wake, [&](Step step) {
        if (step == Step::WriterSetMark) {
            taken = reader.take() == TakeOutcome::Message;
        } else if (!taken) {
            ++looks_before_the_mark;
            EXPECT_EQ(reader.take(), TakeOutcome::Nothing) << "at look " << looks_before_the_mark;
        }
    });
    ASSERT_EQ(writer.send(bytes_of("order")), SendOutcome::Sent);
    EXPECT_TRUE(taken);
    EXPECT_GT(looks_before_the_mark, 5);
}

TEST(SharedRingBufferTest, WhatASecondWriterCompletesWaitsBehindAMessageReservedBeforeIt) {
    SharedRingBufferForTest buffer(8);
    auto reader = buffer.reader();
    auto second = buffer.writer(1);
    auto first = buffer.writer(0, SharedRingBufferForTest::nothing_to_wake, [&](Step step) {
        if (step == Step::WriterReservedSlots) {
            ASSERT_EQ(second.send(bytes_of("later")), SendOutcome::Sent);
            ASSERT_EQ(reader.take(), TakeOutcome::Nothing);
        }
    });
    ASSERT_EQ(first.send(bytes_of("earlier")), SendOutcome::Sent);
    ASSERT_EQ(reader.take(), TakeOutcome::Message);
    EXPECT_EQ(text_of(reader), "earlier");
    ASSERT_EQ(reader.take(), TakeOutcome::Message);
    EXPECT_EQ(text_of(reader), "later");
}

TEST(SharedRingBufferTest, AWriterThatPublishesLateDoesNotLowerThePublishedPosition) {
    SharedRingBufferForTest buffer(8);
    auto second = buffer.writer(1);
    auto first = buffer.writer(0, SharedRingBufferForTest::nothing_to_wake, [&](Step step) {
        if (step == Step::WriterReservedSlots) {
            ASSERT_EQ(second.send(bytes_of("later")), SendOutcome::Sent);
        }
    });
    ASSERT_EQ(first.send(bytes_of("earlier")), SendOutcome::Sent);
    EXPECT_EQ(buffer.sender_part().published_reserved_position.load(), 2);
}

TEST(SharedRingBufferTest, AWriterWhoseSlotsAnotherTookTriesAgain) {
    SharedRingBufferForTest buffer(8);
    auto reader = buffer.reader();
    auto second = buffer.writer(1);
    bool overtaken = false;
    auto first = buffer.writer(0, SharedRingBufferForTest::nothing_to_wake, [&](Step step) {
        if (step == Step::WriterFoundRoom && !overtaken) {
            overtaken = true;
            ASSERT_EQ(second.send(bytes_of("second")), SendOutcome::Sent);
        }
    });
    ASSERT_EQ(first.send(bytes_of("first")), SendOutcome::Sent);
    ASSERT_EQ(reader.take(), TakeOutcome::Message);
    EXPECT_EQ(text_of(reader), "second");
    ASSERT_EQ(reader.take(), TakeOutcome::Message);
    EXPECT_EQ(text_of(reader), "first");
}

TEST(SharedRingBufferTest, TheReaderIsWokenOnlyWhileItSaysItSleeps) {
    SharedRingBufferForTest buffer(4);
    int woken = 0;
    auto writer = buffer.writer(0, [&] { ++woken; });
    auto reader = buffer.reader();
    ASSERT_EQ(writer.send(bytes_of("a")), SendOutcome::Sent);
    EXPECT_EQ(woken, 0);
    ASSERT_EQ(reader.take(), TakeOutcome::Message);
    ASSERT_TRUE(reader.may_sleep());
    ASSERT_EQ(writer.send(bytes_of("b")), SendOutcome::Sent);
    EXPECT_EQ(woken, 1);
    reader.stopped_sleeping();
    ASSERT_EQ(writer.send(bytes_of("c")), SendOutcome::Sent);
    EXPECT_EQ(woken, 1);
}

TEST(SharedRingBufferTest, AMessageArrivingAsTheReaderSetsItsFlagKeepsItAwake) {
    SharedRingBufferForTest buffer(4);
    auto writer = buffer.writer(0);
    auto reader = buffer.reader({SharedRingBufferForTest::nothing_to_wake, SharedRingBufferForTest::nothing_to_wake}, [&](Step step) {
        if (step == Step::SleeperSetFlag) {
            ASSERT_EQ(writer.send(bytes_of("just in time")), SendOutcome::Sent);
        }
    });
    ASSERT_EQ(reader.take(), TakeOutcome::Nothing);
    EXPECT_FALSE(reader.may_sleep());
    EXPECT_FALSE(buffer.reader_part().reader_sleeps.load());
    EXPECT_EQ(reader.take(), TakeOutcome::Message);
}

TEST(SharedRingBufferTest, AWriterWaitingForRoomIsWokenWhenHalfTheSlotsAreFreeAndNotBefore) {
    SharedRingBufferForTest buffer(4);
    int woken = 0;
    auto writer = buffer.writer(1);
    auto reader = buffer.reader({SharedRingBufferForTest::nothing_to_wake, [&] { ++woken; }});
    for (int message = 0; message < 4; ++message) {
        ASSERT_EQ(writer.send(bytes_of("x")), SendOutcome::Sent);
    }
    ASSERT_EQ(writer.send(bytes_of("x")), SendOutcome::Full);
    ASSERT_TRUE(writer.may_wait_for_room(1));
    ASSERT_EQ(reader.take(), TakeOutcome::Message);
    EXPECT_EQ(woken, 0);
    ASSERT_EQ(reader.take(), TakeOutcome::Message);
    EXPECT_EQ(woken, 1);
    writer.stopped_waiting_for_room();
    ASSERT_EQ(reader.take(), TakeOutcome::Message);
    EXPECT_EQ(woken, 1);
}

TEST(SharedRingBufferTest, RoomComingAsAWriterSetsItsFlagKeepsItAwake) {
    SharedRingBufferForTest buffer(2);
    auto reader = buffer.reader();
    auto writer = buffer.writer(0, SharedRingBufferForTest::nothing_to_wake, [&](Step step) {
        if (step == Step::SleeperSetFlag) {
            ASSERT_EQ(reader.take(), TakeOutcome::Message);
        }
    });
    ASSERT_EQ(writer.send(bytes_of(message_of_slots(2, 'x'))), SendOutcome::Sent);
    EXPECT_FALSE(writer.may_wait_for_room(1));
    EXPECT_FALSE(buffer.sender_part().writer_waits_for_room.at(0).load());
}

TEST(SharedRingBufferTest, TheTimeWaitingForAReservedMessageIsCountedAndThenForgotten) {
    using std::chrono::milliseconds;
    using std::chrono::nanoseconds;
    SharedRingBufferForTest buffer(4);
    auto reader = buffer.reader();
    const std::chrono::steady_clock::time_point start{};
    EXPECT_EQ(reader.time_waiting_for_reserved_message(start), nanoseconds::zero());
    auto writer = buffer.writer(0, SharedRingBufferForTest::nothing_to_wake, [&](Step step) {
        if (step == Step::WriterCopiedMessage) {
            EXPECT_EQ(reader.time_waiting_for_reserved_message(start + milliseconds(100)), nanoseconds::zero());
            EXPECT_EQ(reader.time_waiting_for_reserved_message(start + milliseconds(350)), milliseconds(250));
        }
    });
    ASSERT_EQ(writer.send(bytes_of("slow")), SendOutcome::Sent);
    ASSERT_EQ(reader.take(), TakeOutcome::Message);
    EXPECT_EQ(reader.time_waiting_for_reserved_message(start + milliseconds(900)), nanoseconds::zero());
    ASSERT_EQ(writer.send(bytes_of("slow")), SendOutcome::Sent);
}

TEST(SharedRingBufferTest, ADamagedLengthThatIsStillPossibleIsRefused) {
    SharedRingBufferForTest buffer(4);
    auto writer = buffer.writer(0);
    auto reader = buffer.reader();
    ASSERT_EQ(writer.send(bytes_of("first")), SendOutcome::Sent);
    ASSERT_EQ(writer.send(bytes_of("stepped over if the length is believed")), SendOutcome::Sent);
    buffer.word(0, 0).store(100);
    EXPECT_EQ(reader.take(), TakeOutcome::Damaged);
    EXPECT_EQ(reader.damage(), Damage::WrongCheckValue);
    EXPECT_EQ(reader.position(), 0);
    buffer.word(0, 0).store(5);
    EXPECT_EQ(reader.take(), TakeOutcome::Damaged) << "nothing is taken after damage has been found";
}

TEST(SharedRingBufferTest, AnImpossibleLengthIsRefused) {
    for (const int64_t length : {int64_t{0}, int64_t{-1}, int64_t{241}, INT64_MAX}) {
        SharedRingBufferForTest buffer(4);
        auto writer = buffer.writer(0);
        auto reader = buffer.reader();
        ASSERT_EQ(writer.send(bytes_of("first")), SendOutcome::Sent);
        buffer.word(0, 0).store(static_cast<uint64_t>(length));
        EXPECT_EQ(reader.take(), TakeOutcome::Damaged);
        EXPECT_EQ(reader.damage(), Damage::ImpossibleLength) << length;
    }
}

TEST(SharedRingBufferTest, AMarkSetByDamageDoesNotPassOffAnOldMessageAsNew) {
    SharedRingBufferForTest buffer(2);
    auto writer = buffer.writer(0);
    auto reader = buffer.reader();
    for (int message = 0; message < 2; ++message) {
        ASSERT_EQ(writer.send(bytes_of("old")), SendOutcome::Sent);
        ASSERT_EQ(reader.take(), TakeOutcome::Message);
    }
    buffer.mark(2).store(3);
    EXPECT_EQ(reader.take(), TakeOutcome::Damaged);
    EXPECT_EQ(reader.damage(), Damage::WrongCheckValue);
}

TEST(SharedRingBufferTest, MemoryNeverWrittenToDoesNotLookLikeAHeader) {
    EXPECT_NE(SharedRingBufferSenderPart::check_value(0, 0), 0U);
}

TEST(SharedRingBufferTest, AMarkForALaterMessageIsRefused) {
    SharedRingBufferForTest buffer(2);
    auto reader = buffer.reader();
    buffer.mark(0).store(3);
    EXPECT_EQ(reader.take(), TakeOutcome::Damaged);
    EXPECT_EQ(reader.damage(), Damage::LaterMark);
}

TEST(SharedRingBufferTest, AMessageOverwrittenWhileItIsCopiedIsRefused) {
    // The reader's position is damaged after it has read the header, so that a writer finds room where there is none and writes
    // over the message the reader is about to copy. The header it read was right, so only the reserved position can tell.
    SharedRingBufferForTest buffer(2);
    auto writer = buffer.writer(0);
    ASSERT_EQ(writer.send(bytes_of(message_of_slots(2, 'a'))), SendOutcome::Sent);
    auto reader = buffer.reader({SharedRingBufferForTest::nothing_to_wake, SharedRingBufferForTest::nothing_to_wake}, [&](Step step) {
        if (step == Step::ReaderReadHeader) {
            buffer.reader_part().read_position.store(2);
            ASSERT_EQ(writer.send(bytes_of(message_of_slots(2, 'b'))), SendOutcome::Sent);
        }
    });
    EXPECT_EQ(reader.take(), TakeOutcome::Damaged);
    EXPECT_EQ(reader.damage(), Damage::ReservedAgainWhileCopying);
}

TEST(SharedRingBufferTest, AReadersPositionThatIsImpossibleIsRefused) {
    for (const int64_t impossible : {int64_t{0}, int64_t{-1}, int64_t{3}, INT64_MAX}) {
        SharedRingBufferForTest buffer(4);
        auto writer = buffer.writer(0);
        auto reader = buffer.reader();
        ASSERT_EQ(writer.send(bytes_of("a")), SendOutcome::Sent);
        ASSERT_EQ(reader.take(), TakeOutcome::Message);
        ASSERT_EQ(writer.send(bytes_of("b")), SendOutcome::Sent);
        buffer.reader_part().read_position.store(impossible);
        EXPECT_EQ(writer.send(bytes_of("c")), SendOutcome::ReaderPositionDamaged) << impossible;
    }
}

TEST(SharedRingBufferTest, AReadersPositionThatHasGoneBackALittleDoesNotLeaveBothEndsWaiting) {
    // The writer last saw position 0, so it believes 0 again, and finds the buffer full when it is empty.
    SharedRingBufferForTest buffer(2);
    auto writer = buffer.writer(0);
    auto reader = buffer.reader();
    ASSERT_EQ(writer.send(bytes_of("a")), SendOutcome::Sent);
    ASSERT_EQ(writer.send(bytes_of("b")), SendOutcome::Sent);
    ASSERT_EQ(reader.take(), TakeOutcome::Message);
    ASSERT_EQ(reader.take(), TakeOutcome::Message);
    ASSERT_EQ(reader.take(), TakeOutcome::Nothing);
    buffer.reader_part().read_position.store(0);
    ASSERT_EQ(writer.send(bytes_of("c")), SendOutcome::Full);
    EXPECT_EQ(reader.take(), TakeOutcome::Damaged);
    EXPECT_EQ(reader.damage(), Damage::PublishedReadPositionChanged);
}

TEST(SharedRingBufferTest, APublishedPositionThatHasGoneBackDoesNotMakeAWriterOverwriteWhatIsUnread) {
    SharedRingBufferForTest buffer(4);
    auto writer = buffer.writer(0);
    auto reader = buffer.reader();
    ASSERT_EQ(writer.send(bytes_of("a")), SendOutcome::Sent);
    ASSERT_EQ(writer.send(bytes_of("b")), SendOutcome::Sent);
    buffer.sender_part().published_reserved_position.store(0);
    ASSERT_EQ(writer.send(bytes_of("c")), SendOutcome::Sent);
    EXPECT_EQ(buffer.sender_part().published_reserved_position.load(), 3);
    for (const std::string expected : {"a", "b", "c"}) {
        ASSERT_EQ(reader.take(), TakeOutcome::Message);
        EXPECT_EQ(text_of(reader), expected);
    }
}

TEST(SharedRingBufferTest, WhatCannotWorkIsRefusedAtTheStart) {
    EXPECT_THROW(static_cast<void>(SharedRingBufferSenderPart::bytes_needed(1)), PreconditionAssertion);
    EXPECT_THROW(static_cast<void>(SharedRingBufferSenderPart::bytes_needed(6)), PreconditionAssertion);
    EXPECT_THROW(static_cast<void>(SharedRingBufferSenderPart::create(nullptr, 4)), PreconditionAssertion);
    SharedRingBufferForTest buffer(4);
    EXPECT_THROW(static_cast<void>(buffer.writer(2)), PreconditionAssertion);
    EXPECT_THROW(static_cast<void>(buffer.writer(0, nullptr)), PreconditionAssertion);
    EXPECT_THROW(static_cast<void>(buffer.reader({SharedRingBufferForTest::nothing_to_wake, nullptr})), PreconditionAssertion);
    auto writer = buffer.writer(0);
    EXPECT_THROW(static_cast<void>(writer.send(SimpleSpan<const uint8_t>())), PreconditionAssertion);
    EXPECT_THROW(static_cast<void>(writer.send(bytes_of(std::string(241, 'x')))), PreconditionAssertion);
}

} // namespaces

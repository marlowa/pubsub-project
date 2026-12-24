// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <cstddef>
#include <cstdint>
#include <set>
#include <string>

#include <gtest/gtest.h>

#include <pubsub_itc_fw/AllocationGrowthReporter.hpp>
#include <pubsub_itc_fw/LoggedCommandIdentifiers.hpp>
#include <pubsub_itc_fw/MemoryLockingAllocator.hpp>
#include <pubsub_itc_fw/PreconditionAssertion.hpp>
#include <pubsub_itc_fw/WalPosition.hpp>
#include <pubsub_itc_fw/tests_common/LockedMemoryForTests.hpp>
#include <pubsub_itc_fw/tests_common/ThreadSanitizerBuild.hpp>

using pubsub_itc_fw::LoggedCommandIdentifiers;
using pubsub_itc_fw::WalPosition;

TEST(LoggedCommandIdentifiersTest, ACommandAddedIsPossiblyHeldAtItsPositionAndOneNotAddedIsNot) {
    LoggedCommandIdentifiers record(100, nullptr);
    const uint64_t added = LoggedCommandIdentifiers::identifier("MEMBER1/order-1");
    const uint64_t other = LoggedCommandIdentifiers::identifier("MEMBER1/order-2");
    EXPECT_EQ(record.add(added, WalPosition{3, 4096}), LoggedCommandIdentifiers::Added::added);
    const LoggedCommandIdentifiers::Lookup found = record.find(added);
    EXPECT_TRUE(found.may_hold);
    EXPECT_TRUE(found.position_known);
    EXPECT_EQ(found.position.segment, 3U);
    EXPECT_EQ(found.position.offset, 4096U);
    EXPECT_FALSE(record.find(other).may_hold);
    EXPECT_EQ(record.size(), 1U);
}

// A later command with the same number does not move the position: the first is the one the WAL reads, and a
// search finds the others.
TEST(LoggedCommandIdentifiersTest, TheFirstPositionGivenForANumberIsKept) {
    LoggedCommandIdentifiers record(100, nullptr);
    const uint64_t id = LoggedCommandIdentifiers::identifier("MEMBER1/order-1");
    EXPECT_EQ(record.add(id, WalPosition{1, 100}), LoggedCommandIdentifiers::Added::added);
    EXPECT_EQ(record.add(id, WalPosition{2, 200}), LoggedCommandIdentifiers::Added::already_present);
    EXPECT_EQ(record.find(id).position.segment, 1U);
    EXPECT_EQ(record.find(id).position.offset, 100U);
}

TEST(LoggedCommandIdentifiersTest, APositionTooLargeToPackIsHeldAsUnknown) {
    LoggedCommandIdentifiers record(100, nullptr);
    const uint64_t id = LoggedCommandIdentifiers::identifier("MEMBER1/order-1");
    EXPECT_EQ(record.add(id, WalPosition{uint64_t{1} << LoggedCommandIdentifiers::segment_bits, 0}), LoggedCommandIdentifiers::Added::added);
    EXPECT_TRUE(record.find(id).may_hold);
    EXPECT_FALSE(record.find(id).position_known);
}

TEST(LoggedCommandIdentifiersTest, APositionPacksAndUnpacksUnchanged) {
    const WalPosition position{(uint64_t{1} << LoggedCommandIdentifiers::segment_bits) - 1, (uint64_t{1} << 32U) - 1};
    const WalPosition back = LoggedCommandIdentifiers::unpack(LoggedCommandIdentifiers::pack(position));
    EXPECT_EQ(back.segment, position.segment);
    EXPECT_EQ(back.offset, position.offset);
    // The top two bits are never part of a position: they mark an order that has a cancel, and a cancel.
    EXPECT_EQ(LoggedCommandIdentifiers::pack(position) & LoggedCommandIdentifiers::has_cancel_bit, 0U);
    EXPECT_EQ(LoggedCommandIdentifiers::pack(position) & LoggedCommandIdentifiers::is_cancel_bit, 0U);
    EXPECT_EQ(LoggedCommandIdentifiers::pack(WalPosition{0, uint64_t{1} << 32U}), LoggedCommandIdentifiers::no_position);
    EXPECT_EQ(LoggedCommandIdentifiers::pack(WalPosition{uint64_t{1} << LoggedCommandIdentifiers::segment_bits, 0}), LoggedCommandIdentifiers::no_position);
}

// docs/availability/the_record_of_commands_never_stops_trading.md, section 3.2: a cancel takes an entry of its own only
// when its order has one and no cancel yet, and the order's entry is then marked.
TEST(LoggedCommandIdentifiersTest, ACancelForAHeldOrderHasAnEntryOfItsOwnAndMarksTheOrder) {
    LoggedCommandIdentifiers record(100, nullptr);
    const uint64_t order = LoggedCommandIdentifiers::identifier("MEMBER1/order-1");
    const uint64_t cancel = LoggedCommandIdentifiers::identifier("MEMBER1/cancel-1");
    ASSERT_EQ(record.add(order, WalPosition{2, 640}), LoggedCommandIdentifiers::Added::added);
    EXPECT_FALSE(record.find(order).has_cancel);
    EXPECT_EQ(record.add_cancel(cancel, order, WalPosition{2, 1280}), LoggedCommandIdentifiers::CancelAdded::added);
    const LoggedCommandIdentifiers::Lookup the_order = record.find(order);
    EXPECT_TRUE(the_order.has_cancel);
    // The mark does not disturb the order's position.
    EXPECT_TRUE(the_order.position_known);
    EXPECT_EQ(the_order.position.segment, 2U);
    EXPECT_EQ(the_order.position.offset, 640U);
    const LoggedCommandIdentifiers::Lookup the_cancel = record.find(cancel);
    EXPECT_TRUE(the_cancel.may_hold);
    EXPECT_FALSE(the_cancel.has_cancel);
    EXPECT_EQ(the_cancel.position.offset, 1280U);
    EXPECT_EQ(record.size(), 2U);
}

TEST(LoggedCommandIdentifiersTest, ASecondCancelForTheSameOrderTakesNoEntry) {
    LoggedCommandIdentifiers record(100, nullptr);
    const uint64_t order = LoggedCommandIdentifiers::identifier("MEMBER1/order-1");
    const uint64_t first = LoggedCommandIdentifiers::identifier("MEMBER1/cancel-1");
    const uint64_t second = LoggedCommandIdentifiers::identifier("MEMBER1/cancel-2");
    ASSERT_EQ(record.add(order, WalPosition{0, 0}), LoggedCommandIdentifiers::Added::added);
    ASSERT_EQ(record.add_cancel(first, order, WalPosition{0, 64}), LoggedCommandIdentifiers::CancelAdded::added);
    EXPECT_EQ(record.add_cancel(second, order, WalPosition{0, 128}), LoggedCommandIdentifiers::CancelAdded::order_has_cancel);
    EXPECT_FALSE(record.find(second).may_hold);
    EXPECT_EQ(record.size(), 2U);
}

// However many cancels name orders the record does not hold, none takes room, so cancels cannot fill it.
TEST(LoggedCommandIdentifiersTest, CancelsForOrdersNotHeldTakeNoEntries) {
    LoggedCommandIdentifiers record(100, nullptr);
    for (int number = 0; number < 1000; ++number) {
        EXPECT_EQ(record.add_cancel(LoggedCommandIdentifiers::identifier("MEMBER1/cancel-" + std::to_string(number)),
                                    LoggedCommandIdentifiers::identifier("MEMBER1/no-such-order-" + std::to_string(number)), WalPosition{0, 0}),
                  LoggedCommandIdentifiers::CancelAdded::order_not_held);
    }
    EXPECT_EQ(record.size(), 0U);
}

// A cancel that names another cancel names no order, so it takes no room. If it did, a member could fill the record with a
// chain of cancels, each naming the one before.
TEST(LoggedCommandIdentifiersTest, ACancelThatNamesAnotherCancelTakesNoEntry) {
    LoggedCommandIdentifiers record(100, nullptr);
    ASSERT_EQ(record.add(LoggedCommandIdentifiers::identifier("MEMBER1/order-1"), WalPosition{0, 0}), LoggedCommandIdentifiers::Added::added);
    ASSERT_EQ(record.add_cancel(LoggedCommandIdentifiers::identifier("MEMBER1/cancel-0"), LoggedCommandIdentifiers::identifier("MEMBER1/order-1"),
                                WalPosition{0, 64}),
              LoggedCommandIdentifiers::CancelAdded::added);
    for (int number = 1; number < 50; ++number) {
        EXPECT_EQ(record.add_cancel(LoggedCommandIdentifiers::identifier("MEMBER1/cancel-" + std::to_string(number)),
                                    LoggedCommandIdentifiers::identifier("MEMBER1/cancel-" + std::to_string(number - 1)), WalPosition{0, 64}),
                  LoggedCommandIdentifiers::CancelAdded::order_not_held);
    }
    EXPECT_EQ(record.size(), 2U);
}

// docs/availability/another_cancel_after_a_refusal.md, section 4.3.
TEST(LoggedCommandIdentifiersTest, ARefusedCancelFreesItsOrderOnceAndKeepsItsOwnEntry) {
    LoggedCommandIdentifiers record(100, nullptr);
    const uint64_t order = LoggedCommandIdentifiers::identifier("MEMBER1/order-1");
    const uint64_t first = LoggedCommandIdentifiers::identifier("MEMBER1/cancel-1");
    const uint64_t second = LoggedCommandIdentifiers::identifier("MEMBER1/cancel-2");
    const uint64_t third = LoggedCommandIdentifiers::identifier("MEMBER1/cancel-3");
    ASSERT_EQ(record.add(order, WalPosition{2, 640}), LoggedCommandIdentifiers::Added::added);
    ASSERT_EQ(record.add_cancel(first, order, WalPosition{2, 704}), LoggedCommandIdentifiers::CancelAdded::added);

    EXPECT_EQ(record.free_order(first, order), LoggedCommandIdentifiers::OrderFreed::freed);
    EXPECT_FALSE(record.find(order).has_cancel);
    EXPECT_FALSE(record.find(order).freed_its_order);
    EXPECT_TRUE(record.find(first).freed_its_order);
    EXPECT_FALSE(record.find(first).has_cancel);
    EXPECT_EQ(record.find(order).position.offset, 640U);
    EXPECT_TRUE(record.find(first).may_hold) << "the WAL still holds the refused cancel, so it must be recognised if it is sent again";
    EXPECT_EQ(record.find(first).position.offset, 704U);

    EXPECT_EQ(record.add_cancel(second, order, WalPosition{2, 768}), LoggedCommandIdentifiers::CancelAdded::added);
    // The engine reports the first refusal again, once the second cancel is in the WAL.
    EXPECT_EQ(record.free_order(first, order), LoggedCommandIdentifiers::OrderFreed::freed_before);
    EXPECT_TRUE(record.find(order).has_cancel) << "the mark is the second cancel's";
    EXPECT_EQ(record.add_cancel(third, order, WalPosition{2, 832}), LoggedCommandIdentifiers::CancelAdded::order_has_cancel);

    EXPECT_EQ(record.free_order(second, order), LoggedCommandIdentifiers::OrderFreed::freed);
    EXPECT_EQ(record.add_cancel(third, order, WalPosition{2, 832}), LoggedCommandIdentifiers::CancelAdded::added);
    EXPECT_EQ(record.size(), 4U);
}

TEST(LoggedCommandIdentifiersTest, NothingIsFreedForACancelOrAnOrderTheRecordDoesNotHold) {
    LoggedCommandIdentifiers record(100, nullptr);
    const uint64_t order = LoggedCommandIdentifiers::identifier("MEMBER1/order-1");
    const uint64_t other_order = LoggedCommandIdentifiers::identifier("MEMBER1/order-2");
    const uint64_t cancel = LoggedCommandIdentifiers::identifier("MEMBER1/cancel-1");
    const uint64_t not_held = LoggedCommandIdentifiers::identifier("MEMBER1/not-held");
    ASSERT_EQ(record.add(order, WalPosition{0, 0}), LoggedCommandIdentifiers::Added::added);
    ASSERT_EQ(record.add(other_order, WalPosition{0, 32}), LoggedCommandIdentifiers::Added::added);
    ASSERT_EQ(record.add_cancel(cancel, order, WalPosition{0, 64}), LoggedCommandIdentifiers::CancelAdded::added);
    EXPECT_EQ(record.free_order(not_held, order), LoggedCommandIdentifiers::OrderFreed::not_held);
    EXPECT_EQ(record.free_order(other_order, order), LoggedCommandIdentifiers::OrderFreed::not_held) << "an order is not a cancel";
    EXPECT_EQ(record.free_order(cancel, not_held), LoggedCommandIdentifiers::OrderFreed::not_held);
    EXPECT_EQ(record.free_order(cancel, cancel), LoggedCommandIdentifiers::OrderFreed::not_held) << "a cancel is not an order";
    EXPECT_TRUE(record.find(order).has_cancel);
}

// A cancel written again after a change of leader keeps the first position it was given.
TEST(LoggedCommandIdentifiersTest, ACancelAlreadyHeldKeepsItsFirstPosition) {
    LoggedCommandIdentifiers record(100, nullptr);
    const uint64_t order = LoggedCommandIdentifiers::identifier("MEMBER1/order-1");
    const uint64_t cancel = LoggedCommandIdentifiers::identifier("MEMBER1/cancel-1");
    ASSERT_EQ(record.add(order, WalPosition{0, 0}), LoggedCommandIdentifiers::Added::added);
    ASSERT_EQ(record.add_cancel(cancel, order, WalPosition{0, 64}), LoggedCommandIdentifiers::CancelAdded::added);
    EXPECT_EQ(record.add_cancel(cancel, order, WalPosition{5, 0}), LoggedCommandIdentifiers::CancelAdded::already_present);
    EXPECT_EQ(record.find(cancel).position.offset, 64U);
}

// An order whose position could not be packed can still be marked, and still has no known position.
TEST(LoggedCommandIdentifiersTest, AnOrderWithNoKnownPositionCanStillBeMarked) {
    LoggedCommandIdentifiers record(100, nullptr);
    const uint64_t order = LoggedCommandIdentifiers::identifier("MEMBER1/order-1");
    const uint64_t cancel = LoggedCommandIdentifiers::identifier("MEMBER1/cancel-1");
    ASSERT_EQ(record.add(order, WalPosition{uint64_t{1} << LoggedCommandIdentifiers::segment_bits, 0}), LoggedCommandIdentifiers::Added::added);
    ASSERT_EQ(record.add_cancel(cancel, order, WalPosition{0, 64}), LoggedCommandIdentifiers::CancelAdded::added);
    EXPECT_TRUE(record.find(order).has_cancel);
    EXPECT_TRUE(record.find(order).may_hold);
    EXPECT_FALSE(record.find(order).position_known);
}

TEST(LoggedCommandIdentifiersTest, AFullRecordTakesNoCancelAndLeavesTheOrderUnmarked) {
    LoggedCommandIdentifiers record(1, nullptr);
    const uint64_t order = LoggedCommandIdentifiers::identifier("MEMBER1/order-1");
    const uint64_t cancel = LoggedCommandIdentifiers::identifier("MEMBER1/cancel-1");
    ASSERT_EQ(record.add(order, WalPosition{0, 0}), LoggedCommandIdentifiers::Added::added);
    EXPECT_EQ(record.add_cancel(cancel, order, WalPosition{0, 64}), LoggedCommandIdentifiers::CancelAdded::full);
    EXPECT_FALSE(record.find(order).has_cancel);
    EXPECT_FALSE(record.find(cancel).may_hold);
}

TEST(LoggedCommandIdentifiersTest, AMillionDistinctIdentitiesGiveAMillionDistinctNumbers) {
    std::set<uint64_t> seen;
    for (int number = 0; number < 1'000'000; ++number) {
        seen.insert(LoggedCommandIdentifiers::identifier("MEMBER" + std::to_string(number % 1000) + "/order-" + std::to_string(number)));
    }
    EXPECT_EQ(seen.size(), 1'000'000U);
}

// The table is reserved once and must never grow: a rehash of a table this size would stall the thread that
// sequences orders. Reserving 900,000 at a maximum fill of 0.9 needs at least 1,000,000 slots, which rounds up
// to 2^20.
TEST(LoggedCommandIdentifiersTest, TheTableIsReservedOnceAndNeverGrowsUpToItsCapacity) {
    const size_t capacity = 900'000;
    LoggedCommandIdentifiers record(capacity, nullptr);
    EXPECT_EQ(record.slot_count(), size_t{1} << 20U);
    for (size_t number = 0; number < capacity; ++number) {
        ASSERT_EQ(record.add(LoggedCommandIdentifiers::identifier(std::to_string(number)), WalPosition{0, number}), LoggedCommandIdentifiers::Added::added);
    }
    EXPECT_EQ(record.slot_count(), size_t{1} << 20U);
    EXPECT_TRUE(record.full());
}

TEST(LoggedCommandIdentifiersTest, AFullRecordRefusesANewIdentityButStillRecognisesAnOldOne) {
    LoggedCommandIdentifiers record(2, nullptr);
    const uint64_t first = LoggedCommandIdentifiers::identifier("1");
    const uint64_t second = LoggedCommandIdentifiers::identifier("2");
    const uint64_t third = LoggedCommandIdentifiers::identifier("3");
    EXPECT_EQ(record.add(first, WalPosition{0, 0}), LoggedCommandIdentifiers::Added::added);
    EXPECT_EQ(record.add(second, WalPosition{0, 64}), LoggedCommandIdentifiers::Added::added);
    EXPECT_EQ(record.add(third, WalPosition{0, 128}), LoggedCommandIdentifiers::Added::full);
    EXPECT_FALSE(record.find(third).may_hold);
    EXPECT_EQ(record.add(first, WalPosition{0, 0}), LoggedCommandIdentifiers::Added::already_present);
    EXPECT_EQ(record.size(), 2U);
}

// A slot holds the number, the packed position and the table's own bookkeeping: 24 bytes.
TEST(LoggedCommandIdentifiersTest, TheTableIsReportedToTheGrowthReporter) {
    pubsub_itc_fw::AllocationGrowthReporter reporter;
    reporter.report_threshold_bytes = 1024;
    size_t reported = 0;
    reporter.on_large_allocation = [&reported](size_t bytes, size_t /*largest*/) { reported = bytes; };
    const LoggedCommandIdentifiers record(900'000, &reporter);
    EXPECT_EQ(reported, (size_t{1} << 20U) * 24U);
    EXPECT_EQ(record.capacity(), 900'000U);
}

TEST(LoggedCommandIdentifiersTest, TheTableSizeWorkedOutBeforehandIsTheSizeReserved) {
    for (const size_t capacity : {size_t{1}, size_t{2}, size_t{9}, size_t{10}, size_t{100}, size_t{943'718}, size_t{943'719}, size_t{900'000}}) {
        pubsub_itc_fw::AllocationGrowthReporter reporter;
        reporter.report_threshold_bytes = 1;
        size_t reported = 0;
        reporter.on_large_allocation = [&reported](size_t bytes, size_t /*largest*/) { reported = bytes; };
        const LoggedCommandIdentifiers record(capacity, &reporter);
        EXPECT_EQ(LoggedCommandIdentifiers::table_bytes_for(capacity), reported) << "capacity " << capacity;
        EXPECT_EQ(LoggedCommandIdentifiers::table_bytes_for(capacity), record.slot_count() * sizeof(LoggedCommandIdentifiers::Slot)) << capacity;
    }
    // The venue's capacity, worked out without reserving 6 GiB.
    EXPECT_EQ(LoggedCommandIdentifiers::table_bytes_for(200'000'000), (size_t{1} << 28U) * 24U);
}

TEST(LoggedCommandIdentifiersTest, GivenARecordOfLockingTheTableIsLockedIntoMemory) {
    if (pubsub_itc_fw::tests_common::built_with_thread_sanitizer) {
        GTEST_SKIP() << pubsub_itc_fw::tests_common::thread_sanitizer_ignores_memory_locking;
    }
    pubsub_itc_fw::MemoryLockRecord lock_record;
    const size_t before = pubsub_itc_fw::tests_common::locked_kilobytes();
    {
        const LoggedCommandIdentifiers record(100'000, nullptr, &LoggedCommandIdentifiers::identifier, &lock_record);
        EXPECT_EQ(lock_record.error, 0);
        EXPECT_EQ(lock_record.locked_bytes, LoggedCommandIdentifiers::table_bytes_for(100'000));
        EXPECT_GE(pubsub_itc_fw::tests_common::locked_kilobytes() - before, lock_record.locked_bytes / 1024);
    }
    EXPECT_EQ(pubsub_itc_fw::tests_common::locked_kilobytes(), before) << "freeing the record must unlock its table";
}

TEST(LoggedCommandIdentifiersTest, ACapacityOfZeroIsRefused) {
    EXPECT_THROW(LoggedCommandIdentifiers(0, nullptr), pubsub_itc_fw::PreconditionAssertion);
}

TEST(LoggedCommandIdentifiersTest, TheNumberFunctionGivenIsTheOneUsed) {
    const LoggedCommandIdentifiers record(10, nullptr, [](std::string_view /*identity*/) -> uint64_t { return 7; });
    EXPECT_EQ(record.number_of("anything"), 7U);
}

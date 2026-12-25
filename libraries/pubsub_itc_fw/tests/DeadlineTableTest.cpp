// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <utility>
#include <vector>

#include <gtest/gtest.h>

#include <pubsub_itc_fw/DeadlineID.hpp>
#include <pubsub_itc_fw/DeadlineTable.hpp>
#include <pubsub_itc_fw/HighResolutionClock.hpp>
#include <pubsub_itc_fw/PreconditionAssertion.hpp>

#include <pubsub_itc_fw/tests_common/LoggerWithSink.hpp>

using pubsub_itc_fw::tests_common::LoggerWithSink;

namespace pubsub_itc_fw::tests {

namespace {

constexpr auto a_second = std::chrono::seconds(1);

int64_t now_ns() {
    return HighResolutionClock::now().time_since_epoch().count();
}

// Long enough after now that any deadline of up to a minute has passed.
int64_t a_minute_from_now_ns() {
    return now_ns() + std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::minutes(1)).count();
}

} // namespaces

class DeadlineTableTest : public ::testing::Test {
  protected:
    // Takes every deadline that has passed by @p at_ns, in the order the table gives them.
    static std::vector<std::pair<DeadlineID, int64_t>> take_passed(DeadlineTable& table, int64_t at_ns) {
        std::vector<std::pair<DeadlineID, int64_t>> passed;
        table.take_passed(at_ns, [&passed](DeadlineID id, int64_t key) { passed.emplace_back(id, key); });
        return passed;
    }

    LoggerWithSink logger_with_sink_;
};

TEST_F(DeadlineTableTest, ADeadlinePassesOnceWithItsIdAndKey) {
    DeadlineTable table(logger_with_sink_.logger, "test", 4);
    const DeadlineID id = table.add(std::chrono::milliseconds(5), 77);
    EXPECT_TRUE(id.is_valid());
    EXPECT_EQ(table.size(), 1U);

    const auto passed = take_passed(table, a_minute_from_now_ns());
    ASSERT_EQ(passed.size(), 1U);
    EXPECT_EQ(passed[0].first, id);
    EXPECT_EQ(passed[0].second, 77);
    EXPECT_EQ(table.size(), 0U);
    EXPECT_TRUE(take_passed(table, a_minute_from_now_ns()).empty()) << "a deadline passed twice";
}

TEST_F(DeadlineTableTest, ADeadlineNotYetDueStays) {
    DeadlineTable table(logger_with_sink_.logger, "test", 4);
    static_cast<void>(table.add(std::chrono::minutes(5), 1));
    const DeadlineID soon = table.add(std::chrono::milliseconds(1), 2);

    const auto passed = take_passed(table, a_minute_from_now_ns());
    ASSERT_EQ(passed.size(), 1U);
    EXPECT_EQ(passed[0].first, soon);
    EXPECT_EQ(table.size(), 1U);
}

TEST_F(DeadlineTableTest, ARemovedDeadlineDoesNotPass) {
    DeadlineTable table(logger_with_sink_.logger, "test", 4);
    const DeadlineID removed = table.add(std::chrono::milliseconds(1), 1);
    const DeadlineID kept = table.add(std::chrono::milliseconds(1), 2);
    table.remove(removed);
    EXPECT_EQ(table.size(), 1U);

    const auto passed = take_passed(table, a_minute_from_now_ns());
    ASSERT_EQ(passed.size(), 1U);
    EXPECT_EQ(passed[0].first, kept);
}

// A caller may hold an id after its deadline has passed or been removed, and remove it again. Its slot may by then hold a
// newer deadline, which must not be removed in its place.
TEST_F(DeadlineTableTest, RemovingAnIdThatHasPassedLeavesTheSlotsNewDeadlineAlone) {
    DeadlineTable table(logger_with_sink_.logger, "test", 1);
    const DeadlineID old_id = table.add(std::chrono::milliseconds(1), 1);
    ASSERT_EQ(take_passed(table, a_minute_from_now_ns()).size(), 1U);

    // A table with room for one deadline gives the same slot again.
    const DeadlineID new_id = table.add(a_second, 2);
    EXPECT_NE(new_id, old_id);
    table.remove(old_id);
    table.remove(old_id);
    EXPECT_EQ(table.size(), 1U) << "removing an id that had passed removed the deadline now in its slot";
    EXPECT_EQ(table.times_grown(), 0);
}

TEST_F(DeadlineTableTest, RemovingAnInvalidIdDoesNothing) {
    DeadlineTable table(logger_with_sink_.logger, "test", 2);
    static_cast<void>(table.add(a_second, 1));
    table.remove(DeadlineID{});
    EXPECT_EQ(table.size(), 1U);
}

TEST_F(DeadlineTableTest, RemovingAnIdTheTableNeverGaveOutThrows) {
    DeadlineTable table(logger_with_sink_.logger, "test", 2);
    EXPECT_THROW(table.remove(DeadlineID(static_cast<int64_t>(1) << 32 | 1000)),
                 PreconditionAssertion); // NOLINT(cppcoreguidelines-avoid-goto,hicpp-avoid-goto)
}

TEST_F(DeadlineTableTest, ATableWithNoRoomOrNoTickIsRefused) {
    EXPECT_THROW(DeadlineTable(logger_with_sink_.logger, "test", 0), PreconditionAssertion); // NOLINT(cppcoreguidelines-avoid-goto,hicpp-avoid-goto)
    EXPECT_THROW(DeadlineTable(logger_with_sink_.logger, "test", 1, std::chrono::microseconds(0)),
                 PreconditionAssertion); // NOLINT(cppcoreguidelines-avoid-goto,hicpp-avoid-goto)
}

// Beyond the room it was made with, the table grows rather than refusing, and counts each time it does; every deadline
// it holds still passes, each with its own key.
TEST_F(DeadlineTableTest, AFullTableGrowsAndCountsIt) {
    DeadlineTable table(logger_with_sink_.logger, "test", 2);
    constexpr int deadlines = 9;
    for (int key = 0; key < deadlines; ++key) {
        static_cast<void>(table.add(std::chrono::milliseconds(1), key));
    }
    EXPECT_EQ(table.size(), static_cast<size_t>(deadlines));
    // Room for 2, grown to 4, 8 and 16.
    EXPECT_EQ(table.times_grown(), 3);

    std::vector<bool> seen(deadlines, false);
    for (const auto& [id, key] : take_passed(table, a_minute_from_now_ns())) {
        ASSERT_GE(key, 0);
        ASSERT_LT(key, deadlines);
        EXPECT_FALSE(seen[static_cast<size_t>(key)]) << "key " << key << " passed twice";
        seen[static_cast<size_t>(key)] = true;
    }
    for (int key = 0; key < deadlines; ++key) {
        EXPECT_TRUE(seen[static_cast<size_t>(key)]) << "key " << key << " never passed";
    }
}

// A deadline's handler may remove other deadlines, as a session closed by its deadline removes the rest of its own. Those
// removed must not pass, and the rest must.
TEST_F(DeadlineTableTest, AHandlerMayRemoveOtherDeadlines) {
    DeadlineTable table(logger_with_sink_.logger, "test", 8);
    std::vector<DeadlineID> ids;
    ids.reserve(6);
    for (int key = 0; key < 6; ++key) {
        ids.push_back(table.add(std::chrono::milliseconds(1), key));
    }
    std::vector<int64_t> passed_keys;
    table.take_passed(a_minute_from_now_ns(), [&](DeadlineID /*id*/, int64_t key) {
        passed_keys.push_back(key);
        if (key == 0) {
            // The last two: one has just been moved into the place of the deadline that passed, the other is the last.
            table.remove(ids[4]);
            table.remove(ids[5]);
        }
    });
    EXPECT_EQ(passed_keys.size(), 4U);
    for (const int64_t key : passed_keys) {
        EXPECT_LT(key, 4) << "a removed deadline passed";
    }
    EXPECT_EQ(table.size(), 0U);
}

} // namespaces

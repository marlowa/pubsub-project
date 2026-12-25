// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <algorithm>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <random>
#include <string>
#include <thread> // IWYU pragma: keep
#include <unordered_map>
#include <utility>
#include <vector>

#include <unistd.h>

#include <gtest/gtest.h>

#include <pubsub_itc_fw/AllocationGrowthReporter.hpp>

#include <pubsub_itc_fw/GrowthReportingAllocator.hpp> // IWYU pragma: keep -- AllocationGrowthReporter
#include <pubsub_itc_fw/IncrementalRehashMap.hpp>
#include <pubsub_itc_fw/PreconditionAssertion.hpp> // IWYU pragma: keep
#include <pubsub_itc_fw/tests_common/LockedMemoryForTests.hpp>
#include <pubsub_itc_fw/tests_common/ThreadSanitizerBuild.hpp>

namespace pubsub_itc_fw::tests {

namespace {

using tests_common::locked_kilobytes;
using tests_common::LockedMemoryLimitLowered;

/**
 * @brief A value type that counts every construction, move and destruction.
 *
 * The map holds raw storage and constructs and destroys entries by hand, so "every entry that
 * was constructed was destroyed exactly once" is a property that has to be measured rather
 * than assumed. The same counters answer the question the whole class exists for: how many
 * entries did one operation move?
 */
struct CountedValue {
    static int constructions;
    static int destructions;
    static int moves;

    static void reset_counts() {
        constructions = 0;
        destructions = 0;
        moves = 0;
    }

    static int live_count() {
        return constructions - destructions;
    }

    ~CountedValue() {
        ++destructions;
    }

    CountedValue() {
        ++constructions;
    }

    explicit CountedValue(int payload_value) : payload(payload_value) {
        ++constructions;
    }

    CountedValue(const CountedValue& other) : payload(other.payload) {
        ++constructions;
    }

    CountedValue(CountedValue&& other) : payload(other.payload) {
        ++constructions;
        ++moves;
    }

    CountedValue& operator=(const CountedValue& other) = default;

    CountedValue& operator=(CountedValue&& other) {
        payload = other.payload;
        ++moves;
        return *this;
    }

    int payload{0};
};

int CountedValue::constructions = 0;
int CountedValue::destructions = 0;
int CountedValue::moves = 0;

/// Every key lands in one bucket, so every probe chain is as long as the map is full. The
/// worst case for open addressing, and the case where a mishandled tombstone shows up.
struct ConstantHash {
    size_t operator()(int /*key*/) const {
        return 0;
    }
};

/// A handful of buckets, so keys collide heavily without collapsing to a single chain.
struct NarrowHash {
    size_t operator()(int key) const {
        return static_cast<size_t>(key) & 0x3U;
    }
};

/// A key is its own home slot, in a table whose capacity is above the largest home used, so that a test can
/// say exactly which slot each entry is in.
struct KeyIsItsHome {
    size_t operator()(int key) const {
        return static_cast<size_t>(key);
    }
};

using IntMap = IncrementalRehashMap<int, int>;

using HomeMap = IncrementalRehashMap<int, int, KeyIsItsHome>;

/// The keys of a map in slot order, which is the order a walk from begin() visits them in.
template <typename Map> std::vector<int> keys_in_slot_order(const Map& map) {
    std::vector<int> keys;
    for (auto entry = map.begin(); entry != map.end(); ++entry) {
        keys.push_back(entry->first);
    }
    return keys;
}
using StringMap = IncrementalRehashMap<int, std::string>;
using CountedMap = IncrementalRehashMap<int, CountedValue>;

/// Migration rate of one slot per operation: the migration then advances in steps a test can
/// count, and the incoming table can be made to fill before the migration finishes.
using SteppedMap = IncrementalRehashMap<int, int, std::hash<int>, std::equal_to<>, 1>;
using SteppedCountedMap = IncrementalRehashMap<int, CountedValue, std::hash<int>, std::equal_to<>, 1>;

using ConstantHashMap = IncrementalRehashMap<int, int, ConstantHash>;
using NarrowHashMap = IncrementalRehashMap<int, int, NarrowHash>;
/// Colliding keys and a migration that moves one slot per operation, so that a probe chain in the outgoing table is
/// split by the migration, part moved and part not, which is when the slots the migration leaves behind matter.
using SteppedNarrowHashMap = IncrementalRehashMap<int, int, NarrowHash, std::equal_to<>, 1>;

/// Move-assigns through a function, so that a self-move in a test is not visible to the
/// compiler as one -- gcc diagnoses a literal `x = std::move(x)` and the build is -Werror.
template <typename MapType> void move_assign(MapType& target, MapType& source) {
    target = std::move(source);
}

/// Fills a map until a migration is in flight, returning the number of entries inserted.
template <typename MapType> int fill_until_migrating(MapType& map) {
    int key = 0;
    while (!map.is_migrating() && key < 100'000) {
        map.emplace(key, key);
        ++key;
    }
    return key;
}

} // namespaces

class IncrementalRehashMapTest : public ::testing::Test {
  protected:
    void SetUp() override {
        CountedValue::reset_counts();
    }
};

TEST_F(IncrementalRehashMapTest, EmptyMapHasNoEntriesAndAllocatesNothing) {
    const IntMap map;
    EXPECT_EQ(map.size(), 0U);
    EXPECT_TRUE(map.empty());
    EXPECT_EQ(map.capacity(), 0U);
    EXPECT_FALSE(map.is_migrating());
    EXPECT_EQ(map.begin(), map.end());
}

TEST_F(IncrementalRehashMapTest, InsertThenFindReturnsTheEntry) {
    IntMap map;
    const auto result = map.emplace(42, 4200);
    EXPECT_TRUE(result.second);
    EXPECT_EQ(result.first->first, 42);
    EXPECT_EQ(result.first->second, 4200);
    EXPECT_EQ(map.size(), 1U);

    const auto found = map.find(42);
    ASSERT_NE(found, map.end());
    EXPECT_EQ(found->second, 4200);
    EXPECT_EQ(map.count(42), 1U);
}

TEST_F(IncrementalRehashMapTest, FindMissingKeyReturnsEnd) {
    IntMap map;
    map.emplace(1, 1);
    EXPECT_EQ(map.find(2), map.end());
    EXPECT_EQ(map.count(2), 0U);
}

TEST_F(IncrementalRehashMapTest, FindOnAnEmptyMapReturnsEnd) {
    IntMap map;
    EXPECT_EQ(map.find(7), map.end());
    EXPECT_EQ(map.find_value(7), nullptr);
}

TEST_F(IncrementalRehashMapTest, EmplaceLeavesAnExistingEntryAlone) {
    IntMap map;
    map.emplace(1, 100);
    const auto result = map.emplace(1, 999);
    EXPECT_FALSE(result.second);
    EXPECT_EQ(result.first->second, 100);
    EXPECT_EQ(map.size(), 1U);
}

TEST_F(IncrementalRehashMapTest, InsertOrAssignOverwritesAnExistingEntry) {
    IntMap map;
    map.emplace(1, 100);
    const auto result = map.insert_or_assign(1, 999);
    EXPECT_FALSE(result.second);
    EXPECT_EQ(result.first->second, 999);
    EXPECT_EQ(map.size(), 1U);
    EXPECT_EQ(map.find(1)->second, 999);
}

TEST_F(IncrementalRehashMapTest, InsertOrAssignInsertsWhenAbsent) {
    IntMap map;
    const auto result = map.insert_or_assign(1, 100);
    EXPECT_TRUE(result.second);
    EXPECT_EQ(map.size(), 1U);
}

TEST_F(IncrementalRehashMapTest, FindValueGivesAPointerForModificationInPlace) {
    IntMap map;
    map.emplace(1, 100);
    int* value = map.find_value(1);
    ASSERT_NE(value, nullptr);
    *value = 555;
    EXPECT_EQ(map.find(1)->second, 555);
    EXPECT_EQ(map.find_value(2), nullptr);
}

TEST_F(IncrementalRehashMapTest, EraseRemovesTheEntry) {
    IntMap map;
    map.emplace(1, 100);
    EXPECT_EQ(map.erase(1), 1U);
    EXPECT_EQ(map.size(), 0U);
    EXPECT_EQ(map.find(1), map.end());
}

TEST_F(IncrementalRehashMapTest, EraseOfAMissingKeyReportsNothingRemoved) {
    IntMap map;
    map.emplace(1, 100);
    EXPECT_EQ(map.erase(2), 0U);
    EXPECT_EQ(map.size(), 1U);
}

TEST_F(IncrementalRehashMapTest, EraseByIteratorReturnsTheFollowingEntry) {
    IntMap map;
    for (int key = 0; key < 5; ++key) {
        map.emplace(key, key);
    }
    const auto position = map.find(3);
    ASSERT_NE(position, map.end());
    const auto following = map.erase(position);
    EXPECT_EQ(map.size(), 4U);
    EXPECT_EQ(map.find(3), map.end());
    // The order is unspecified, so the guarantee under test is that the returned iterator is
    // usable and never names the erased entry.
    if (following != map.end()) {
        EXPECT_NE(following->first, 3);
    }
}

TEST_F(IncrementalRehashMapTest, ErasingEndIsIgnored) {
    IntMap map;
    map.emplace(1, 100);
    EXPECT_EQ(map.erase(map.end()), map.end());
    EXPECT_EQ(map.size(), 1U);
}

TEST_F(IncrementalRehashMapTest, AnErasedSlotIsReusedByTheNextInsert) {
    IntMap map;
    map.reserve(8);
    const size_t capacity_before = map.capacity();
    for (int round = 0; round < 1000; ++round) {
        map.emplace(round, round);
        EXPECT_EQ(map.erase(round), 1U);
    }
    EXPECT_EQ(map.size(), 0U);
    // 1000 inserts into a table of 16 slots, each erased again. Erasing shifts entries back rather
    // than marking the slot, so the table is never copied, not even to the same size, and keeps the
    // capacity it was reserved with (docs/framework/deleting_without_erased_marks.md).
    EXPECT_EQ(map.capacity(), capacity_before);
    EXPECT_FALSE(map.is_migrating());
    EXPECT_EQ(map.slots_marked_erased(), 0U);
}

TEST_F(IncrementalRehashMapTest, ClearEmptiesTheMapAndKeepsItsCapacity) {
    IntMap map;
    map.reserve(1000);
    const size_t capacity_before = map.capacity();
    for (int key = 0; key < 500; ++key) {
        map.emplace(key, key);
    }
    map.clear();
    EXPECT_EQ(map.size(), 0U);
    EXPECT_TRUE(map.empty());
    EXPECT_EQ(map.begin(), map.end());
    EXPECT_EQ(map.capacity(), capacity_before);
    EXPECT_FALSE(map.is_migrating());

    map.emplace(1, 1);
    EXPECT_EQ(map.find(1)->second, 1);
}

TEST_F(IncrementalRehashMapTest, ReserveOnAnEmptyMapAllocatesWithoutMigrating) {
    IntMap map;
    map.reserve(1000);
    EXPECT_GE(map.capacity(), 2000U); // load factor of a half
    EXPECT_FALSE(map.is_migrating());

    for (int key = 0; key < 1000; ++key) {
        map.emplace(key, key);
    }
    // The whole point of pre-sizing: a thousand entries went in without a single migration.
    EXPECT_FALSE(map.is_migrating());
    EXPECT_EQ(map.size(), 1000U);
}

TEST_F(IncrementalRehashMapTest, ReserveOnAPopulatedMapMigratesRatherThanStalling) {
    IntMap map;
    for (int key = 0; key < 100; ++key) {
        map.emplace(key, key);
    }
    map.reserve(100'000);
    EXPECT_TRUE(map.is_migrating());

    for (int key = 0; key < 100; ++key) {
        ASSERT_NE(map.find(key), map.end()) << "entry " << key << " lost by a reserve-driven migration";
    }
}

TEST_F(IncrementalRehashMapTest, IterationVisitsEveryEntryExactlyOnce) {
    IntMap map;
    for (int key = 0; key < 500; ++key) {
        map.emplace(key, key * 2);
    }
    std::vector<int> seen(500, 0);
    size_t visited = 0;
    for (const auto& entry : map) {
        ASSERT_GE(entry.first, 0);
        ASSERT_LT(entry.first, 500);
        EXPECT_EQ(entry.second, entry.first * 2);
        ++seen[static_cast<size_t>(entry.first)];
        ++visited;
    }
    EXPECT_EQ(visited, 500U);
    for (size_t index = 0; index < seen.size(); ++index) {
        EXPECT_EQ(seen[index], 1) << "entry " << index << " visited " << seen[index] << " times";
    }
}

TEST_F(IncrementalRehashMapTest, MoveConstructionTransfersTheEntries) {
    IntMap source;
    for (int key = 0; key < 100; ++key) {
        source.emplace(key, key);
    }
    const IntMap moved(std::move(source));
    EXPECT_EQ(moved.size(), 100U);
    EXPECT_EQ(moved.find(50)->second, 50);
}

TEST_F(IncrementalRehashMapTest, MoveAssignmentReleasesWhatTheTargetHeld) {
    IntMap source;
    for (int key = 0; key < 100; ++key) {
        source.emplace(key, key);
    }
    IntMap target;
    for (int key = 0; key < 10; ++key) {
        target.emplace(key + 1000, key);
    }
    target = std::move(source);
    EXPECT_EQ(target.size(), 100U);
    EXPECT_EQ(target.find(50)->second, 50);
    EXPECT_EQ(target.find(1000), target.end());
}

TEST_F(IncrementalRehashMapTest, ConstructionWithAnInitialCapacityAllocatesUpFront) {
    // The construction site the matching engine uses: size the book once, at startup, and take
    // no migration at all on the way to that size.
    IntMap map(1000);
    EXPECT_GE(map.capacity(), 2000U);
    EXPECT_FALSE(map.is_migrating());
    EXPECT_EQ(map.size(), 0U);

    for (int key = 0; key < 1000; ++key) {
        map.emplace(key, key);
    }
    EXPECT_FALSE(map.is_migrating());
    EXPECT_EQ(map.size(), 1000U);
}

TEST_F(IncrementalRehashMapTest, SelfMoveAssignmentLeavesTheMapIntact) {
    IntMap map;
    for (int key = 0; key < 100; ++key) {
        map.emplace(key, key);
    }
    // Through a function so the compiler cannot see the self-move and warn about it. The guard
    // being tested is what stops the map releasing its own tables and then adopting them.
    move_assign(map, map);
    EXPECT_EQ(map.size(), 100U);
    EXPECT_EQ(map.find(50)->second, 50);
}

TEST_F(IncrementalRehashMapTest, FindValueMidMigrationFindsEntriesInEitherTable) {
    SteppedMap map;
    const int inserted = fill_until_migrating(map);
    ASSERT_TRUE(map.is_migrating());

    const size_t half = map.migration_slots_remaining() / 2;
    for (size_t step = 0; step < half; ++step) {
        map.erase(-1);
    }
    ASSERT_TRUE(map.is_migrating());

    for (int key = 0; key < inserted; ++key) {
        int* value = map.find_value(key);
        ASSERT_NE(value, nullptr) << "entry " << key << " not reachable through find_value mid-migration";
        EXPECT_EQ(*value, key);
        *value = key + 1;
    }
    for (int key = 0; key < inserted; ++key) {
        EXPECT_EQ(map.find(key)->second, key + 1) << "the modification through find_value did not stick";
    }
    EXPECT_EQ(map.find_value(inserted + 1000), nullptr);
}

TEST_F(IncrementalRehashMapTest, ClearOnAMapThatNeverAllocatedIsHarmless) {
    IntMap map;
    map.clear();
    EXPECT_EQ(map.size(), 0U);
    EXPECT_EQ(map.capacity(), 0U);
    EXPECT_EQ(map.begin(), map.end());

    map.emplace(1, 1);
    EXPECT_EQ(map.find(1)->second, 1);
}

TEST_F(IncrementalRehashMapTest, GrowthStartsAMigrationRatherThanRehashingInOneGo) {
    SteppedMap map;
    const int inserted = fill_until_migrating(map);
    EXPECT_TRUE(map.is_migrating());
    EXPECT_GT(map.migration_slots_remaining(), 0U);
    for (int key = 0; key < inserted; ++key) {
        ASSERT_NE(map.find(key), map.end()) << "entry " << key << " lost at the start of a migration";
    }
}

TEST_F(IncrementalRehashMapTest, AMigrationFinishesWithinTheOperationsItsRateAllows) {
    SteppedMap map;
    fill_until_migrating(map);
    ASSERT_TRUE(map.is_migrating());

    // One slot per operation, so the migration must be over within the number of slots it has
    // left. Erases of absent keys are used as the driver: they mutate nothing else.
    const size_t remaining = map.migration_slots_remaining();
    for (size_t step = 0; step < remaining; ++step) {
        map.erase(-1);
    }
    EXPECT_FALSE(map.is_migrating());
    EXPECT_EQ(map.migration_slots_remaining(), 0U);
}

TEST_F(IncrementalRehashMapTest, EntriesAreFoundInWhicheverTableHoldsThem) {
    SteppedMap map;
    const int inserted = fill_until_migrating(map);
    ASSERT_TRUE(map.is_migrating());

    // Half way through the move, some entries are in the outgoing table and some in the
    // incoming one. Every one of them must still be found.
    const size_t half = map.migration_slots_remaining() / 2;
    for (size_t step = 0; step < half; ++step) {
        map.erase(-1);
    }
    ASSERT_TRUE(map.is_migrating());
    for (int key = 0; key < inserted; ++key) {
        ASSERT_NE(map.find(key), map.end()) << "entry " << key << " lost mid-migration";
        EXPECT_EQ(map.find(key)->second, key);
    }
}

// An entry the migration has not reached yet is found by probing the outgoing table from its home slot, through the
// slots of entries that collided with it. The migration moves those entries out as it goes, and a slot it leaves must
// not end the probe, or every entry further along the chain is lost until the migration reaches it: a cancel of such
// an order is refused as unknown, and a second order with its ClOrdID is accepted. The matching engine's fuzzing test
// found this (docs/bug_list.md, BUG-0205).
TEST_F(IncrementalRehashMapTest, AnEntryNotYetMigratedIsFoundAfterTheEntriesBeforeItInItsChainHaveMoved) {
    SteppedNarrowHashMap map;
    const int inserted = fill_until_migrating(map);
    ASSERT_TRUE(map.is_migrating());
    while (map.is_migrating()) {
        map.erase(-1);
        for (int key = 0; key < inserted; ++key) {
            ASSERT_NE(map.find(key), map.end()) << "entry " << key << " lost with " << map.migration_slots_remaining()
                                                << " slot(s) of the outgoing table still to migrate";
        }
    }
    EXPECT_EQ(map.size(), static_cast<size_t>(inserted));
}

TEST_F(IncrementalRehashMapTest, EraseMidMigrationRemovesFromEitherTable) {
    SteppedMap map;
    const int inserted = fill_until_migrating(map);
    ASSERT_TRUE(map.is_migrating());

    auto expected_size = static_cast<size_t>(inserted);
    for (int key = 0; key < inserted; key += 2) {
        EXPECT_EQ(map.erase(key), 1U) << "entry " << key << " could not be erased mid-migration";
        --expected_size;
        EXPECT_EQ(map.size(), expected_size);
    }
    for (int key = 0; key < inserted; ++key) {
        const bool should_be_present = (key % 2) == 1;
        EXPECT_EQ(map.find(key) != map.end(), should_be_present) << "entry " << key;
    }
}

TEST_F(IncrementalRehashMapTest, IterationMidMigrationVisitsEveryEntryExactlyOnce) {
    SteppedMap map;
    const int inserted = fill_until_migrating(map);
    ASSERT_TRUE(map.is_migrating());

    // Step part way through so that both tables hold entries.
    const size_t quarter = map.migration_slots_remaining() / 4;
    for (size_t step = 0; step < quarter; ++step) {
        map.erase(-1);
    }
    ASSERT_TRUE(map.is_migrating());

    std::vector<int> seen(static_cast<size_t>(inserted), 0);
    size_t visited = 0;
    for (const auto& entry : map) {
        ++seen[static_cast<size_t>(entry.first)];
        ++visited;
    }
    EXPECT_EQ(visited, static_cast<size_t>(inserted));
    for (size_t index = 0; index < seen.size(); ++index) {
        EXPECT_EQ(seen[index], 1) << "entry " << index << " visited " << seen[index] << " times mid-migration";
    }
}

TEST_F(IncrementalRehashMapTest, InsertMidMigrationIsFoundAndCounted) {
    SteppedMap map;
    const int inserted = fill_until_migrating(map);
    ASSERT_TRUE(map.is_migrating());

    const auto result = map.emplace(inserted + 1, 12'345);
    EXPECT_TRUE(result.second);
    EXPECT_EQ(map.find(inserted + 1)->second, 12'345);
    EXPECT_EQ(map.size(), static_cast<size_t>(inserted) + 1);
}

TEST_F(IncrementalRehashMapTest, TheIncomingTableFillingMidMigrationIsHandled) {
    // The fallback path: at one slot per operation the migration cannot keep up with a stream
    // of inserts, so the incoming table fills before the move is done and the map must finish
    // the migration itself rather than carry a third table. Unreachable at the default rate,
    // which is why the rate is a template parameter.
    SteppedMap map;
    for (int key = 0; key < 20'000; ++key) {
        map.emplace(key, key);
    }
    EXPECT_EQ(map.size(), 20'000U);
    for (int key = 0; key < 20'000; ++key) {
        ASSERT_NE(map.find(key), map.end()) << "entry " << key << " lost when the incoming table filled";
        EXPECT_EQ(map.find(key)->second, key);
    }
}

TEST_F(IncrementalRehashMapTest, ConstantHashFindsEveryEntry) {
    ConstantHashMap map;
    for (int key = 0; key < 500; ++key) {
        map.emplace(key, key * 3);
    }
    EXPECT_EQ(map.size(), 500U);
    for (int key = 0; key < 500; ++key) {
        ASSERT_NE(map.find(key), map.end()) << "entry " << key << " lost in a single probe chain";
        EXPECT_EQ(map.find(key)->second, key * 3);
    }
    EXPECT_EQ(map.find(500), map.end());
}

TEST_F(IncrementalRehashMapTest, ConstantHashSurvivesErasureFromTheMiddleOfTheChain) {
    ConstantHashMap map;
    for (int key = 0; key < 200; ++key) {
        map.emplace(key, key);
    }
    // Erase from the middle of one long probe chain. A tombstone that terminated a probe
    // instead of being skipped would lose every entry beyond it.
    for (int key = 50; key < 150; ++key) {
        EXPECT_EQ(map.erase(key), 1U);
    }
    for (int key = 0; key < 50; ++key) {
        EXPECT_NE(map.find(key), map.end()) << "entry " << key << " lost from before the tombstones";
    }
    for (int key = 150; key < 200; ++key) {
        EXPECT_NE(map.find(key), map.end()) << "entry " << key << " lost from beyond the tombstones";
    }
    for (int key = 50; key < 150; ++key) {
        EXPECT_EQ(map.find(key), map.end()) << "erased entry " << key << " still present";
    }
}

TEST_F(IncrementalRehashMapTest, NarrowHashClustersWithoutLosingEntries) {
    NarrowHashMap map;
    for (int key = 0; key < 1000; ++key) {
        map.emplace(key, key);
    }
    for (int key = 0; key < 1000; ++key) {
        ASSERT_NE(map.find(key), map.end()) << "entry " << key << " lost under heavy clustering";
    }
    for (int key = 0; key < 1000; key += 3) {
        EXPECT_EQ(map.erase(key), 1U);
    }
    for (int key = 0; key < 1000; ++key) {
        const bool should_be_present = (key % 3) != 0;
        EXPECT_EQ(map.find(key) != map.end(), should_be_present) << "entry " << key;
    }
}

TEST_F(IncrementalRehashMapTest, DestructionDestroysEveryEntry) {
    {
        CountedMap map;
        for (int key = 0; key < 1000; ++key) {
            map.emplace(key, CountedValue(key));
        }
        EXPECT_GT(CountedValue::live_count(), 0);
    }
    EXPECT_EQ(CountedValue::live_count(), 0) << "the map's destructor left entries alive";
}

TEST_F(IncrementalRehashMapTest, ClearDestroysEveryEntry) {
    CountedMap map;
    for (int key = 0; key < 500; ++key) {
        map.emplace(key, CountedValue(key));
    }
    map.clear();
    EXPECT_EQ(CountedValue::live_count(), 0) << "clear() left entries alive";
}

TEST_F(IncrementalRehashMapTest, EraseDestroysTheEntryItRemoves) {
    CountedMap map;
    map.emplace(1, CountedValue(1));
    const int live_before = CountedValue::live_count();
    EXPECT_EQ(map.erase(1), 1U);
    EXPECT_EQ(CountedValue::live_count(), live_before - 1);
}

TEST_F(IncrementalRehashMapTest, MigrationDestroysTheEntryItMovedFrom) {
    SteppedCountedMap map;
    int key = 0;
    while (!map.is_migrating() && key < 100'000) {
        map.emplace(key, CountedValue(key));
        ++key;
    }
    ASSERT_TRUE(map.is_migrating());

    // Drive the migration to completion, then check that a moved-from entry was destroyed
    // rather than merely abandoned: one live value per entry in the map, and no more.
    while (map.is_migrating()) {
        map.erase(-1);
    }
    EXPECT_EQ(CountedValue::live_count(), key) << "a migration left moved-from entries alive";
}

TEST_F(IncrementalRehashMapTest, NoSingleOperationMovesMoreThanTheMigrationRate) {
    // The property the class exists for. Counted rather than timed, so a loaded machine cannot
    // make it flaky, and an implementation that went back to rehashing in one pass would fail
    // it immediately.
    CountedMap map;
    int worst_case_moves = 0;
    for (int key = 0; key < 20'000; ++key) {
        const int moves_before = CountedValue::moves;
        map.emplace(key, CountedValue(key));
        const int moves_for_this_operation = CountedValue::moves - moves_before;
        // One move is the value being copied into place; the rest are migration work.
        worst_case_moves = std::max(worst_case_moves, moves_for_this_operation);
        ASSERT_LE(static_cast<size_t>(moves_for_this_operation), CountedMap::migration_slots_per_operation + 1)
            << "operation " << key << " moved " << moves_for_this_operation << " entries, at a map size of " << map.size();
    }
    EXPECT_GT(worst_case_moves, 0) << "no migration happened, so the bound was never tested";
}

TEST_F(IncrementalRehashMapTest, TheBoundHoldsAcrossManyDoublings) {
    // 200,000 entries crosses a dozen doublings. The old behaviour was O(capacity) in the one
    // operation that crossed each of them, and that is what has to stay gone as the map grows.
    CountedMap map;
    for (int key = 0; key < 200'000; ++key) {
        const int moves_before = CountedValue::moves;
        map.emplace(key, CountedValue(key));
        ASSERT_LE(static_cast<size_t>(CountedValue::moves - moves_before), CountedMap::migration_slots_per_operation + 1)
            << "the per-operation bound broke at a map size of " << map.size();
    }
    EXPECT_EQ(map.size(), 200'000U);
}

TEST_F(IncrementalRehashMapTest, EachTableAllocationIsReportedOnceAndWhole) {
    AllocationGrowthReporter reporter;
    reporter.report_threshold_bytes = 1024;
    std::vector<size_t> reported_sizes;
    reporter.on_large_allocation = [&reported_sizes](size_t bytes, size_t largest) {
        reported_sizes.push_back(bytes);
        EXPECT_GE(largest, bytes);
    };

    IntMap map(0, std::hash<int>{}, std::equal_to<int>{}, &reporter);
    for (int key = 0; key < 20'000; ++key) {
        map.emplace(key, key);
    }

    ASSERT_FALSE(reported_sizes.empty()) << "the reporter never fired, so growth is invisible again";
    EXPECT_EQ(map.size(), 20'000U);
    // One report per table rather than one per array, and each table larger than the last, so
    // the log reads as a structure doubling rather than as unrelated allocations.
    for (size_t index = 1; index < reported_sizes.size(); ++index) {
        EXPECT_GT(reported_sizes[index], reported_sizes[index - 1]);
    }
    EXPECT_EQ(reporter.largest_allocation_bytes.load(), reported_sizes.back());
}

TEST_F(IncrementalRehashMapTest, AllocationsBelowTheThresholdAreNotReported) {
    AllocationGrowthReporter reporter;
    reporter.report_threshold_bytes = 1024UL * 1024UL * 1024UL;
    size_t reports = 0;
    reporter.on_large_allocation = [&reports](size_t, size_t) { ++reports; };

    IntMap map(0, std::hash<int>{}, std::equal_to<int>{}, &reporter);
    for (int key = 0; key < 1000; ++key) {
        map.emplace(key, key);
    }
    EXPECT_EQ(reports, 0U) << "a small table was reported, which is the noise the threshold exists to prevent";
}

TEST_F(IncrementalRehashMapTest, AMapWithNoReporterIsUnaffected) {
    IntMap map(0, std::hash<int>{}, std::equal_to<int>{}, nullptr);
    for (int key = 0; key < 5000; ++key) {
        map.emplace(key, key);
    }
    EXPECT_EQ(map.size(), 5000U);
}

TEST_F(IncrementalRehashMapTest, RandomisedOperationsAgreeWithUnorderedMap) {
    // Differential testing against the standard library. Three seeds and three shapes:
    // insert-heavy, erase-heavy, and balanced churn over a small key space so that keys are
    // reused and tombstones accumulate.
    const std::vector<uint32_t> seeds{1U, 20'260'811U, 987'654'321U};
    const std::vector<int> erase_weights{1, 5, 8};

    for (size_t shape = 0; shape < seeds.size(); ++shape) {
        StringMap map;
        std::unordered_map<int, std::string> oracle;
        std::mt19937 generator(seeds[shape]);
        const int erase_weight = erase_weights[shape];

        for (int round = 0; round < 50'000; ++round) {
            const int key = static_cast<int>(generator() % 2000);
            const int action = static_cast<int>(generator() % 10);
            if (action < erase_weight) {
                EXPECT_EQ(map.erase(key), oracle.erase(key)) << "shape " << shape << " round " << round;
            } else if (action < erase_weight + 1) {
                const std::string value = "assigned" + std::to_string(round);
                map.insert_or_assign(key, value);
                oracle[key] = value;
            } else {
                const std::string value = "value" + std::to_string(key);
                map.emplace(key, value);
                oracle.emplace(key, value);
            }
            ASSERT_EQ(map.size(), oracle.size()) << "shape " << shape << " round " << round;
        }

        for (const auto& expected : oracle) {
            const auto found = map.find(expected.first);
            ASSERT_NE(found, map.end()) << "shape " << shape << ": entry " << expected.first << " missing";
            EXPECT_EQ(found->second, expected.second);
        }
        size_t visited = 0;
        for (const auto& entry : map) {
            const auto expected = oracle.find(entry.first);
            ASSERT_NE(expected, oracle.end()) << "shape " << shape << ": iteration produced an entry not in the oracle";
            EXPECT_EQ(entry.second, expected->second);
            ++visited;
        }
        EXPECT_EQ(visited, oracle.size()) << "shape " << shape;
    }
}

#ifdef PUBSUB_ITC_FW_THREAD_CHECKS
TEST_F(IncrementalRehashMapTest, ASecondThreadIsRejected) {
    IntMap map;
    map.emplace(1, 1);

    bool threw_precondition = false;
    std::thread intruder([&map, &threw_precondition]() {
        try {
            (void)map.find(1);
        } catch (const PreconditionAssertion&) {
            threw_precondition = true;
        }
    });
    intruder.join();
    EXPECT_TRUE(threw_precondition) << "a second thread was allowed to touch a thread-confined map";
}

TEST_F(IncrementalRehashMapTest, ConfinementIsClaimedByWhicheverThreadTouchesItFirst) {
    IntMap map;
    bool inserted_from_other_thread = false;
    std::thread owner([&map, &inserted_from_other_thread]() {
        map.emplace(1, 1);
        inserted_from_other_thread = map.find(1) != map.end();
    });
    owner.join();
    EXPECT_TRUE(inserted_from_other_thread);
    // The map was claimed by the thread that has now finished, so this one is the intruder.
    EXPECT_THROW((void)map.find(1), PreconditionAssertion);
}

TEST_F(IncrementalRehashMapTest, AMapHandedOverIsOwnedByTheThreadThatTookItOver) {
    // Built and filled on this thread, then handed to another thread that uses it from then on, as
    // the matching engine's order book is: filled while the engine is constructed, used on the
    // engine's own thread.
    IntMap map;
    map.reserve(16);
    map.emplace(1, 1);

    bool found_on_new_owner = false;
    bool refused_on_new_owner = false;
    std::thread new_owner([&map, &found_on_new_owner, &refused_on_new_owner]() {
        try {
            map.hand_over_ownership();
            found_on_new_owner = map.find(1) != map.end();
            map.emplace(2, 2);
        } catch (const PreconditionAssertion&) {
            refused_on_new_owner = true;
        }
    });
    new_owner.join();
    EXPECT_FALSE(refused_on_new_owner) << "the thread the map was handed to was refused";
    EXPECT_TRUE(found_on_new_owner);
    // The map now belongs to the thread it was handed to, so the thread that built it is refused.
    EXPECT_THROW((void)map.find(1), PreconditionAssertion);
}
#endif

// The worked example of docs/framework/deleting_without_erased_marks.md, section 2, in the smallest table, 16 slots: A in
// its home slot 2, B (home 2) pushed to 3, C (home 3) pushed to 4, D in its home slot 5. Erasing A moves B back to 2 and
// C back to 3, and leaves D, whose home is 5, where it is.
TEST_F(IncrementalRehashMapTest, ErasingShiftsLaterEntriesOfTheRunBackIntoTheGap) {
    HomeMap map;
    map.reserve(4);
    ASSERT_EQ(map.capacity(), 16U);
    const int a = 2;
    const int b = 18;
    const int c = 19;
    const int d = 5;
    for (const int key : {a, b, c, d}) {
        map.emplace(key, key);
    }
    ASSERT_EQ(keys_in_slot_order(map), (std::vector<int>{a, b, c, d}));
    EXPECT_EQ(map.erase(a), 1U);
    EXPECT_EQ(keys_in_slot_order(map), (std::vector<int>{b, c, d})) << "B and C move back to slots 2 and 3; D stays in 5";
    for (const int key : {b, c, d}) {
        EXPECT_NE(map.find(key), map.end()) << key;
    }
    EXPECT_EQ(map.find(a), map.end());
    EXPECT_EQ(map.slots_marked_erased(), 0U);
    // The slot C left, 4, is now empty: an entry whose home is 4 goes straight into it, before D.
    map.emplace(20, 20);
    EXPECT_EQ(keys_in_slot_order(map), (std::vector<int>{b, c, 20, d}));
}

// A run that wraps from the last slot to the first: 15 in its home slot 15, then 31 and 47, both home 15, in slots 0 and
// 1. Erasing 15 moves 31 back to 15 and 47 back to 0; erasing 31 then moves 47 back across the end, to 15.
TEST_F(IncrementalRehashMapTest, ErasingShiftsBackAcrossTheEndOfTheTable) {
    HomeMap map;
    map.reserve(4);
    ASSERT_EQ(map.capacity(), 16U);
    for (const int key : {15, 31, 47}) {
        map.emplace(key, key);
    }
    ASSERT_EQ(keys_in_slot_order(map), (std::vector<int>{31, 47, 15}));
    EXPECT_EQ(map.erase(15), 1U);
    EXPECT_EQ(keys_in_slot_order(map), (std::vector<int>{47, 31})) << "31 moves back to slot 15, and 47 to slot 0";
    EXPECT_EQ(map.erase(31), 1U);
    EXPECT_EQ(keys_in_slot_order(map), (std::vector<int>{47})) << "47 moves back across the end, to slot 15";
    EXPECT_NE(map.find(47), map.end());
    EXPECT_EQ(map.slots_marked_erased(), 0U);
}

// An entry moves back only as far as its home: 3 in slot 3, 19 (home 3) in slot 4, 4 (home 4) in slot 5. Erasing 3 moves
// 19 back to 3, and 4 back to 4, its home. Erasing 19 then leaves 4 in slot 4: slot 3 is before its home, and a search
// for it, starting at 4, would never look there.
TEST_F(IncrementalRehashMapTest, AnEntryMovesBackOnlyAsFarAsItsHome) {
    HomeMap map;
    map.reserve(4);
    ASSERT_EQ(map.capacity(), 16U);
    for (const int key : {3, 19, 4}) {
        map.emplace(key, key);
    }
    ASSERT_EQ(keys_in_slot_order(map), (std::vector<int>{3, 19, 4}));
    EXPECT_EQ(map.erase(3), 1U);
    EXPECT_EQ(keys_in_slot_order(map), (std::vector<int>{19, 4}));
    EXPECT_EQ(map.erase(19), 1U);
    EXPECT_EQ(keys_in_slot_order(map), (std::vector<int>{4}));
    EXPECT_NE(map.find(4), map.end());
    // Had 4 been moved into slot 3, the search from its home, 4, would meet an empty slot at once and not find it; and
    // an entry whose home is 3 goes into slot 3 rather than after 4.
    map.emplace(35, 35);
    EXPECT_EQ(keys_in_slot_order(map), (std::vector<int>{35, 4}));
}

// Inserting and erasing in any balance never marks a slot, so a reserved table is never copied.
TEST_F(IncrementalRehashMapTest, ChurnLeavesNoSlotMarkedAndNeverCopiesTheTable) {
    IncrementalRehashMap<int, int, NarrowHash> map;
    map.reserve(4096);
    const size_t capacity = map.capacity();
    std::mt19937 generator(7); // NOLINT(cert-msc32-c,cert-msc51-cpp) -- a fixed seed, so that a failure repeats exactly
    std::uniform_int_distribution<int> keys(0, 3000);
    for (int step = 0; step < 200'000; ++step) {
        const int key = keys(generator);
        if (map.find(key) == map.end()) {
            map.emplace(key, key);
        } else {
            map.erase(key);
        }
        ASSERT_EQ(map.slots_marked_erased(), 0U) << "at step " << step;
    }
    EXPECT_EQ(map.capacity(), capacity);
    EXPECT_FALSE(map.is_migrating());
}

// Random inserts and erases, with keys that collide heavily and a table that grows, so that erasing happens in both tables
// of a migration, compared after every step with std::unordered_map.
TEST_F(IncrementalRehashMapTest, InsertsAndErasesAgreeWithAReferenceMap) {
    IncrementalRehashMap<int, int, NarrowHash> map;
    std::unordered_map<int, int> reference;
    std::mt19937 generator(11); // NOLINT(cert-msc32-c,cert-msc51-cpp) -- a fixed seed, so that a failure repeats exactly
    std::uniform_int_distribution<int> keys(0, 5000);
    std::uniform_int_distribution<int> choice(0, 9);
    for (int step = 0; step < 100'000; ++step) {
        const int key = keys(generator);
        if (choice(generator) < 6) {
            const bool inserted = map.emplace(key, step).second;
            const bool reference_inserted = reference.emplace(key, step).second;
            ASSERT_EQ(inserted, reference_inserted) << "at step " << step;
        } else {
            ASSERT_EQ(map.erase(key), reference.erase(key)) << "at step " << step;
        }
        ASSERT_EQ(map.size(), reference.size()) << "at step " << step;
        if (step % 997 == 0) {
            for (const auto& [reference_key, reference_value] : reference) {
                const auto found = map.find(reference_key);
                ASSERT_NE(found, map.end()) << reference_key << " lost at step " << step;
                ASSERT_EQ(found->second, reference_value);
            }
        }
    }
    for (int key = 0; key <= 5000; ++key) {
        ASSERT_EQ(map.find(key) != map.end(), reference.count(key) == 1) << key;
    }
}

// Removing every entry by walking the map, erasing as it goes, visits every entry and leaves the map empty, however the
// entries shift back.
TEST_F(IncrementalRehashMapTest, ErasingWhileWalkingVisitsEveryEntryAndEmptiesTheMap) {
    IncrementalRehashMap<int, int, NarrowHash> map;
    map.reserve(512);
    for (int key = 0; key < 200; ++key) {
        map.emplace(key, key);
    }
    std::unordered_map<int, int> visited;
    for (auto entry = map.begin(); entry != map.end();) {
        ++visited[entry->first];
        entry = map.erase(entry);
    }
    EXPECT_EQ(map.size(), 0U);
    EXPECT_EQ(visited.size(), 200U);
}

// remove(iterator) is the same removal as erase(iterator), shifting later entries back, for a caller that has found the
// entry and is not walking the map.
TEST_F(IncrementalRehashMapTest, RemoveByIteratorShiftsLaterEntriesBack) {
    HomeMap map;
    map.reserve(4);
    for (const int key : {2, 18, 19, 5}) {
        map.emplace(key, key);
    }
    map.remove(map.find(2));
    EXPECT_EQ(keys_in_slot_order(map), (std::vector<int>{18, 19, 5}));
    EXPECT_EQ(map.size(), 3U);
    EXPECT_EQ(map.find(2), map.end());
    map.remove(map.end());
    EXPECT_EQ(map.size(), 3U) << "removing end() does nothing";
    EXPECT_EQ(map.slots_marked_erased(), 0U);
}

// Entries moved into a larger table by a migration keep their hashes, so they are still found there and can still be
// shifted back; erases happen in both tables while each migration is under way.
TEST_F(IncrementalRehashMapTest, EntriesMovedByAMigrationAreFoundAndErasedByTheirKeys) {
    IntMap map;
    std::unordered_map<int, int> reference;
    size_t migrations_seen = 0;
    bool was_migrating = false;
    for (int key = 1; key <= 20'000; ++key) {
        map.emplace(key * 7919, key);
        reference.emplace(key * 7919, key);
        if (key % 3 == 0) {
            const int erased = (key - 1) * 7919;
            ASSERT_EQ(map.erase(erased), reference.erase(erased)) << key;
        }
        if (map.is_migrating() && !was_migrating) {
            ++migrations_seen;
        }
        was_migrating = map.is_migrating();
    }
    ASSERT_GE(migrations_seen, 5U) << "the map must have grown through several migrations for this test to mean anything";
    ASSERT_EQ(map.size(), reference.size());
    for (const auto& [key, value] : reference) {
        const auto found = map.find(key);
        ASSERT_NE(found, map.end()) << key;
        EXPECT_EQ(found->second, value);
    }
    for (int key = 1; key <= 20'000; ++key) {
        EXPECT_EQ(map.find(key * 7919) != map.end(), reference.count(key * 7919) == 1) << key;
    }
}

TEST_F(IncrementalRehashMapTest, HoldingInMemoryLocksEveryPageOfTheTablesAndReleasingUnlocksThem) {
    if (pubsub_itc_fw::tests_common::built_with_thread_sanitizer) {
        GTEST_SKIP() << pubsub_itc_fw::tests_common::thread_sanitizer_ignores_memory_locking;
    }
    const size_t before = locked_kilobytes();
    {
        IntMap map;
        map.reserve(1 << 20);
        ASSERT_EQ(map.hold_in_memory(), 0) << "locking failed: this test locks " << map.bytes_to_hold_in_memory() / 1024
                                           << " KiB, so the locked-memory limit (ulimit -l) must be at least that; "
                                           << "a Docker container needs --ulimit memlock=-1:-1";
        const size_t table_kilobytes = map.capacity() * (1 + 8 + 4) / 1024;
        EXPECT_GE(locked_kilobytes() - before, table_kilobytes) << "every page of the three arrays must be locked";
        EXPECT_LE(locked_kilobytes() - before, map.bytes_to_hold_in_memory() / 1024) << "no more than the map said it would lock";
        for (int key = 0; key < 1000; ++key) {
            map.emplace(key, key * 2);
        }
        for (int key = 0; key < 1000; ++key) {
            ASSERT_EQ(map.find(key)->second, key * 2);
        }
    }
    EXPECT_EQ(locked_kilobytes(), before) << "releasing a locked table must unlock it";
}

// A small table's arrays come from the heap, which keeps the memory when it is freed, so only unlocking it gives the
// lock back; a large table's arrays are mapped on their own and freeing them unmaps them, which unlocks them anyway.
TEST_F(IncrementalRehashMapTest, ReleasingASmallLockedTableUnlocksIt) {
    if (pubsub_itc_fw::tests_common::built_with_thread_sanitizer) {
        GTEST_SKIP() << pubsub_itc_fw::tests_common::thread_sanitizer_ignores_memory_locking;
    }
    const size_t before = locked_kilobytes();
    {
        IntMap map;
        map.reserve(1000);
        ASSERT_EQ(map.hold_in_memory(), 0);
        ASSERT_GT(locked_kilobytes(), before);
    }
    EXPECT_EQ(locked_kilobytes(), before) << "releasing a locked table must unlock it";
}

TEST_F(IncrementalRehashMapTest, HoldingInMemoryFailsWithAnErrorWhenTheLimitIsTooLow) {
    if (pubsub_itc_fw::tests_common::built_with_thread_sanitizer) {
        GTEST_SKIP() << pubsub_itc_fw::tests_common::thread_sanitizer_ignores_memory_locking;
    }
    if (::geteuid() == 0) {
        GTEST_SKIP() << "run as root, the process may lock memory whatever its limit";
    }
    IntMap map;
    map.reserve(1 << 20);
    int error = 0;
    {
        const LockedMemoryLimitLowered limit(64 * 1024);
        error = map.hold_in_memory();
    }
    EXPECT_EQ(error, ENOMEM);
    map.emplace(1, 2);
    EXPECT_EQ(map.find(1)->second, 2) << "a map that could not be locked is still usable";
}

} // namespaces

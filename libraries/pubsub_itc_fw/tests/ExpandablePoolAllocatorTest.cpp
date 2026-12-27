// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <algorithm> // For std::find
#include <array>
#include <atomic> // For std::atomic

#include <chrono>
#include <functional> // For std::function
#include <iostream>   // for cout in statistics
#include <memory>     // For std::unique_ptr
#include <mutex>
#include <random> // For std::shuffle
#include <set>
#include <string> // For std::string
#include <thread> // For std::thread
#include <unordered_set>
#include <utility>
#include <vector> // For std::vector

#include <cstddef> // for size_t
#include <cstdint>
#include <fstream>

#include <sys/resource.h>
#include <sys/wait.h>
#include <unistd.h>

#include <gtest/gtest.h> // Google Test framework

#include <pubsub_itc_fw/AllocatorBehaviourStatistics.hpp>
#include <pubsub_itc_fw/ExpandablePoolAllocator.hpp>
#include <pubsub_itc_fw/FixedSizeMemoryPool.hpp>
#include <pubsub_itc_fw/FwLogLevel.hpp>
#include <pubsub_itc_fw/PoolStatistics.hpp>
#include <pubsub_itc_fw/PreconditionAssertion.hpp>
#include <pubsub_itc_fw/PubSubItcException.hpp>
#include <pubsub_itc_fw/QuillLogger.hpp>
#include <pubsub_itc_fw/UseHugePagesFlag.hpp>
#include <pubsub_itc_fw/tests_common/LatencyRecorder.hpp>
#include <pubsub_itc_fw/tests_common/ThreadSanitizerBuild.hpp>

using pubsub_itc_fw::tests_common::LatencyRecorder;
namespace pubsub_itc_fw::tests {
struct TestObject;
}

namespace {
// Helper: verify all pointers are unique and non-null
void expect_unique_non_null(const std::vector<pubsub_itc_fw::tests::TestObject*>& ptrs, const char* context) {
    for (size_t i = 0; i < ptrs.size(); ++i) {
        ASSERT_NE(ptrs[i], nullptr) << context << ": nullptr at index " << i;
    }
    std::unordered_set<pubsub_itc_fw::tests::TestObject*> seen;
    for (auto* p : ptrs) {
        EXPECT_TRUE(seen.insert(p).second) << context << ": duplicate pointer " << p;
    }
}

} // un-named namespace

namespace pubsub_itc_fw::tests {

// --- Test Object Definition ---
// A simple test object to be managed by the pool.
// It tracks its construction/destruction and ensures it's large enough for the intrusive free list.
struct TestObject {
    int id_ = 0; // Instance-specific ID
    // Pad with data to ensure it's larger than FixedSizeMemoryPool::FreeListNode (sizeof(std::atomic<T*>))
    std::byte padding_[128]; // Ensure sufficient size for intrusive linking

    // Static counters to track allocations and deallocations across all instances
    static std::atomic<int> constructor_count_;
    static std::atomic<int> destructor_count_;

    ~TestObject() {
        destructor_count_++;
    }

    TestObject() {
        constructor_count_++;
    }

    // Reset static counters before each test case
    static void reset_counts() {
        constructor_count_ = 0;
        destructor_count_ = 0;
    }
};

// Initialize static members
std::atomic<int> TestObject::constructor_count_(0);
std::atomic<int> TestObject::destructor_count_(0);

class ExpandablePoolAllocatorTest : public ::testing::Test {
  protected:
    void SetUp() override {
        TestObject::reset_counts();
        pool_exhausted_callback_count_ = 0;
        invalid_free_callback_count_ = 0;
        huge_pages_error_callback_count_ = 0;

        unit_test_logger_ = std::make_unique<pubsub_itc_fw::QuillLogger>(pubsub_itc_fw::FwLogLevel::Debug);
    }

    std::atomic<int> pool_exhausted_callback_count_;
    std::atomic<int> invalid_free_callback_count_;
    std::atomic<int> huge_pages_error_callback_count_;
    std::unique_ptr<pubsub_itc_fw::QuillLogger> unit_test_logger_;

    // Callbacks for the allocator to use
    std::function<void(void*, int)> handler_for_pool_exhausted_ = [this]([[maybe_unused]] void* for_sender_client_use, [[maybe_unused]] int objects_per_pool) {
        this->pool_exhausted_callback_count_++;
    };

    std::function<void(void*, void*)> handler_for_invalid_free_ = [this]([[maybe_unused]] void* for_receiver_client_use,
                                                                         [[maybe_unused]] void* object_to_deallocate) { this->invalid_free_callback_count_++; };

    std::function<void(void*)> handler_for_huge_pages_error_ = [this]([[maybe_unused]] void* for_client_use) { this->huge_pages_error_callback_count_++; };

    // Convenience factory.
    ExpandablePoolAllocator<TestObject> make_allocator(std::string name, int objects_per_pool, int initial_pools = 1, int threshold = 1) {
        return {std::move(name),
                objects_per_pool,
                initial_pools,
                threshold,
                handler_for_pool_exhausted_,
                handler_for_invalid_free_,
                handler_for_huge_pages_error_,
                UseHugePagesFlag(UseHugePagesFlag::DoNotUseHugePages)};
    }
};

TEST_F(ExpandablePoolAllocatorTest, BasicAllocationAndDeallocation) {
    const int objects_per_pool = 10;
    const int initial_pools = 1;
    const int expansion_threshold = 1;

    auto allocator = make_allocator("BasicTest", objects_per_pool, initial_pools, expansion_threshold);

    std::vector<TestObject*> allocated_objects;
    for (int i = 0; i < objects_per_pool; ++i) {
        TestObject* allocated_object = allocator.allocate();
        ASSERT_NE(allocated_object, nullptr);
        allocated_objects.push_back(allocated_object);
    }

    EXPECT_EQ(TestObject::constructor_count_.load(), objects_per_pool);

    for (TestObject* allocated_object : allocated_objects) {
        allocator.deallocate(allocated_object);
    }

    EXPECT_EQ(TestObject::destructor_count_.load(), objects_per_pool);
}

TEST_F(ExpandablePoolAllocatorTest, PoolExpansionOnExhaustion) {
    const int objects_per_pool = 5;
    const int initial_pools = 1;
    const int expansion_threshold = 2;

    auto allocator = make_allocator("ExpansionTest", objects_per_pool, initial_pools, expansion_threshold);

    std::vector<TestObject*> allocated_objects;
    for (int i = 0; i < objects_per_pool + 1; ++i) {
        TestObject* allocated_object = allocator.allocate();
        ASSERT_NE(allocated_object, nullptr);
        allocated_objects.push_back(allocated_object);
    }

    EXPECT_EQ(pool_exhausted_callback_count_.load(), 1);
    EXPECT_EQ(TestObject::constructor_count_.load(), objects_per_pool + 1);

    for (TestObject* allocated_object : allocated_objects) {
        allocator.deallocate(allocated_object);
    }

    EXPECT_EQ(TestObject::destructor_count_.load(), objects_per_pool + 1);
}

TEST_F(ExpandablePoolAllocatorTest, MaxChainLengthEnforcement) {
    const int objects_per_pool = 10;
    const int initial_pools = 1;
    const int expansion_threshold = 1;

    ExpandablePoolAllocator<int> allocator("MaxChainLengthEnforcement", objects_per_pool, initial_pools, expansion_threshold, handler_for_pool_exhausted_,
                                           handler_for_invalid_free_, handler_for_huge_pages_error_, UseHugePagesFlag(UseHugePagesFlag::DoNotUseHugePages));

    std::vector<int*> pointers;
    pointers.reserve(objects_per_pool);

    for (int i = 0; i < objects_per_pool; ++i) {
        int* pointer = allocator.allocate();
        ASSERT_NE(pointer, nullptr) << "allocator returned nullptr during initial allocation";
        pointers.push_back(pointer);
    }

    auto statistics_after_initial_allocations = allocator.get_behaviour_statistics();

    // double-free: is_constructed check should catch it
    for (int* pointer : pointers) {
        allocator.deallocate(pointer);
    }

    auto statistics_after_deallocation = allocator.get_behaviour_statistics();
    EXPECT_EQ(statistics_after_initial_allocations.expansion_events, statistics_after_deallocation.expansion_events)
        << "deallocation must not trigger pool expansion";

    for (int* pointer : pointers) {
        allocator.deallocate(pointer);
    }

    auto statistics_after_over_free = allocator.get_behaviour_statistics();
    EXPECT_EQ(statistics_after_deallocation.expansion_events, statistics_after_over_free.expansion_events)
        << "over-free attempts must not cause pool expansion";

    std::vector<int*> pointers_second_round;
    pointers_second_round.reserve(objects_per_pool);

    for (int i = 0; i < objects_per_pool; ++i) {
        int* pointer = allocator.allocate();
        ASSERT_NE(pointer, nullptr) << "allocator failed after over-free attempts";
        pointers_second_round.push_back(pointer);
    }

    auto statistics_after_second_allocations = allocator.get_behaviour_statistics();
    EXPECT_EQ(statistics_after_over_free.expansion_events, statistics_after_second_allocations.expansion_events)
        << "allocator should not expand when reusing the existing pool";

    for (int* pointer : pointers_second_round) {
        allocator.deallocate(pointer);
    }
}

TEST_F(ExpandablePoolAllocatorTest, ConcurrentAllocationAndDeallocation) {
    const int objects_per_pool = 10;
    const int initial_pools = 1;
    const int expansion_threshold = 8;
    const int64_t total_threads = 4; // not an int due to use in multiplication result
    const int allocations_per_thread = 20;

    auto allocator = make_allocator("ConcurrentTest", objects_per_pool, initial_pools, expansion_threshold);

    std::vector<TestObject*> thread_safe_allocated_objects_ptr_list(total_threads * allocations_per_thread);
    std::atomic<int> thread_safe_counter(0);
    std::vector<std::thread> threads;
    threads.reserve(total_threads);
    for (int i = 0; i < total_threads; ++i) {
        threads.emplace_back([&]() {
            for (int j = 0; j < allocations_per_thread; ++j) {
                TestObject* allocated_object = allocator.allocate();
                if (allocated_object != nullptr) {
                    allocated_object->id_ = j + 1;
                    const int index = thread_safe_counter.fetch_add(1, std::memory_order_relaxed);
                    thread_safe_allocated_objects_ptr_list[index] = allocated_object;
                }
            }
        });
    }

    for (auto& t : threads) {
        t.join();
    }

    const int total_expected_allocations = total_threads * allocations_per_thread;
    const int successful_allocations = thread_safe_counter.load();

    EXPECT_EQ(successful_allocations, total_expected_allocations);
    EXPECT_EQ(TestObject::constructor_count_.load(), total_expected_allocations);

    // Note: We do not care that on some embedded Linux targets `std::random_device` is deterministic, this is just a test after all.
    std::shuffle(thread_safe_allocated_objects_ptr_list.begin(), thread_safe_allocated_objects_ptr_list.end(),
                 std::default_random_engine(std::random_device()()));

    for (auto* allocated_object : thread_safe_allocated_objects_ptr_list) {
        if (allocated_object != nullptr) {
            allocator.deallocate(allocated_object);
        }
    }

    EXPECT_EQ(TestObject::destructor_count_.load(), total_expected_allocations);
}

TEST_F(ExpandablePoolAllocatorTest, InvalidDeallocation) {
    const int objects_per_pool = 10;
    const int initial_pools = 1;
    const int expansion_threshold = 1;

    auto allocator = make_allocator("InvalidDeallocationTest", objects_per_pool, initial_pools, expansion_threshold);

    TestObject invalid_object;
    allocator.deallocate(&invalid_object);

    EXPECT_EQ(invalid_free_callback_count_.load(), 1);
}

TEST_F(ExpandablePoolAllocatorTest, HugePagesBehavior) {
    const int objects_per_pool = 10;
    const int initial_pools = 1;
    const int expansion_threshold = 1;

    const ExpandablePoolAllocator<TestObject> allocator_hp("HugePagesTest", objects_per_pool, initial_pools, expansion_threshold, handler_for_pool_exhausted_,
                                                           handler_for_invalid_free_, handler_for_huge_pages_error_,
                                                           UseHugePagesFlag(UseHugePagesFlag::DoUseHugePages));

    EXPECT_GE(huge_pages_error_callback_count_.load(), 0);

    huge_pages_error_callback_count_ = 0;
    const ExpandablePoolAllocator<TestObject> allocator_no_hp("NoHugePagesTest", objects_per_pool, initial_pools, expansion_threshold,
                                                              handler_for_pool_exhausted_, handler_for_invalid_free_, handler_for_huge_pages_error_,
                                                              UseHugePagesFlag(UseHugePagesFlag::DoNotUseHugePages));

    EXPECT_EQ(huge_pages_error_callback_count_.load(), 0);
}

TEST_F(ExpandablePoolAllocatorTest, ThunderingHerdExpansionRace) {
    const int objects_per_pool = 1;
    const int initial_pools = 1;
    const int expansion_threshold = 100;
    const int num_threads = 80;

    ExpandablePoolAllocator<TestObject> allocator("RaceTest", objects_per_pool, initial_pools, expansion_threshold, handler_for_pool_exhausted_,
                                                  handler_for_invalid_free_, handler_for_huge_pages_error_,
                                                  UseHugePagesFlag(UseHugePagesFlag::DoNotUseHugePages));

    std::atomic<bool> start_gate{false};
    std::vector<TestObject*> results(num_threads, nullptr);
    std::vector<std::thread> threads;
    threads.reserve(num_threads);
    for (int i = 0; i < num_threads; ++i) {
        threads.emplace_back([&, i]() {
            while (!start_gate) {
                std::this_thread::yield();
            }
            results[i] = allocator.allocate();
        });
    }

    start_gate = true;
    for (auto& t : threads) {
        t.join();
    }

    int success_count = 0;
    for (auto* ptr : results) {
        if (ptr != nullptr) {
            success_count++;
            allocator.deallocate(ptr);
        }
    }

    EXPECT_EQ(success_count, num_threads);
    // Every thread needs a node of its own, so at least num_threads - initial_pools pools are added. Pools are added
    // without a lock, so two threads that find the chain full at once may each add one, and more may be added than
    // were strictly needed; what must hold is that every pool added is in the chain, once.
    EXPECT_GE(pool_exhausted_callback_count_.load(), num_threads - initial_pools);
    EXPECT_EQ(allocator.get_pool_statistics().number_of_pools_, initial_pools + pool_exhausted_callback_count_.load())
        << "a pool added was lost from the chain, or linked into it twice";
}

TEST_F(ExpandablePoolAllocatorTest, NoInitialPoolIsRefused) {
    EXPECT_THROW(make_allocator("NoInitialPool", 4, 0), PreconditionAssertion);
}

// Every initial pool is made when the allocator is, so that none has to be added in the middle of real work; and a pool
// with no free object is counted as full.
TEST_F(ExpandablePoolAllocatorTest, EveryInitialPoolIsMadeAtTheStartAndAFullPoolIsCounted) {
    auto allocator = make_allocator("InitialPools", 4, 3);
    const PoolStatistics at_start = allocator.get_pool_statistics();
    EXPECT_EQ(at_start.number_of_pools_, 3) << "the initial pools were not all made when the allocator was";
    EXPECT_EQ(at_start.number_of_full_pools_, 0);

    std::vector<TestObject*> objects;
    objects.reserve(4);
    for (int i = 0; i < 4; ++i) {
        objects.push_back(allocator.allocate());
    }
    const PoolStatistics first_pool_full = allocator.get_pool_statistics();
    EXPECT_EQ(first_pool_full.number_of_pools_, 3);
    EXPECT_EQ(first_pool_full.number_of_full_pools_, 1) << "the first pool has no free object, but is not counted as full";
    EXPECT_EQ(pool_exhausted_callback_count_.load(), 0);

    for (TestObject* object : objects) {
        allocator.deallocate(object);
    }
}

// Once the allocator has had to look past a full pool and take from a later one, it starts from that later pool next
// time, instead of walking the chain from its start again for every allocation. Its statistics show the difference:
// an allocation from the pool it starts from is counted as a fast-path allocation, a walk along the chain as slow.
TEST_F(ExpandablePoolAllocatorTest, AfterTakingFromALaterPoolTheNextAllocationStartsThere) {
    auto allocator = make_allocator("StartsFromLastPool", 4, 1);
    std::vector<TestObject*> objects;
    objects.reserve(6);
    for (int i = 0; i < 4; ++i) {
        objects.push_back(allocator.allocate());
    }
    objects.push_back(allocator.allocate()); // the first pool is full: a pool is added, by the slow path
    const AllocatorBehaviourStatistics before = allocator.get_behaviour_statistics();
    ASSERT_EQ(before.expansion_events, 1U);

    objects.push_back(allocator.allocate());
    const AllocatorBehaviourStatistics after = allocator.get_behaviour_statistics();
    EXPECT_EQ(after.fast_path_allocations, before.fast_path_allocations + 1) << "the allocation did not start from the pool last taken from";
    EXPECT_EQ(after.slow_path_allocations, before.slow_path_allocations);

    for (TestObject* object : objects) {
        allocator.deallocate(object);
    }
}

namespace {
struct LargeObject {
    std::array<std::byte, 4096> bytes{};
};
} // un-named namespace

// When the operating system refuses the memory for a new pool, the allocation throws and is counted as failed. The
// refusal is made to happen in a child process, whose limit on address space is set a little above what it already
// uses, so that pools of about a megabyte can be added only a few dozen times. The child reports by its exit status.
TEST_F(ExpandablePoolAllocatorTest, AnAllocationRefusedMemoryForANewPoolThrowsAndIsCounted) {
    if (pubsub_itc_fw::tests_common::built_with_thread_sanitizer) {
        GTEST_SKIP() << "ThreadSanitizer reserves address space of its own as the program runs, so a lowered limit on address space fails ThreadSanitizer "
                        "before the allocator";
    }
    constexpr int exit_counted = 0;
    constexpr int exit_limit_not_set = 2;
    constexpr int exit_never_refused = 3;
    constexpr int exit_not_counted = 4;

    const auto child = ::fork();
    ASSERT_NE(child, -1) << "fork failed";
    if (child == 0) {
        std::int64_t pages_in_use = 0;
        std::ifstream("/proc/self/statm") >> pages_in_use;
        const auto limit = (static_cast<rlim_t>(pages_in_use) * static_cast<rlim_t>(::sysconf(_SC_PAGESIZE))) + (static_cast<rlim_t>(64) * 1024 * 1024);
        const rlimit address_space{limit, limit};
        if (pages_in_use == 0 || ::setrlimit(RLIMIT_AS, &address_space) != 0) {
            ::_exit(exit_limit_not_set);
        }
        ExpandablePoolAllocator<LargeObject> allocator("RefusedMemory", 256, 1, 1, nullptr, nullptr, nullptr,
                                                       UseHugePagesFlag(UseHugePagesFlag::DoNotUseHugePages));
        try {
            for (int i = 0; i < 1'000'000; ++i) {
                static_cast<void>(allocator.allocate());
            }
        } catch (const PubSubItcException&) {
            ::_exit(allocator.get_behaviour_statistics().failed_allocations == 1U ? exit_counted : exit_not_counted);
        }
        ::_exit(exit_never_refused);
    }
    int status = 0;
    ASSERT_EQ(::waitpid(child, &status, 0), child);
    // glibc defines WIFEXITED and WEXITSTATUS in its own internal headers, which are not to be included directly;
    // sys/wait.h, included above, is the header that provides them.
    // NOLINTNEXTLINE(misc-include-cleaner)
    ASSERT_TRUE(WIFEXITED(status)) << "the child process did not exit normally";
    // NOLINTNEXTLINE(misc-include-cleaner)
    const int child_result = WEXITSTATUS(status);
    EXPECT_NE(child_result, exit_limit_not_set) << "the child could not lower its limit on address space";
    EXPECT_NE(child_result, exit_never_refused) << "a million allocations were made without the memory for a pool being refused";
    EXPECT_NE(child_result, exit_not_counted) << "the allocation was refused but not counted as failed";
    EXPECT_EQ(child_result, exit_counted);
}

// Many threads arriving at a full chain at once, again and again: each round makes a fresh allocator with pools of one
// node, and every thread takes and holds several nodes, so that the chain is full at nearly every allocation and
// threads add pools at the same moment. Then they free every node, each free walking the chain to find the node's pool.
// This is what docs/framework/tla/PoolChain.tla checks, run on the real code: no pool lost or linked twice, no node
// given twice, every node's pool found.
TEST_F(ExpandablePoolAllocatorTest, PoolsAddedByManyThreadsAtOnceAreEachLinkedOnceAndEveryNodeIsFreed) {
#ifdef USING_VALGRIND
    const int num_threads = 4;
    const int rounds = 5;
#else
    const int num_threads = 32;
    const int rounds = 50;
#endif
    const int held_per_thread = 8;

    for (int round = 0; round < rounds; ++round) {
        pool_exhausted_callback_count_ = 0;
        invalid_free_callback_count_ = 0;
        auto allocator = make_allocator("PoolsAddedAtOnce", 1, 1);

        std::atomic<bool> start_gate{false};
        std::atomic<int> ready{0};
        std::vector<std::vector<TestObject*>> held(static_cast<size_t>(num_threads));
        std::vector<std::thread> threads;
        threads.reserve(num_threads);
        for (int thread_index = 0; thread_index < num_threads; ++thread_index) {
            threads.emplace_back([&, thread_index]() {
                ready.fetch_add(1);
                while (!start_gate.load(std::memory_order_acquire)) {}
                for (int i = 0; i < held_per_thread; ++i) {
                    held[static_cast<size_t>(thread_index)].push_back(allocator.allocate());
                }
            });
        }
        while (ready.load() < num_threads) {
            std::this_thread::yield();
        }
        start_gate.store(true, std::memory_order_release);
        for (auto& thread : threads) {
            thread.join();
        }

        std::set<TestObject*> distinct;
        for (const auto& nodes : held) {
            distinct.insert(nodes.begin(), nodes.end());
        }
        const PoolStatistics full = allocator.get_pool_statistics();
        ASSERT_EQ(distinct.size(), static_cast<size_t>(num_threads * held_per_thread)) << "round " << round << ": a node was given out twice";
        ASSERT_EQ(full.number_of_pools_, 1 + pool_exhausted_callback_count_.load())
            << "round " << round << ": a pool added was lost from the chain, or linked into it twice";
        ASSERT_GE(full.number_of_pools_, num_threads * held_per_thread) << "round " << round << ": fewer pools than nodes held";

        // Free from many threads at once, each free finding its node's pool by walking the chain.
        std::vector<std::thread> freers;
        freers.reserve(num_threads);
        for (int thread_index = 0; thread_index < num_threads; ++thread_index) {
            freers.emplace_back([&, thread_index]() {
                for (TestObject* node : held[static_cast<size_t>(thread_index)]) {
                    allocator.deallocate(node);
                }
            });
        }
        for (auto& thread : freers) {
            thread.join();
        }
        ASSERT_EQ(invalid_free_callback_count_.load(), 0) << "round " << round << ": a node was freed whose pool deallocate() could not find";
        ASSERT_EQ(allocator.get_pool_statistics().number_of_allocated_objects_, 0) << "round " << round << ": not every node was returned to its pool";
    }
}

TEST_F(ExpandablePoolAllocatorTest, ProducerConsumerStressTest) {
    const int objects_per_pool = 100;
    const int initial_pools = 1;
    const int expansion_threshold = 50;
    const int num_producers = 4;
    const int num_consumers = 4;
    const int items_per_producer = 1000;

    auto allocator = make_allocator("StressTest", objects_per_pool, initial_pools, expansion_threshold);

    std::vector<TestObject*> queue;
    std::mutex queue_mutex;
    std::atomic<bool> production_finished{false};
    std::atomic<int> total_consumed{0};

    std::vector<std::thread> producers;
    producers.reserve(num_producers);
    for (int i = 0; i < num_producers; ++i) {
        producers.emplace_back([&]() {
            for (int j = 0; j < items_per_producer; ++j) {
                TestObject* allocated_object = nullptr;
                while ((allocated_object = allocator.allocate()) == nullptr) {
                    std::this_thread::yield();
                }
                allocated_object->id_ = j;
                const std::lock_guard<std::mutex> lock(queue_mutex);
                queue.push_back(allocated_object);
            }
        });
    }

    std::vector<std::thread> consumers;
    consumers.reserve(num_consumers);
    for (int i = 0; i < num_consumers; ++i) {
        consumers.emplace_back([&]() {
            bool should_exit = false;
            while (!should_exit) {
                TestObject* allocated_object = nullptr;
                {
                    const std::lock_guard<std::mutex> lock(queue_mutex);
                    if (!queue.empty()) {
                        allocated_object = queue.back();
                        queue.pop_back();
                    } else if (production_finished.load(std::memory_order_acquire)) {
                        should_exit = true;
                    }
                }
                if (allocated_object != nullptr) {
                    allocator.deallocate(allocated_object);
                    total_consumed++;
                } else if (!should_exit) {
                    std::this_thread::yield();
                }
            }
        });
    }

    for (auto& t : producers) {
        t.join();
    }
    production_finished = true;
    for (auto& t : consumers) {
        t.join();
    }

    EXPECT_EQ(total_consumed.load(), num_producers * items_per_producer);
    EXPECT_EQ(TestObject::destructor_count_.load(), total_consumed.load());
}

TEST_F(ExpandablePoolAllocatorTest, CacheLineContentionStress) {
    const int objects_per_pool = 1000;
    const int num_threads = 12;
    const int iterations = 5000;

    auto allocator = make_allocator("ContentionTest", objects_per_pool, 1, 1);

    std::vector<std::thread> threads;
    threads.reserve(num_threads);
    for (int i = 0; i < num_threads; ++i) {
        threads.emplace_back([&]() {
            for (int j = 0; j < iterations; ++j) {
                TestObject* allocated_object = allocator.allocate();
                if (allocated_object != nullptr) {
                    allocated_object->id_ = j;
                    allocator.deallocate(allocated_object);
                }
            }
        });
    }
    for (auto& t : threads) {
        t.join();
    }

    auto stats = allocator.get_pool_statistics();
    EXPECT_EQ(stats.number_of_allocated_objects_, 0);
}

TEST_F(ExpandablePoolAllocatorTest, PoolCorrectnessAndReuse) {
    const int objects_per_pool = 8;
    const int initial_pools = 1;
    const int expansion_threshold = 1;

    auto allocator = make_allocator("PoolCorrectness", objects_per_pool, initial_pools, expansion_threshold);

    std::vector<TestObject*> ptrs;
    ptrs.reserve(objects_per_pool);

    for (int i = 0; i < objects_per_pool; ++i) {
        TestObject* allocated_object = allocator.allocate();
        ASSERT_NE(allocated_object, nullptr);
        ptrs.push_back(allocated_object);
    }

    std::vector<TestObject*> shuffled = ptrs;
    std::shuffle(shuffled.begin(), shuffled.end(), std::default_random_engine(std::random_device()()));

    for (auto* allocated_object : shuffled) {
        allocator.deallocate(allocated_object);
    }

    std::vector<TestObject*> ptrs2;
    ptrs2.reserve(objects_per_pool);

    for (int i = 0; i < objects_per_pool; ++i) {
        TestObject* allocated_object = allocator.allocate();
        ASSERT_NE(allocated_object, nullptr);
        ptrs2.push_back(allocated_object);
    }

    // Sort both vectors before comparison
    std::sort(ptrs.begin(), ptrs.end());
    std::sort(ptrs2.begin(), ptrs2.end());
    EXPECT_EQ(ptrs, ptrs2);

    for (auto* allocated_object : ptrs2) {
        allocator.deallocate(allocated_object);
    }
}

TEST_F(ExpandablePoolAllocatorTest, DestructorReleasesAllObjects) {
    const int objects_per_pool = 16;
    const int initial_pools = 1;
    const int expansion_threshold = 1;

    {
        auto allocator = make_allocator("AllocatorDestruction", objects_per_pool, initial_pools, expansion_threshold);

        for (int i = 0; i < objects_per_pool; ++i) {
            TestObject* allocated_object = allocator.allocate();
            ASSERT_NE(allocated_object, nullptr);
        }

        EXPECT_EQ(TestObject::constructor_count_.load(), objects_per_pool);
        EXPECT_EQ(TestObject::destructor_count_.load(), 0);
    }

    EXPECT_EQ(TestObject::destructor_count_.load(), TestObject::constructor_count_.load());
}

TEST_F(ExpandablePoolAllocatorTest, DeterministicThunderingHerdOrdering) {
    const int objects_per_pool = 4;
    const int thread_count = 8;

    ExpandablePoolAllocator<int> allocator("DeterministicThunderingHerdOrdering", objects_per_pool, 1, 1, handler_for_pool_exhausted_,
                                           handler_for_invalid_free_, handler_for_huge_pages_error_, UseHugePagesFlag(UseHugePagesFlag::DoNotUseHugePages));

    std::vector<int*> results(thread_count, nullptr);
    std::atomic<bool> start_flag{false};
    std::atomic<int> ready_count{0};

    auto stats_before = allocator.get_behaviour_statistics();

    std::vector<std::thread> threads;
    threads.reserve(thread_count);
    for (int i = 0; i < thread_count; ++i) {
        threads.emplace_back([&, i]() {
            ready_count.fetch_add(1);
            while (!start_flag.load()) {
                std::this_thread::yield();
            }
            results[i] = allocator.allocate();
        });
    }

    while (ready_count.load() != thread_count) {
        std::this_thread::yield();
    }
    start_flag.store(true);
    for (auto& t : threads) {
        t.join();
    }

    auto stats_after = allocator.get_behaviour_statistics();

    // At least one expansion must have occurred (8 threads, 4-slot pool).
    EXPECT_GE(stats_after.expansion_events, stats_before.expansion_events + 1) << "at least one expansion must occur when demand exceeds pool capacity";

    // Every thread must have received a valid, unique pointer.
    for (int i = 0; i < thread_count; ++i) {
        ASSERT_NE(results[i], nullptr) << "thread " << i << " got nullptr";
    }
    for (int i = 0; i < thread_count; ++i) {
        for (int j = i + 1; j < thread_count; ++j) {
            EXPECT_NE(results[i], results[j]) << "threads " << i << " and " << j << " got duplicate pointers";
        }
    }

    for (int* p : results) {
        allocator.deallocate(p);
    }
}

TEST_F(ExpandablePoolAllocatorTest, NullptrDeallocateThrows) {
    auto allocator = make_allocator("NullptrTest", 10);
    EXPECT_THROW(allocator.deallocate(nullptr), PreconditionAssertion) << "deallocate(nullptr) must throw PreconditionAssertion";
    EXPECT_EQ(invalid_free_callback_count_.load(), 0) << "invalid_free callback must not fire for nullptr (exception fires first)";
}

TEST_F(ExpandablePoolAllocatorTest, LatencyStressTest) {
    const int num_threads = 80;
    const int objects_per_pool = 1000;
    const int iterations = 100;

    // 1. Setup: Start with 1 initial pool to observe the transition
    // from steady-state to chained-state.
    ExpandablePoolAllocator<TestObject> allocator("LatencyTest", objects_per_pool, 1, 10, handler_for_pool_exhausted_, handler_for_invalid_free_,
                                                  handler_for_huge_pages_error_, UseHugePagesFlag(UseHugePagesFlag::DoNotUseHugePages));

    LatencyRecorder alloc_recorder;
    LatencyRecorder dealloc_recorder;

    // 2. PRIMING / PRE-FILL: Saturated the first pool to 90% (900 objects).
    // This establishes the 'Hot Buckets' (20-40ns) in a single-threaded
    // environment to prevent map-insertion race conditions/core dumps.
    std::vector<TestObject*> sentinel_objects;
    sentinel_objects.reserve(900);

    for (int i = 0; i < 900; ++i) {
        auto start = std::chrono::high_resolution_clock::now();
        TestObject* allocated_object = allocator.allocate();
        auto end = std::chrono::high_resolution_clock::now();

        if (allocated_object != nullptr) {
            alloc_recorder.record(std::chrono::duration_cast<std::chrono::nanoseconds>(end - start).count());
            sentinel_objects.push_back(allocated_object);
        }
    }

    // 3. MULTI-THREADED STRESS: 80 threads fight for the remaining 100 slots
    // in Pool 1, then trickle into Pool 2 and 3.
    std::vector<std::thread> threads;
    threads.reserve(num_threads);
    for (int i = 0; i < num_threads; ++i) {
        threads.emplace_back([&]() {
            for (int j = 0; j < iterations; ++j) {
                // Measure Allocation
                auto start = std::chrono::high_resolution_clock::now();
                TestObject* allocated_object = allocator.allocate();
                auto end = std::chrono::high_resolution_clock::now();

                if (allocated_object != nullptr) {
                    alloc_recorder.record(std::chrono::duration_cast<std::chrono::nanoseconds>(end - start).count());

                    // Measure Deallocation
                    // Since deallocate() is O(N) searching from head_pool_,
                    // this will reveal the 'Search Tax' for chained pools.
                    start = std::chrono::high_resolution_clock::now();
                    allocator.deallocate(allocated_object);
                    end = std::chrono::high_resolution_clock::now();
                    dealloc_recorder.record(std::chrono::duration_cast<std::chrono::nanoseconds>(end - start).count());
                }
            }
        });
    }

    for (auto& t : threads) {
        t.join();
    }

    // 4. CLEANUP: Return the pre-fill sentinels to the pool
    for (auto* allocated_object : sentinel_objects) {
        allocator.deallocate(allocated_object);
    }

    // 5. OUTPUT: Space-delimited for Python/Gnuplot/Unix scanning.
    alloc_recorder.dump_space_delimited("ALLOCATION");
    dealloc_recorder.dump_space_delimited("DEALLOCATION");

    // Optional human-readable summary for console inspection
    alloc_recorder.dump_results("Allocation Summary");
}

TEST_F(ExpandablePoolAllocatorTest, AbaStressTest) {
#ifdef USING_VALGRIND
    const int iterations = 100;
    const int num_threads = 4;
#else
    const int iterations = 100'000;
    const int num_threads = 8;
#endif

    // Pool sized one larger than num_threads. Each thread holds at most one
    // slot at a time, so with num_threads threads up to num_threads slots can
    // be out simultaneously. The extra slot guarantees at least one slot
    // remains free and the fast path never returns nullptr, so expansion
    // never fires during the stress phase. Without the extra slot, the
    // transient "all threads simultaneously hold a slot" state would trigger
    // the slow path and ultimately expansion.
    const int pool_slots = num_threads + 1;
    const int initial_pools = 1;
    const int expansion_threshold_hint = 1;
    ExpandablePoolAllocator<TestObject> allocator("AbaStress", pool_slots, initial_pools, expansion_threshold_hint, handler_for_pool_exhausted_,
                                                  handler_for_invalid_free_, handler_for_huge_pages_error_,
                                                  UseHugePagesFlag(UseHugePagesFlag::DoNotUseHugePages));

    std::atomic<bool> stop{false};

    // Collect every address returned by allocate() during the stress phase.
    // We do this concurrently using a mutex-protected set so that valid_addresses
    // contains every slot that was ever legitimately allocated, including any
    // slots created by pool expansion. This avoids having to predict how many
    // slots will exist after the stress phase.
    std::set<TestObject*> valid_addresses;
    std::mutex valid_addresses_mutex;

    // Pre-touch every slot in the initial pool. Without this, the stress phase
    // can only reach `num_threads` slots simultaneously, leaving any remaining
    // slot at the front of the free list permanently untouched. That slot's
    // address would then appear in the drain phase as a "phantom" address not
    // present in valid_addresses, even though the allocator is behaving
    // correctly. Allocating every slot in one go (no intervening deallocations)
    // forces each slot to be popped from the free list and recorded.
    {
        std::vector<TestObject*> pre_touch;
        pre_touch.reserve(pool_slots);
        for (int i = 0; i < pool_slots; ++i) {
            TestObject* allocated_object = allocator.allocate();
            ASSERT_NE(allocated_object, nullptr) << "pre-touch: allocator returned nullptr at slot " << i;
            pre_touch.push_back(allocated_object);
            valid_addresses.insert(allocated_object);
        }
        for (auto* allocated_object : pre_touch) {
            allocator.deallocate(allocated_object);
        }
    }

    // Each thread repeatedly allocates and immediately deallocates.
    // We deliberately do NOT hold any lock -- this is the ABA window.
    // If the Treiber stack's ABA prevention is broken, two threads could
    // receive the same pointer simultaneously, which would show up as a
    // duplicate in valid_addresses or a corrupted slot count in the drain phase.
    std::vector<std::thread> threads;
    threads.reserve(num_threads);
    for (int thread_index = 0; thread_index < num_threads; ++thread_index) {
        threads.emplace_back([&]() {
            for (int iteration = 0; iteration < iterations && !stop.load(std::memory_order_relaxed); ++iteration) {
                TestObject* allocated_object = allocator.allocate();
                if (allocated_object == nullptr) {
                    continue;
                }
                // Record every address we legitimately receive.
                {
                    const std::lock_guard<std::mutex> lock(valid_addresses_mutex);
                    valid_addresses.insert(allocated_object);
                }
                allocator.deallocate(allocated_object);
            }
        });
    }

    for (auto& thread : threads) {
        thread.join();
    }

    // After all threads finish, drain the pool and verify structural integrity.
    // We use get_pool_statistics() to find the true total capacity across all
    // pools including any created by expansion during the stress phase.
    // We allocate exactly that many objects -- no more, no less -- so we never
    // trigger further expansion.
    auto pool_stats_before_drain = allocator.get_pool_statistics();
    const int total_capacity = pool_stats_before_drain.number_of_pools_ * pool_stats_before_drain.number_of_objects_per_pool_;

    std::vector<TestObject*> drained_objects;
    drained_objects.reserve(total_capacity);
    for (int slot_index = 0; slot_index < total_capacity; ++slot_index) {
        TestObject* allocated_object = allocator.allocate();
        if (allocated_object == nullptr) {
            ADD_FAILURE() << "free-list corruption: pool returned nullptr at slot " << slot_index << " of expected " << total_capacity;
            break;
        }
        drained_objects.push_back(allocated_object);
    }

    // Every drained address must have been seen during the stress phase.
    // An address that was never returned by allocate() during stress would
    // indicate the free list has grown a corrupt extra entry.
    std::unordered_set<TestObject*> seen_during_drain;
    for (auto* drained_object : drained_objects) {
        EXPECT_TRUE(seen_during_drain.insert(drained_object).second) << "free-list corruption: duplicate pointer " << drained_object << " after ABA stress";
        EXPECT_NE(valid_addresses.find(drained_object), valid_addresses.end()) << "free-list corruption: unknown pointer " << drained_object;
    }

    // All slots should be recoverable -- the number drained must equal the total
    // capacity across all pools, including any created by expansion during stress.
    // A smaller count means slots were lost; a larger count means slots were
    // duplicated in the free list -- both indicate Treiber stack corruption.
    EXPECT_EQ(static_cast<int>(drained_objects.size()), total_capacity)
        << "free-list corruption: expected " << total_capacity << " slots drained, got " << drained_objects.size();

    for (auto* drained_object : drained_objects) {
        allocator.deallocate(drained_object);
    }
}

/**
 * @brief Verifies that the double-free guard in deallocate() fires the
 * invalid_free callback and does not corrupt the free list.
 *
 * Deallocates the same pointer twice. The second call must trigger the
 * invalid_free callback exactly once via the atomic CAS on is_constructed.
 * After the double-free attempt the pool must remain fully usable -- all
 * slots must still be allocatable and unique.
 */
TEST_F(ExpandablePoolAllocatorTest, DoubleFreeDetection) {
    auto allocator = make_allocator("DoubleFreeTest", 4);

    TestObject* allocated_object = allocator.allocate();
    ASSERT_NE(allocated_object, nullptr);

    allocator.deallocate(allocated_object); // valid free
    EXPECT_EQ(invalid_free_callback_count_.load(), 0);

    allocator.deallocate(allocated_object); // double free -- is_constructed should catch it
    EXPECT_EQ(invalid_free_callback_count_.load(), 1);

    // Pool must remain fully usable after a double-free attempt.
    auto stats = allocator.get_pool_statistics();
    EXPECT_EQ(stats.number_of_allocated_objects_, 0);

    // All 4 slots must still be allocatable.
    std::vector<TestObject*> ptrs;
    for (int i = 0; i < 4; ++i) {
        auto* p = allocator.allocate();
        ASSERT_NE(p, nullptr) << "pool corrupt after double-free: slot " << i;
        ptrs.push_back(p);
    }
    expect_unique_non_null(ptrs, "DoubleFreeDetection post-check");

    for (auto* p : ptrs) {
        allocator.deallocate(p);
    }
}

/**
 * ConcurrentDoubleFreeStress.
 *
 * Many threads race to free the same set of objects. Only the first
 * deallocate() on each object is valid; subsequent ones must be caught by
 * the is_constructed guard and must not corrupt the free list.
 *
 * Final invariant: zero allocated objects remain after all threads exit.
 */
TEST_F(ExpandablePoolAllocatorTest, ConcurrentDoubleFreeStress) {
#ifdef USING_VALGRIND
    const int num_threads = 4;
    const int pool_size = 20;
#else
    const int num_threads = 16;
    const int pool_size = 64;
#endif

    ExpandablePoolAllocator<TestObject> allocator("ConcurrentDoubleFree", pool_size, 1, 1, handler_for_pool_exhausted_, handler_for_invalid_free_,
                                                  handler_for_huge_pages_error_, UseHugePagesFlag(UseHugePagesFlag::DoNotUseHugePages));

    // Allocate all slots up front.
    std::vector<TestObject*> ptrs;
    ptrs.reserve(pool_size);
    for (int i = 0; i < pool_size; ++i) {
        auto* p = allocator.allocate();
        ASSERT_NE(p, nullptr);
        ptrs.push_back(p);
    }

    std::atomic<bool> gate{false};
    std::vector<std::thread> threads;
    threads.reserve(num_threads);
    // Every thread tries to free every pointer.  Only the first deallocate()
    // per pointer is valid; the rest should be silently handled by the guard.
    for (int t = 0; t < num_threads; ++t) {
        threads.emplace_back([&]() {
            while (!gate.load(std::memory_order_acquire)) {
                std::this_thread::yield();
            }
            for (auto* p : ptrs) {
                allocator.deallocate(p);
            }
        });
    }

    gate.store(true, std::memory_order_release);
    for (auto& th : threads) {
        th.join();
    }

    auto stats = allocator.get_pool_statistics();
    EXPECT_EQ(stats.number_of_allocated_objects_, 0) << "pool has leaked objects after concurrent double-free stress";

    // Pool must still be fully usable.
    std::vector<TestObject*> recovered;
    for (int i = 0; i < pool_size; ++i) {
        auto* p = allocator.allocate();
        ASSERT_NE(p, nullptr) << "pool corrupt: slot " << i << " missing after stress";
        recovered.push_back(p);
    }
    expect_unique_non_null(recovered, "ConcurrentDoubleFreeStress");
    for (auto* p : recovered) {
        allocator.deallocate(p);
    }
}

/**
 * FrequentExpansionAndShrinkPattern.
 *
 * Exercises the scenario where current_pool_ptr_ points to a full later
 * pool while earlier pools have free slots. Verifies that the slow path
 * correctly finds the earlier pool and updates current_pool_ptr_, and that
 * no objects are lost across multiple expand/fill/empty cycles.
 */
TEST_F(ExpandablePoolAllocatorTest, FrequentExpansionAndShrinkPattern) {
    const int pool_size = 4;
    const int cycles = 8;

    auto allocator = make_allocator("ExpansionShrink", pool_size);

    std::vector<TestObject*> held;
    for (int cycle = 0; cycle < cycles; ++cycle) {
        // Fill until we need an expansion.
        for (int i = 0; i < pool_size; ++i) {
            auto* p = allocator.allocate();
            ASSERT_NE(p, nullptr) << "cycle " << cycle << " slot " << i;
            held.push_back(p);
        }
        // Free all (exercises slow path on next iteration when current_pool_ptr_
        // may point to a now-full later pool).
        for (auto* p : held) {
            allocator.deallocate(p);
        }
        held.clear();
    }

    auto stats = allocator.get_pool_statistics();
    EXPECT_EQ(stats.number_of_allocated_objects_, 0) << "memory leak after expansion/shrink cycles";
}

/**
 * StatisticsConsistency.
 *
 * Verifies the invariants documented in BehaviouralStatisticsStressTest
 * under lighter load so failures are reproducible on any machine.
 */
TEST_F(ExpandablePoolAllocatorTest, StatisticsConsistency) {
    const int pool_size = 32;
    const int num_threads = 8;
    const int iterations = 500;

    auto allocator = make_allocator("StatsConsistency", pool_size);

    std::vector<std::thread> threads;
    threads.reserve(num_threads);
    for (int i = 0; i < num_threads; ++i) {
        threads.emplace_back([&]() {
            for (int j = 0; j < iterations; ++j) {
                TestObject* allocated_object = allocator.allocate();
                std::this_thread::yield();
                if (allocated_object != nullptr) {
                    allocator.deallocate(allocated_object);
                }
            }
        });
    }

    for (auto& t : threads) {
        t.join();
    }

    auto stats = allocator.get_behaviour_statistics();

    EXPECT_EQ(stats.fast_path_allocations + stats.slow_path_allocations, stats.total_allocations) << "fast + slow must equal total";

    ASSERT_GE(stats.per_pool_allocation_counts.counts.size(), 1U);

    uint64_t sum = 0;
    for (auto c : stats.per_pool_allocation_counts.counts) {
        sum += c;
    }
    EXPECT_LE(sum, stats.total_allocations) << "per-pool sum must not exceed total allocations";
    EXPECT_GT(sum, 0U);

    auto pool_stats = allocator.get_pool_statistics();
    EXPECT_EQ(pool_stats.number_of_allocated_objects_, 0) << "no objects should be outstanding after all threads join";
}

TEST_F(ExpandablePoolAllocatorTest, BehaviouralStatisticsStressTest) {
#ifdef USING_VALGRIND
    const int num_threads = 10; // 120 is too many for instrumented serial execution
    const int iterations = 100; // Reduced to allow completion in seconds, not hours
#else
    const int num_threads = 120; // Increased to raise contention
    const int iterations = 2000; // More cycles -> more slow-path
#endif
    const int objects_per_pool = 64; // Keep pool large enough to avoid expansion
    const int initial_pools = 1;
    const int expansion_threshold = 1;

    ExpandablePoolAllocator<TestObject> allocator("BehaviourStatsTest", objects_per_pool, initial_pools, expansion_threshold, handler_for_pool_exhausted_,
                                                  handler_for_invalid_free_, handler_for_huge_pages_error_,
                                                  UseHugePagesFlag(UseHugePagesFlag::DoNotUseHugePages));

    std::vector<std::thread> threads;
    threads.reserve(num_threads);

    for (int i = 0; i < num_threads; ++i) {
        threads.emplace_back([&allocator]() {

        // Deterministic per-thread jitter (1--10 microseconds)
#ifndef USING_VALGRIND
            const auto tid_hash = std::hash<std::thread::id>{}(std::this_thread::get_id());
            const int jitter_us = 1 + static_cast<int>(tid_hash % 10);
#endif
            for (int j = 0; j < iterations; ++j) {
                TestObject* allocated_object = allocator.allocate();

                // Increase contention without forcing expansion
#ifdef USING_VALGRIND
                std::this_thread::yield();
#else
                std::this_thread::sleep_for(std::chrono::microseconds(jitter_us));
#endif
                if (allocated_object != nullptr) {
                    allocator.deallocate(allocated_object);
                }
            }
        });
    }

    for (auto& t : threads) {
        t.join();
    }

    auto stats = allocator.get_behaviour_statistics();

    // --- Correctness invariants (V2-accurate) ---

    ASSERT_EQ(stats.fast_path_allocations + stats.slow_path_allocations, stats.total_allocations) << "fast + slow must equal total allocations";

    ASSERT_GE(stats.per_pool_allocation_counts.counts.size(), 1U) << "allocator must have at least one pool";

    uint64_t sum_per_pool = 0;
    for (const uint64_t count : stats.per_pool_allocation_counts.counts) {
        sum_per_pool += count;
    }

    ASSERT_LE(sum_per_pool, stats.total_allocations) << "sum of per-pool counts must never exceed total allocations";

    ASSERT_GT(sum_per_pool, 0U) << "at least one pool must have been used";

    // --- Diagnostic output block (machine-parseable) ---

    std::cout << "# DATASET: BEHAVIOUR-STATS\n";
    std::cout << "total_allocations " << stats.total_allocations << "\n";
    std::cout << "fast_path_allocations " << stats.fast_path_allocations << "\n";
    std::cout << "slow_path_allocations " << stats.slow_path_allocations << "\n";
    std::cout << "expansion_events " << stats.expansion_events << "\n";
    std::cout << "failed_allocations " << stats.failed_allocations << "\n";
    std::cout << "pool_count " << stats.per_pool_allocation_counts.counts.size() << "\n";

    std::cout << "per_pool_counts";
    for (const uint64_t count : stats.per_pool_allocation_counts.counts) {
        std::cout << " " << count;
    }
    std::cout << "\n";

    std::cout << "# END-DATASET\n";
}

/**
 * ConcurrentInvalidFreeCallbackRace
 *
 * Demonstrates that handler_for_invalid_free_ can be invoked concurrently
 * by multiple threads before the callback_mutex_ fix is applied.
 *
 * The callback uses an atomic in-progress counter. If two threads are ever
 * inside the callback simultaneously, the peak concurrency counter will
 * exceed 1, proving the race exists.
 *
 * After the callback_mutex_ fix is applied, peak concurrency must always
 * be exactly 1 -- only one thread can be inside the callback at a time.
 *
 * The test exercises both invalid-free code paths:
 *   (a) pointer does not belong to any pool
 *   (b) double-free of a previously freed pointer (is_constructed == 0)
 */
TEST_F(ExpandablePoolAllocatorTest, ConcurrentInvalidFreeCallbackRace) {
#ifdef USING_VALGRIND
    const int num_threads = 4;
    const int iterations_per_thread = 200;
#else
    const int num_threads = 16;
    const int iterations_per_thread = 10'000;
#endif

    std::atomic<int> callback_in_progress{0};
    std::atomic<int> peak_concurrency{0};
    std::atomic<int> total_callback_invocations{0};

    // Replace the fixture callback with one that measures concurrency.
    const std::function<void(void*, void*)> concurrency_measuring_callback = [&](void*, void*) {
        const int concurrent = callback_in_progress.fetch_add(1, std::memory_order_acq_rel) + 1;

        // Record the highest concurrency we have ever seen.
        int observed_peak = peak_concurrency.load(std::memory_order_relaxed);
        while (concurrent > observed_peak) {
            if (peak_concurrency.compare_exchange_weak(observed_peak, concurrent, std::memory_order_relaxed)) {
                break;
            }
        }

        // Simulate a lightweight callback doing some work.
        std::this_thread::yield();

        total_callback_invocations.fetch_add(1, std::memory_order_relaxed);
        callback_in_progress.fetch_sub(1, std::memory_order_acq_rel);
    };

    const int pool_size = 8;
    const int initial_pools = 1;
    const int expansion_threshold_hint = 1;
    ExpandablePoolAllocator<TestObject> allocator("CallbackRaceTest", pool_size, initial_pools, expansion_threshold_hint, handler_for_pool_exhausted_,
                                                  concurrency_measuring_callback, // our measuring callback
                                                  handler_for_huge_pages_error_, UseHugePagesFlag(UseHugePagesFlag::DoNotUseHugePages));

    // Allocate one object that we will double-free from many threads,
    // and keep a stack object whose address is not in any pool.
    TestObject* valid_object = allocator.allocate();
    ASSERT_NE(valid_object, nullptr);
    allocator.deallocate(valid_object); // now is_constructed == 0, double-free bait

    TestObject stack_object; // not in the pool at all

    std::atomic<bool> start_gate{false};
    std::vector<std::thread> threads;
    threads.reserve(num_threads);
    for (int thread_index = 0; thread_index < num_threads; ++thread_index) {
        threads.emplace_back([&]() {
            while (!start_gate.load(std::memory_order_acquire)) {
                std::this_thread::yield();
            }

            for (int iteration = 0; iteration < iterations_per_thread; ++iteration) {
                // Alternate between the two invalid-free paths so both
                // code paths in deallocate() are hammered concurrently.
                if (iteration % 2 == 0) {
                    // Path (a): pointer not in any pool.
                    allocator.deallocate(&stack_object);
                } else {
                    // Path (b): double-free -- is_constructed is 0 after the
                    // initial valid deallocate above.
                    allocator.deallocate(valid_object);
                }
            }
        });
    }

    start_gate.store(true, std::memory_order_release);
    for (auto& thread : threads) {
        thread.join();
    }

    std::cout << "ConcurrentInvalidFreeCallbackRace:\n"
              << "  total callback invocations : " << total_callback_invocations.load() << "\n"
              << "  peak concurrent callbacks  : " << peak_concurrency.load() << "\n";

    // Before the fix: peak_concurrency will likely be > 1, proving the race.
    // After the fix:  peak_concurrency must be exactly 1.
    EXPECT_EQ(peak_concurrency.load(), 1) << "handler_for_invalid_free_ was invoked concurrently by " << peak_concurrency.load() << " threads simultaneously. "
                                          << "This demonstrates the race that callback_mutex_ is intended to prevent.";

    EXPECT_GT(total_callback_invocations.load(), 0) << "callback was never invoked -- test did not exercise the code path";
}

TEST_F(ExpandablePoolAllocatorTest, MisalignedPointerRejectedByContains) {
    // We need direct access to FixedSizeMemoryPool to test contains().
    // Create one directly rather than through ExpandablePoolAllocator.
    pubsub_itc_fw::FixedSizeMemoryPool<TestObject> pool(4, UseHugePagesFlag(UseHugePagesFlag::DoNotUseHugePages), [](void*, size_t) {});

    TestObject* valid_object = pool.allocate();
    ASSERT_NE(valid_object, nullptr);

    // A pointer one byte past a valid object -- within the pool's memory
    // region but not aligned to a slot boundary.
    auto* misaligned_ptr =
        reinterpret_cast<TestObject*>(reinterpret_cast<std::byte*>(valid_object) + 1); // NOLINT(cppcoreguidelines-pro-bounds-pointer-arithmetic)

    // Before fix: contains() returns true -- bounds check only.
    // After fix:  contains() returns false -- alignment check added.
    EXPECT_FALSE(pool.contains(misaligned_ptr)) << "contains() must reject a pointer that is within the pool's "
                                                << "memory region but not aligned to a slot boundary";

    // A valid pointer must still be accepted.
    EXPECT_TRUE(pool.contains(valid_object)) << "contains() must accept a valid slot pointer";

    pool.deallocate(valid_object);
}

TEST_F(ExpandablePoolAllocatorTest, AbaStressWithMidDrain) {
#ifdef USING_VALGRIND
    const int iterations = 200;
    const int num_threads = 4;
    const int num_mid_drains = 4;
#else
    const int iterations = 100'000;
    const int num_threads = 8;
    const int num_mid_drains = 16;
#endif

    const int pool_slots = num_threads;
    const int initial_pools = 1;
    const int expansion_threshold_hint = 1;

    ExpandablePoolAllocator<TestObject> allocator("AbaStressWithMidDrain", pool_slots, initial_pools, expansion_threshold_hint, handler_for_pool_exhausted_,
                                                  handler_for_invalid_free_, handler_for_huge_pages_error_,
                                                  UseHugePagesFlag(UseHugePagesFlag::DoNotUseHugePages));

    std::atomic<bool> start_gate{false};
    std::atomic<int> ready_count{0};

    // All addresses ever legitimately returned by allocate() during the stress phase.
    std::set<TestObject*> valid_addresses;
    std::mutex valid_addresses_mutex;

    // Worker threads: allocate/deallocate hammer.
    std::vector<std::thread> threads;
    threads.reserve(num_threads);
    for (int thread_index = 0; thread_index < num_threads; ++thread_index) {
        threads.emplace_back([&]() {
            ready_count.fetch_add(1, std::memory_order_relaxed);
            while (!start_gate.load(std::memory_order_acquire)) {
                std::this_thread::yield();
            }

            for (int iteration = 0; iteration < iterations; ++iteration) {
                TestObject* allocated_object = allocator.allocate();
                if (allocated_object == nullptr) {
                    continue;
                }

                {
                    const std::lock_guard<std::mutex> lock(valid_addresses_mutex);
                    valid_addresses.insert(allocated_object);
                }

                allocator.deallocate(allocated_object);

                if ((static_cast<unsigned>(iteration) & 0xFFU) == 0) {
                    std::this_thread::yield();
                }
            }
        });
    }

    // Start all workers together.
    while (ready_count.load(std::memory_order_acquire) != num_threads) {
        std::this_thread::yield();
    }
    start_gate.store(true, std::memory_order_release);

    // Mid-run partial drains: steal a subset of slots from the allocator,
    // verify structural invariants on that subset, then return them.
    for (int drain_round = 0; drain_round < num_mid_drains; ++drain_round) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));

        // Snapshot current capacity across all pools.
        auto stats = allocator.get_pool_statistics();
        const int total_capacity = stats.number_of_pools_ * stats.number_of_objects_per_pool_;

        const int max_drain = std::max(1, total_capacity / 2);
        std::vector<TestObject*> drained;
        drained.reserve(max_drain);

        for (int i = 0; i < max_drain; ++i) {
            TestObject* allocated_object = allocator.allocate();
            if (allocated_object == nullptr) {
                // Some slots are in use by workers; stop this mid-drain.
                break;
            }
            drained.push_back(allocated_object);
        }

        if (!drained.empty()) {
            // Structural check: no duplicates in the mid-drain slice.
            std::unordered_set<TestObject*> seen;
            for (auto* allocated_object : drained) {
                EXPECT_TRUE(seen.insert(allocated_object).second)
                    << "allocator free-list corruption: duplicate pointer " << allocated_object << " in mid-drain round " << drain_round;
                // NOTE: we deliberately do NOT require membership in valid_addresses
                // here, because mid-drain may be the first user of a slot from a
                // newly expanded pool under coverage/timing variations.
            }
        }

        for (auto* allocated_object : drained) {
            allocator.deallocate(allocated_object);
        }
    }

    for (auto& thread : threads) {
        thread.join();
    }

    // After all threads finish, drain the pool and verify structural integrity.
    auto pool_stats_before_drain = allocator.get_pool_statistics();
    const int total_capacity = pool_stats_before_drain.number_of_pools_ * pool_stats_before_drain.number_of_objects_per_pool_;

    std::vector<TestObject*> drained_objects;
    drained_objects.reserve(total_capacity);
    for (int slot_index = 0; slot_index < total_capacity; ++slot_index) {
        TestObject* allocated_object = allocator.allocate();
        if (allocated_object == nullptr) {
            ADD_FAILURE() << "free-list corruption: allocator returned nullptr at slot " << slot_index << " of expected " << total_capacity;
            break;
        }
        drained_objects.push_back(allocated_object);
    }

    // Every drained address must be unique. We no longer require that every
    // drained address appeared in valid_addresses, because under coverage/
    // timing variations a pool may expand late and some slots may only ever
    // be observed during this final drain.
    std::unordered_set<TestObject*> seen_during_drain;
    for (auto* drained_object : drained_objects) {
        EXPECT_TRUE(seen_during_drain.insert(drained_object).second)
            << "free-list corruption: duplicate pointer " << drained_object << " after ABA mid-drain stress";
    }

    // All slots should still be recoverable -- the number drained must equal the total capacity across all pools.
    EXPECT_EQ(static_cast<int>(drained_objects.size()), total_capacity)
        << "free-list corruption: expected " << total_capacity << " slots drained, got " << drained_objects.size();

    for (auto* drained_object : drained_objects) {
        allocator.deallocate(drained_object);
    }
}

TEST_F(ExpandablePoolAllocatorTest, CrossPoolAbaInterleaving) {
#ifdef USING_VALGRIND
    const int iterations = 200;
    const int num_threads = 4;
    const int num_mid_drains = 4;
#else
    const int iterations = 100'000;
    const int num_threads = 8;
    const int num_mid_drains = 12;
#endif

    // Small pool to force expansion quickly.
    const int objects_per_pool = 4;
    const int initial_pools = 1;
    const int threshold_hint = 1;

    ExpandablePoolAllocator<TestObject> allocator("CrossPoolAbaInterleaving", objects_per_pool, initial_pools, threshold_hint, handler_for_pool_exhausted_,
                                                  handler_for_invalid_free_, handler_for_huge_pages_error_,
                                                  UseHugePagesFlag(UseHugePagesFlag::DoNotUseHugePages));

    std::atomic<bool> start_gate{false};
    std::atomic<int> ready_count{0};

    // Worker threads: hammer allocate/deallocate, triggering expansions.
    std::vector<std::thread> threads;
    threads.reserve(num_threads);
    for (int t = 0; t < num_threads; ++t) {
        threads.emplace_back([&]() {
            ready_count.fetch_add(1, std::memory_order_relaxed);
            while (!start_gate.load(std::memory_order_acquire)) {
                std::this_thread::yield();
            }

            for (int i = 0; i < iterations; ++i) {
                TestObject* allocated_object = allocator.allocate();
                if (allocated_object == nullptr) {
                    continue;
                }

                allocator.deallocate(allocated_object);

                if ((static_cast<unsigned>(i) & 0xFFU) == 0) {
                    std::this_thread::yield();
                }
            }
        });
    }

    while (ready_count.load(std::memory_order_acquire) != num_threads) {
        std::this_thread::yield();
    }
    start_gate.store(true, std::memory_order_release);

    // Mid-run partial drains across all pools.
    for (int round = 0; round < num_mid_drains; ++round) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));

        auto stats = allocator.get_pool_statistics();
        const int total_capacity = stats.number_of_pools_ * stats.number_of_objects_per_pool_;

        const int max_drain = std::max(1, total_capacity / 2);
        std::vector<TestObject*> drained;
        drained.reserve(max_drain);

        for (int i = 0; i < max_drain; ++i) {
            TestObject* allocated_object = allocator.allocate();
            if (allocated_object == nullptr) {
                break;
            }
            drained.push_back(allocated_object);
        }

        // Structural checks on drained slice: no duplicates.
        std::unordered_set<TestObject*> seen;
        for (auto* allocated_object : drained) {
            EXPECT_TRUE(seen.insert(allocated_object).second)
                << "allocator free-list corruption: duplicate pointer " << allocated_object << " in mid-drain round " << round;
        }

        for (auto* allocated_object : drained) {
            allocator.deallocate(allocated_object);
        }
    }

    for (auto& th : threads) {
        th.join();
    }

    // Final drain: snapshot capacity once, then drain exactly that many slots
    // without triggering further expansion.
    auto stats = allocator.get_pool_statistics();
    const int total_capacity = stats.number_of_pools_ * stats.number_of_objects_per_pool_;

    std::vector<TestObject*> drained;
    drained.reserve(total_capacity);

    for (int i = 0; i < total_capacity; ++i) {
        TestObject* allocated_object = allocator.allocate();
        ASSERT_NE(allocated_object, nullptr) << "allocator free-list corruption: nullptr during final drain at index " << i << " of " << total_capacity;
        drained.push_back(allocated_object);
    }

    // Do NOT call allocator.allocate() again here: that would legitimately
    // trigger expansion and invalidate the notion of "total_capacity".

    // All drained pointers must be unique. This is the meaningful ABA
    // corruption detector: a duplicate pointer in the final drain is the
    // true signature of free-list corruption.
    //
    // Note: we do not check that every drained pointer was seen during the
    // stress phase. The pool may expand late -- during mid-drain rounds after
    // worker threads have wound down -- so some slots may never have been
    // allocated by any caller before the final drain. Wild pointers are already
    // guarded against by the canary and contains() checks in
    // ExpandablePoolAllocator::deallocate().
    std::unordered_set<TestObject*> final_seen;
    for (auto* allocated_object : drained) {
        EXPECT_TRUE(final_seen.insert(allocated_object).second) << "allocator free-list corruption: duplicate pointer in final drain";
    }

    for (auto* allocated_object : drained) {
        allocator.deallocate(allocated_object);
    }
}

TEST_F(ExpandablePoolAllocatorTest, ConcurrentInvalidFreeDuringExpansion) {
#ifdef USING_VALGRIND
    const int iterations = 200;
    const int num_threads = 4;
#else
    const int iterations = 50'000;
    const int num_threads = 8;
#endif

    const int objects_per_pool = 4; // small to force expansion
    const int initial_pools = 1;
    const int threshold_hint = 1;

    std::atomic<int> invalid_free_count{0};

    // Wrap the existing invalid-free handler so we can count invocations.
    std::function<void(void*, void*)> counting_invalid_free_handler = // NOLINT(misc-const-correctness)
        [&](void* allocator_ptr, void* ptr) {
            invalid_free_count.fetch_add(1, std::memory_order_relaxed);
            if (handler_for_invalid_free_) {
                handler_for_invalid_free_(allocator_ptr, ptr);
            }
        };

    ExpandablePoolAllocator<TestObject> allocator("ConcurrentInvalidFreeDuringExpansion", objects_per_pool, initial_pools, threshold_hint,
                                                  handler_for_pool_exhausted_, counting_invalid_free_handler, handler_for_huge_pages_error_,
                                                  UseHugePagesFlag(UseHugePagesFlag::DoNotUseHugePages));

    std::atomic<bool> start_gate{false};
    std::atomic<int> ready_count{0};

    // Worker threads: hammer allocate/deallocate, triggering expansions and occasional invalid frees.
    std::vector<std::thread> threads;
    threads.reserve(num_threads);

    for (int t = 0; t < num_threads; ++t) {
        threads.emplace_back([&]() {
            ready_count.fetch_add(1, std::memory_order_relaxed);
            while (!start_gate.load(std::memory_order_acquire)) {
                std::this_thread::yield();
            }

            for (int i = 0; i < iterations; ++i) {
                TestObject* allocated_object = allocator.allocate();
                if (allocated_object != nullptr) {
                    allocator.deallocate(allocated_object);
                }

                // Occasionally attempt an invalid free with a stack object.
                if ((i % 1024) == 0) {
                    TestObject bogus;
                    allocator.deallocate(&bogus); // must trigger invalid-free
                }

                if ((static_cast<unsigned>(i) & 0xFFU) == 0) {
                    std::this_thread::yield();
                }
            }
        });
    }

    while (ready_count.load(std::memory_order_acquire) != num_threads) {
        std::this_thread::yield();
    }
    start_gate.store(true, std::memory_order_release);

    for (auto& th : threads) {
        th.join();
    }

    // After stress, allocator must still be structurally sound.
    auto stats = allocator.get_pool_statistics();
    const int total_capacity = stats.number_of_pools_ * stats.number_of_objects_per_pool_;

    std::vector<TestObject*> drained;
    drained.reserve(total_capacity);

    for (int i = 0; i < total_capacity; ++i) {
        TestObject* allocated_object = allocator.allocate();
        ASSERT_NE(allocated_object, nullptr) << "allocator corruption after invalid-free stress";
        drained.push_back(allocated_object);
    }

    // Must have detected at least some invalid frees.
    EXPECT_GT(invalid_free_count.load(std::memory_order_relaxed), 0) << "invalid-free handler was never invoked";

    // All drained pointers must be unique.
    std::unordered_set<TestObject*> seen;
    for (auto* allocated_object : drained) {
        EXPECT_TRUE(seen.insert(allocated_object).second) << "duplicate pointer detected after invalid-free stress";
    }

    for (auto* allocated_object : drained) {
        allocator.deallocate(allocated_object);
    }
}

TEST_F(ExpandablePoolAllocatorTest, StalePointerInvalidFree) {
    const int objects_per_pool = 4;
    const int initial_pools = 1;
    const int threshold_hint = 1;

    std::atomic<int> invalid_free_count{0};

    // Wrap the existing invalid-free handler so we can count invocations.
    std::function<void(void*, void*)> counting_invalid_free_handler = // NOLINT(misc-const-correctness)
        [&](void* allocator_ptr, void* ptr) {
            invalid_free_count.fetch_add(1, std::memory_order_relaxed);
            if (handler_for_invalid_free_) {
                handler_for_invalid_free_(allocator_ptr, ptr);
            }
        };

    ExpandablePoolAllocator<TestObject> allocator("StalePointerInvalidFree", objects_per_pool, initial_pools, threshold_hint, handler_for_pool_exhausted_,
                                                  counting_invalid_free_handler, handler_for_huge_pages_error_,
                                                  UseHugePagesFlag(UseHugePagesFlag::DoNotUseHugePages));

    // Step 1: allocate and free once.
    TestObject* first = allocator.allocate();
    ASSERT_NE(first, nullptr);
    allocator.deallocate(first);

    // Step 2: reallocate; with LIFO free-list this should be the same slot.
    TestObject* second = allocator.allocate();
    ASSERT_NE(second, nullptr);
    EXPECT_EQ(first, second) << "expected immediate reuse of freed slot";

    // Step 3: stale-pointer free: use the old pointer again.
    allocator.deallocate(first); // stale / double free, must be reported

    // Step 4: now free the "current" owner pointer.
    allocator.deallocate(second);

    // We must have seen exactly one invalid-free.
    EXPECT_EQ(invalid_free_count.load(std::memory_order_relaxed), 1) << "stale-pointer invalid free was not detected exactly once";

    // Final structural sanity: allocator still consistent.
    auto stats = allocator.get_pool_statistics();
    const int total_capacity = stats.number_of_pools_ * stats.number_of_objects_per_pool_;

    std::vector<TestObject*> drained;
    drained.reserve(total_capacity);

    for (int i = 0; i < total_capacity; ++i) {
        TestObject* allocated_object = allocator.allocate();
        ASSERT_NE(allocated_object, nullptr) << "allocator corruption after stale-pointer invalid-free test";
        drained.push_back(allocated_object);
    }

    std::unordered_set<TestObject*> seen;
    for (auto* allocated_object : drained) {
        EXPECT_TRUE(seen.insert(allocated_object).second) << "duplicate pointer detected after stale-pointer invalid-free test";
    }

    for (auto* allocated_object : drained) {
        allocator.deallocate(allocated_object);
    }
}

TEST_F(ExpandablePoolAllocatorTest, InvalidFreeDuringMidDrain) {
#ifdef USING_VALGRIND
    const int iterations = 200;
    const int num_threads = 4;
    const int num_mid_drains = 4;
#else
    const int iterations = 80'000;
    const int num_threads = 8;
    const int num_mid_drains = 12;
#endif

    const int objects_per_pool = 4; // small to force expansion
    const int initial_pools = 1;
    const int threshold_hint = 1;

    std::atomic<int> invalid_free_count{0};

    // Wrap the existing invalid-free handler so we can count invocations.
    std::function<void(void*, void*)> counting_invalid_free_handler = // NOLINT(misc-const-correctness)
        [&](void* allocator_ptr, void* ptr) {
            invalid_free_count.fetch_add(1, std::memory_order_relaxed);
            if (handler_for_invalid_free_) {
                handler_for_invalid_free_(allocator_ptr, ptr);
            }
        };

    ExpandablePoolAllocator<TestObject> allocator("InvalidFreeDuringMidDrain", objects_per_pool, initial_pools, threshold_hint, handler_for_pool_exhausted_,
                                                  counting_invalid_free_handler, handler_for_huge_pages_error_,
                                                  UseHugePagesFlag(UseHugePagesFlag::DoNotUseHugePages));

    std::atomic<bool> start_gate{false};
    std::atomic<int> ready_count{0};

    // Worker threads: hammer allocate/deallocate and occasionally perform invalid frees.
    std::vector<std::thread> threads;
    threads.reserve(num_threads);

    for (int t = 0; t < num_threads; ++t) {
        threads.emplace_back([&]() {
            ready_count.fetch_add(1, std::memory_order_relaxed);
            while (!start_gate.load(std::memory_order_acquire)) {
                std::this_thread::yield();
            }

            for (int i = 0; i < iterations; ++i) {
                TestObject* allocated_object = allocator.allocate();
                if (allocated_object != nullptr) {
                    allocator.deallocate(allocated_object);
                }

                // Occasionally attempt an invalid free with a stack object.
                if ((i % 2048) == 0) {
                    TestObject bogus;
                    allocator.deallocate(&bogus); // must trigger invalid-free
                }

                if ((static_cast<unsigned>(i) & 0xFFU) == 0) {
                    std::this_thread::yield();
                }
            }
        });
    }

    while (ready_count.load(std::memory_order_acquire) != num_threads) {
        std::this_thread::yield();
    }
    start_gate.store(true, std::memory_order_release);

    // Mid-run partial drains: steal a subset of slots while workers are active.
    for (int round = 0; round < num_mid_drains; ++round) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));

        auto stats = allocator.get_pool_statistics();
        const int total_capacity = stats.number_of_pools_ * stats.number_of_objects_per_pool_;

        const int max_drain = std::max(1, total_capacity / 3);
        std::vector<TestObject*> drained;
        drained.reserve(max_drain);

        for (int i = 0; i < max_drain; ++i) {
            TestObject* allocated_object = allocator.allocate();
            if (allocated_object == nullptr) {
                break;
            }
            drained.push_back(allocated_object);
        }

        // Structural check: no duplicates in the mid-drain slice.
        std::unordered_set<TestObject*> seen;
        for (auto* allocated_object : drained) {
            EXPECT_TRUE(seen.insert(allocated_object).second)
                << "allocator free-list corruption: duplicate pointer " << allocated_object << " in mid-drain round " << round;
        }

        // Return drained objects.
        for (auto* allocated_object : drained) {
            allocator.deallocate(allocated_object);
        }
    }

    for (auto& th : threads) {
        th.join();
    }

    // After all stress, allocator must still be structurally sound.
    auto stats = allocator.get_pool_statistics();
    const int total_capacity = stats.number_of_pools_ * stats.number_of_objects_per_pool_;

    std::vector<TestObject*> drained;
    drained.reserve(total_capacity);

    for (int i = 0; i < total_capacity; ++i) {
        TestObject* allocated_object = allocator.allocate();
        ASSERT_NE(allocated_object, nullptr) << "allocator corruption after invalid-free mid-drain stress";
        drained.push_back(allocated_object);
    }

    // Must have detected at least some invalid frees.
    EXPECT_GT(invalid_free_count.load(std::memory_order_relaxed), 0) << "invalid-free handler was never invoked during mid-drain stress";

    // All drained pointers must be unique.
    std::unordered_set<TestObject*> seen;
    for (auto* allocated_object : drained) {
        EXPECT_TRUE(seen.insert(allocated_object).second) << "duplicate pointer detected after invalid-free mid-drain stress";
    }

    for (auto* allocated_object : drained) {
        allocator.deallocate(allocated_object);
    }
}

TEST_F(ExpandablePoolAllocatorTest, CrossAllocatorInvalidFree) {
    const int objects_per_pool = 4;
    const int initial_pools = 1;
    const int threshold_hint = 1;

    std::atomic<int> invalid_free_count{0};

    // Wrap the existing invalid-free handler so we can count invocations for allocator B.
    std::function<void(void*, void*)> counting_invalid_free_handler = // NOLINT(misc-const-correctness)
        [&](void* allocator_ptr, void* ptr) {
            invalid_free_count.fetch_add(1, std::memory_order_relaxed);
            if (handler_for_invalid_free_) {
                handler_for_invalid_free_(allocator_ptr, ptr);
            }
        };

    // Allocator A: normal handlers.
    ExpandablePoolAllocator<TestObject> allocator_a("CrossAllocatorInvalidFree_A", objects_per_pool, initial_pools, threshold_hint, handler_for_pool_exhausted_,
                                                    handler_for_invalid_free_, handler_for_huge_pages_error_,
                                                    UseHugePagesFlag(UseHugePagesFlag::DoNotUseHugePages));

    // Allocator B: counts invalid frees.
    ExpandablePoolAllocator<TestObject> allocator_b("CrossAllocatorInvalidFree_B", objects_per_pool, initial_pools, threshold_hint, handler_for_pool_exhausted_,
                                                    counting_invalid_free_handler, handler_for_huge_pages_error_,
                                                    UseHugePagesFlag(UseHugePagesFlag::DoNotUseHugePages));

    // Allocate from allocator A.
    TestObject* from_a = allocator_a.allocate();
    ASSERT_NE(from_a, nullptr);

    // Illegally free into allocator B: must be detected as invalid.
    allocator_b.deallocate(from_a);

    EXPECT_GT(invalid_free_count.load(std::memory_order_relaxed), 0) << "cross-allocator invalid free was not detected";

    // Structural sanity: allocator A still consistent.
    {
        auto stats_a = allocator_a.get_pool_statistics();
        const int total_capacity_a = stats_a.number_of_pools_ * stats_a.number_of_objects_per_pool_;

        std::vector<TestObject*> drained_a;
        drained_a.reserve(total_capacity_a);

        for (int i = 0; i < total_capacity_a; ++i) {
            TestObject* allocated_object = allocator_a.allocate();
            ASSERT_NE(allocated_object, nullptr) << "allocator A corruption after cross-allocator invalid-free test";
            drained_a.push_back(allocated_object);
        }

        std::unordered_set<TestObject*> seen_a;
        for (auto* allocated_object : drained_a) {
            EXPECT_TRUE(seen_a.insert(allocated_object).second) << "allocator A duplicate pointer after cross-allocator invalid-free test";
        }

        for (auto* allocated_object : drained_a) {
            allocator_a.deallocate(allocated_object);
        }
    }

    // Structural sanity: allocator B still consistent.
    {
        auto stats_b = allocator_b.get_pool_statistics();
        const int total_capacity_b = stats_b.number_of_pools_ * stats_b.number_of_objects_per_pool_;

        std::vector<TestObject*> drained_b;
        drained_b.reserve(total_capacity_b);

        for (int i = 0; i < total_capacity_b; ++i) {
            TestObject* allocated_object = allocator_b.allocate();
            ASSERT_NE(allocated_object, nullptr) << "allocator B corruption after cross-allocator invalid-free test";
            drained_b.push_back(allocated_object);
        }

        std::unordered_set<TestObject*> seen_b;
        for (auto* allocated_object : drained_b) {
            EXPECT_TRUE(seen_b.insert(allocated_object).second) << "allocator B duplicate pointer after cross-allocator invalid-free test";
        }

        for (auto* allocated_object : drained_b) {
            allocator_b.deallocate(allocated_object);
        }
    }
}

TEST_F(ExpandablePoolAllocatorTest, ConcurrentExpansionFreeListIntegrity) {
    const int objects_per_pool = 4;
    const int initial_pools = 1;
    const int expansion_threshold_hint = 1;

    const int num_threads = 8;
    const int allocations_per_thread = 4; // each thread holds 4

    ExpandablePoolAllocator<TestObject> allocator("ConcurrentExpansionFreeListIntegrity", objects_per_pool, initial_pools, expansion_threshold_hint,
                                                  handler_for_pool_exhausted_, handler_for_invalid_free_, handler_for_huge_pages_error_,
                                                  UseHugePagesFlag(UseHugePagesFlag::DoNotUseHugePages));

    std::atomic<bool> start_gate{false};
    std::atomic<int> ready_count{0};

    // Each thread will hold its allocations until the end.
    std::vector<std::vector<TestObject*>> per_thread_ptrs(num_threads);

    std::vector<std::thread> threads;
    threads.reserve(num_threads);

    for (int t = 0; t < num_threads; ++t) {
        threads.emplace_back([&, t]() {
            ready_count.fetch_add(1, std::memory_order_relaxed);
            while (!start_gate.load(std::memory_order_acquire)) {
                std::this_thread::yield();
            }

            auto& local = per_thread_ptrs[t];
            local.reserve(allocations_per_thread);

            for (int i = 0; i < allocations_per_thread; ++i) {
                TestObject* allocated_object = allocator.allocate();
                ASSERT_NE(allocated_object, nullptr) << "allocator returned nullptr in thread " << t << " at allocation " << i;
                local.push_back(allocated_object);
            }

            // Intentionally do NOT deallocate here; we want all slots held
            // concurrently to force multi-pool expansion.
        });
    }

    while (ready_count.load(std::memory_order_acquire) != num_threads) {
        std::this_thread::yield();
    }
    start_gate.store(true, std::memory_order_release);

    for (auto& th : threads) {
        th.join();
    }

    auto stats = allocator.get_pool_statistics();
    EXPECT_GT(stats.number_of_pools_, 1) << "no expansion occurred during deterministic concurrent hold; " << "test did not exercise multi-pool free-list";

    // Now verify free-list integrity by draining and checking uniqueness.
    std::vector<TestObject*> all_ptrs;
    for (auto& v : per_thread_ptrs) {
        all_ptrs.insert(all_ptrs.end(), v.begin(), v.end());
    }
    expect_unique_non_null(all_ptrs, "ConcurrentExpansionFreeListIntegrity");

    for (auto* p : all_ptrs) {
        allocator.deallocate(p);
    }

    auto stats_after = allocator.get_pool_statistics();
    EXPECT_EQ(stats_after.number_of_allocated_objects_, 0);
}

TEST_F(ExpandablePoolAllocatorTest, MixedChaosInvalidFreeStress) {
#ifdef USING_VALGRIND
    const int iterations = 500;
    const int num_threads = 4;
#else
    // There is a balancing act to do here. The larger the number of iterations,
    // the better the test at shaking out potential issues, but the longer it takes
    // to run. 20'000 takes nearly 3 minutes, so we had to reduce it.
    // 10'000 takes around 40s, still far too long.
    // 7'000 takes around 20s, still long but let's put up with that for now.
    const int iterations = 7000;
    const int num_threads = 8;
#endif

    const int objects_per_pool = 8;
    const int initial_pools = 1;
    const int threshold_hint = 1;

    // Two allocators sharing the same test-level callbacks.
    auto allocator_a = make_allocator("MixedChaos_A", objects_per_pool, initial_pools, threshold_hint);
    auto allocator_b = make_allocator("MixedChaos_B", objects_per_pool, initial_pools, threshold_hint);

    std::atomic<bool> start_gate{false};
    std::atomic<int> ready_count{0};

    std::vector<std::thread> threads;
    threads.reserve(num_threads);

    for (int t = 0; t < num_threads; ++t) {
        threads.emplace_back([&, t]() {
            ready_count.fetch_add(1, std::memory_order_relaxed);
            while (!start_gate.load(std::memory_order_acquire)) {
                std::this_thread::yield();
            }

            std::mt19937 rng(static_cast<unsigned>(t + 1));
            std::uniform_int_distribution<int> op_dist(0, 3);

            std::vector<TestObject*> owned_a;
            std::vector<TestObject*> owned_b;
            owned_a.reserve(64);
            owned_b.reserve(64);

            for (int i = 0; i < iterations; ++i) {
                const int op = op_dist(rng);
                if (op == 0) {
                    // allocate from A
                    TestObject* allocated_object = allocator_a.allocate();
                    if (allocated_object != nullptr) {
                        owned_a.push_back(allocated_object);
                    }

                } else if (op == 1) {
                    // allocate from B
                    TestObject* allocated_object = allocator_b.allocate();
                    if (allocated_object != nullptr) {
                        owned_b.push_back(allocated_object);
                    }

                } else if (op == 2) {
                    // valid deallocate from A or B if available
                    if (!owned_a.empty()) {
                        TestObject* allocated_object = owned_a.back();
                        owned_a.pop_back();
                        allocator_a.deallocate(allocated_object);
                    } else if (!owned_b.empty()) {
                        TestObject* allocated_object = owned_b.back();
                        owned_b.pop_back();
                        allocator_b.deallocate(allocated_object);
                    }

                } else if (op == 3) {
                    // invalid frees: stack object and cross-allocator free

                    // Stack object -> invalid free into A
                    TestObject bogus;
                    allocator_a.deallocate(&bogus);

                    // Cross-allocator free: take from A, free into B
                    if (!owned_a.empty()) {
                        TestObject* allocated_object = owned_a.back();
                        owned_a.pop_back();
                        allocator_b.deallocate(allocated_object); // must be detected as invalid
                    }
                }

                if ((static_cast<unsigned>(i) & 0xFFU) == 0) {
                    std::this_thread::yield();
                }
            }
            // Clean up any remaining valid ownership.
            for (auto* allocated_object : owned_a) {
                allocator_a.deallocate(allocated_object);
            }
            for (auto* allocated_object : owned_b) {
                allocator_b.deallocate(allocated_object);
            }
        });
    }

    while (ready_count.load(std::memory_order_acquire) != num_threads) {
        std::this_thread::yield();
    }
    start_gate.store(true, std::memory_order_release);

    for (auto& th : threads) {
        th.join();
    }

    // We must have seen some invalid frees (stack + cross-allocator).
    EXPECT_GT(invalid_free_callback_count_.load(), 0) << "mixed chaos stress did not trigger any invalid-free callbacks";

    // Structural sanity for allocator A.
    {
        auto stats = allocator_a.get_pool_statistics();
        const int total_capacity = stats.number_of_pools_ * stats.number_of_objects_per_pool_;

        std::vector<TestObject*> drained;
        drained.reserve(total_capacity);
        for (int i = 0; i < total_capacity; ++i) {
            TestObject* allocated_object = allocator_a.allocate();
            ASSERT_NE(allocated_object, nullptr) << "allocator A corruption after mixed chaos stress at index " << i << " of " << total_capacity;
            drained.push_back(allocated_object);
        }
        expect_unique_non_null(drained, "allocator A mixed chaos drain");
        for (auto* allocated_object : drained) {
            allocator_a.deallocate(allocated_object);
        }
    }

    // Structural sanity for allocator B.
    {
        auto stats = allocator_b.get_pool_statistics();
        const int total_capacity = stats.number_of_pools_ * stats.number_of_objects_per_pool_;

        std::vector<TestObject*> drained;
        drained.reserve(total_capacity);
        for (int i = 0; i < total_capacity; ++i) {
            TestObject* allocated_object = allocator_b.allocate();
            ASSERT_NE(allocated_object, nullptr) << "allocator B corruption after mixed chaos stress at index " << i << " of " << total_capacity;
            drained.push_back(allocated_object);
        }
        expect_unique_non_null(drained, "allocator B mixed chaos drain");
        for (auto* allocated_object : drained) {
            allocator_b.deallocate(allocated_object);
        }
    }
}

TEST_F(ExpandablePoolAllocatorTest, OobScribbleBeforeObjectFragilityProbe) {
#ifdef USING_VALGRIND
    GTEST_SKIP() << "Intentional out-of-bounds scribble; disabled under Valgrind.";
#endif

#if defined(__has_feature)
#if __has_feature(address_sanitizer)
    GTEST_SKIP() << "Intentional out-of-bounds scribble; disabled under ASan.";
#endif
#endif

    const int objects_per_pool = 16;
    const int initial_pools = 1;
    const int expansion_threshold = 1;

    auto allocator = make_allocator("OobScribbleBeforeObjectFragilityProbe", objects_per_pool, initial_pools, expansion_threshold);

    // Step 1: allocate a single object.
    TestObject* allocated_object = allocator.allocate();
    ASSERT_NE(allocated_object, nullptr) << "allocator failed initial allocation";

    // Step 2: scribble a few bytes *before* the returned pointer.
    // This simulates the production bug pattern: user writes slightly before
    // the object, into whatever header/metadata the allocator might keep there.
    auto* raw = reinterpret_cast<std::byte*>(allocated_object);
    constexpr int bytes_before = 8;
    for (int i = 1; i <= bytes_before; ++i) {
        raw[-i] = std::byte{0x5A}; // NOLINT(cppcoreguidelines-pro-bounds-pointer-arithmetic) UB by design: fragility probe
    }

    // Step 3: try to keep using the allocator.
    // If the allocator stores critical metadata immediately before the object,
    // this is where things will blow up (either now or on subsequent allocs).
    allocator.deallocate(allocated_object);

    // Allocate a full pool and then drain it to check structural integrity.
    std::vector<TestObject*> ptrs;
    ptrs.reserve(objects_per_pool);
    for (int i = 0; i < objects_per_pool; ++i) {
        TestObject* p = allocator.allocate();
        ASSERT_NE(p, nullptr) << "allocator corruption after OOB scribble at index " << i;
        ptrs.push_back(p);
    }

    expect_unique_non_null(ptrs, "OobScribbleBeforeObjectFragilityProbe drain");

    for (auto* p : ptrs) {
        allocator.deallocate(p);
    }
}

// Canary corruption tests
//
// These tests verify the behaviour of the allocator when a T object writes
// before its own start address, corrupting the canary that sits between
// is_constructed and the object storage in each Slot<T>.
//
// All three tests are skipped under ASAN and Valgrind because the
// deliberate out-of-bounds write is what those tools are designed to catch --
// they would abort the process before the canary logic even runs.

TEST_F(ExpandablePoolAllocatorTest, CanaryCorruptionDeallocateCallsHandler) {
#ifdef USING_VALGRIND
    GTEST_SKIP() << "Intentional out-of-bounds scribble; disabled under Valgrind/TSan.";
#endif
#if defined(__has_feature)
#if __has_feature(address_sanitizer)
    GTEST_SKIP() << "Intentional out-of-bounds scribble; disabled under ASan.";
#endif
#endif

    auto allocator = make_allocator("CanaryCorruptionDeallocateCallsHandler", 16);

    TestObject* allocated_object = allocator.allocate();
    ASSERT_NE(allocated_object, nullptr);

    // Corrupt the canary by writing one byte immediately before the object.
    // The canary occupies the 8 bytes before the object in the Slot layout:
    //   [ is_constructed | canary | storage ]
    // A one-byte underrun lands in the canary, not in is_constructed.
    *reinterpret_cast<std::byte*>(allocated_object) = std::byte{0xAB};    // NOLINT -- intentional OOB
    reinterpret_cast<std::byte*>(allocated_object)[-1] = std::byte{0xAB}; // NOLINT -- intentional OOB

    allocator.deallocate(allocated_object);

    EXPECT_EQ(invalid_free_callback_count_.load(), 1);
}

TEST_F(ExpandablePoolAllocatorTest, CanaryCorruptionDeallocateDoesNotDestruct) {
#ifdef USING_VALGRIND
    GTEST_SKIP() << "Intentional out-of-bounds scribble; disabled under Valgrind/TSan.";
#endif
#if defined(__has_feature)
#if __has_feature(address_sanitizer)
    GTEST_SKIP() << "Intentional out-of-bounds scribble; disabled under ASan.";
#endif
#endif

    auto allocator = make_allocator("CanaryCorruptionDeallocateDoesNotDestruct", 16);

    TestObject* allocated_object = allocator.allocate();
    ASSERT_NE(allocated_object, nullptr);
    EXPECT_EQ(TestObject::constructor_count_.load(), 1);

    reinterpret_cast<std::byte*>(allocated_object)[-1] = std::byte{0xAB}; // NOLINT -- intentional OOB

    allocator.deallocate(allocated_object);

    // ~TestObject must not have been called -- doing so on a potentially
    // corrupt object risks a secondary crash that would obscure the real failure.
    EXPECT_EQ(TestObject::destructor_count_.load(), 0);
}

TEST_F(ExpandablePoolAllocatorTest, CanaryCorruptionDestructorCallsHandlerAndSkipsDestructor) {
#ifdef USING_VALGRIND
    GTEST_SKIP() << "Intentional out-of-bounds scribble; disabled under Valgrind/TSan.";
#endif
#if defined(__has_feature)
#if __has_feature(address_sanitizer)
    GTEST_SKIP() << "Intentional out-of-bounds scribble; disabled under ASan.";
#endif
#endif

    {
        auto allocator = make_allocator("CanaryCorruptionDestructorCallsHandlerAndSkipsDestructor", 16);

        TestObject* intact_object = allocator.allocate();
        TestObject* corrupted_object = allocator.allocate();
        ASSERT_NE(intact_object, nullptr);
        ASSERT_NE(corrupted_object, nullptr);
        EXPECT_EQ(TestObject::constructor_count_.load(), 2);

        // Corrupt the canary on one object and leave both unreturned --
        // they become caller-leaked objects discovered by the allocator destructor.
        reinterpret_cast<std::byte*>(corrupted_object)[-1] = std::byte{0xAB}; // NOLINT -- intentional OOB

        // allocator goes out of scope here, triggering ~ExpandablePoolAllocator()
    }

    // The handler must have fired exactly once for the corrupt slot.
    EXPECT_EQ(invalid_free_callback_count_.load(), 1);

    // ~TestObject must have been called for the clean object only.
    EXPECT_EQ(TestObject::destructor_count_.load(), 1);
}

} // namespaces

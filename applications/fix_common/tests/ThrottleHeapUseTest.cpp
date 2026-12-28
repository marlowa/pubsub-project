// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <new>
#include <string>
#include <vector>

#include <gtest/gtest.h>

#include "SessionThrottles.hpp"
#include "ThrottleLimits.hpp"
#include "ThrottleOutcome.hpp"
#include "ThrottledCommand.hpp"
#include <pubsub_itc_fw/UnansweredCommandStore.hpp>

/*
 * Checks that deciding about a command never uses the heap.
 *
 * The global operator new is replaced, for this whole test program, by one that counts the
 * allocations made on the calling thread while counting is switched on, and otherwise behaves as
 * the standard one does. That is why these tests are in a program of their own.
 *
 * The first test makes an allocation on purpose and requires it to be counted. Without it, a
 * counter that had stopped counting -- because the replacement was not linked in, say -- would let
 * every other test here pass while measuring nothing.
 */

namespace {

// NOLINTBEGIN(cppcoreguidelines-avoid-non-const-global-variables) -- the replaced operator new, which has no object to hold it, counts here
thread_local bool counting_allocations = false;
thread_local int64_t allocations_counted = 0;
// NOLINTEND(cppcoreguidelines-avoid-non-const-global-variables)

void* allocate(size_t bytes, size_t alignment) {
    if (counting_allocations) {
        ++allocations_counted;
    }
    if (bytes == 0) {
        bytes = 1;
    }
    void* memory = nullptr;
    if (alignment <= alignof(std::max_align_t)) {
        memory = std::malloc(bytes);
    } else {
        // aligned_alloc requires the size to be a multiple of the alignment.
        memory = std::aligned_alloc(alignment, (bytes + alignment - 1) / alignment * alignment);
    }
    if (memory == nullptr) {
        throw std::bad_alloc();
    }
    return memory;
}

/// Counts the allocations made on this thread for as long as it exists.
class AllocationCounter {
  public:
    ~AllocationCounter() {
        counting_allocations = false;
    }

    AllocationCounter() {
        allocations_counted = 0;
        counting_allocations = true;
    }

    AllocationCounter(const AllocationCounter& other) = delete;
    AllocationCounter& operator=(const AllocationCounter& other) = delete;

    // The count belongs to the time this counter has existed, so it is asked of the counter.
    [[nodiscard]] int64_t count() const { // NOLINT(readability-convert-member-functions-to-static)
        return allocations_counted;
    }
};

} // namespaces

void* operator new(size_t bytes) {
    return allocate(bytes, alignof(std::max_align_t));
}

void* operator new[](size_t bytes) {
    return allocate(bytes, alignof(std::max_align_t));
}

void* operator new(size_t bytes, std::align_val_t alignment) {
    return allocate(bytes, static_cast<size_t>(alignment));
}

void* operator new[](size_t bytes, std::align_val_t alignment) {
    return allocate(bytes, static_cast<size_t>(alignment));
}

// The forms that return null instead of throwing are replaced too, so that every allocation in the program comes from the
// allocate() above and is released by std::free below. Left alone, such an allocation would come from whatever the
// runtime provides, AddressSanitizer's allocator in that build, and be released here by std::free, which
// AddressSanitizer reports as memory released by a function that does not match the one that allocated it. They never
// return null: GCC accepts an operator new that returns null only if it is declared not to throw, which this project's
// rules forbid, so running out of memory throws std::bad_alloc from allocate() and ends the test program, which is all
// a test could do then.
// Clang requires these four to be declared noexcept, as the standard declares them, and reports their absence as an
// error; the project's rules forbid noexcept, so that one warning is turned off for these four definitions only.
#if defined(__clang__)
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wmissing-exception-spec"
#endif
void* operator new(size_t bytes, const std::nothrow_t& /*tag*/) {
    return allocate(bytes, alignof(std::max_align_t));
}

void* operator new[](size_t bytes, const std::nothrow_t& /*tag*/) {
    return allocate(bytes, alignof(std::max_align_t));
}

void* operator new(size_t bytes, std::align_val_t alignment, const std::nothrow_t& /*tag*/) {
    return allocate(bytes, static_cast<size_t>(alignment));
}

void* operator new[](size_t bytes, std::align_val_t alignment, const std::nothrow_t& /*tag*/) {
    return allocate(bytes, static_cast<size_t>(alignment));
}

#if defined(__clang__)
#pragma clang diagnostic pop
#endif

// The four no-throw deletes release memory as the ordinary ones below do, by calling them.
void operator delete(void* memory, const std::nothrow_t& /*tag*/) {
    ::operator delete(memory);
}

void operator delete[](void* memory, const std::nothrow_t& /*tag*/) {
    ::operator delete[](memory);
}

void operator delete(void* memory, std::align_val_t alignment, const std::nothrow_t& /*tag*/) {
    ::operator delete(memory, alignment);
}

void operator delete[](void* memory, std::align_val_t alignment, const std::nothrow_t& /*tag*/) {
    ::operator delete[](memory, alignment);
}

void operator delete(void* memory) {
    std::free(memory);
}

void operator delete[](void* memory) {
    std::free(memory);
}

void operator delete(void* memory, size_t /*size*/) {
    std::free(memory);
}

void operator delete[](void* memory, size_t /*size*/) {
    std::free(memory);
}

void operator delete(void* memory, std::align_val_t /*alignment*/) {
    std::free(memory);
}

void operator delete[](void* memory, std::align_val_t /*alignment*/) {
    std::free(memory);
}

void operator delete(void* memory, size_t /*size*/, std::align_val_t /*alignment*/) {
    std::free(memory);
}

void operator delete[](void* memory, size_t /*size*/, std::align_val_t /*alignment*/) {
    std::free(memory);
}

namespace fix_common::tests {

namespace {

using Clock = SessionThrottles::Clock;

const Clock::time_point start_time = Clock::time_point{} + std::chrono::hours(1000);

} // namespaces

TEST(ThrottleHeapUseTest, TheCounterCountsAnAllocationMadeOnPurpose) {
    const AllocationCounter counter;
    std::vector<int> values;
    values.reserve(100);
    values.push_back(1);
    EXPECT_GE(counter.count(), 1) << "the replacement operator new is not counting, so no other test here measures anything";
}

TEST(ThrottleHeapUseTest, CreatingTheThrottlesIsWhereTheyAllocate) {
    ThrottleLimits limits;
    limits.max_place_per_second = 50;
    limits.max_amend_per_second = 10;
    limits.max_cancel_per_second = 50;
    const AllocationCounter counter;
    const SessionThrottles throttles(limits);
    EXPECT_GE(counter.count(), 3) << "three throttles with limits were created without allocating their storage";
}

TEST(ThrottleHeapUseTest, DecidingAboutCommandsNeverUsesTheHeap) {
    ThrottleLimits limits;
    limits.max_place_per_second = 50;
    limits.max_amend_per_second = 0;
    limits.max_cancel_per_second = 7;
    SessionThrottles throttles(limits);

    // Commands every 3 ms of each kind for 100 seconds of simulated time: well over the limits, so
    // every outcome occurs, every refusal text is read, and the ring buffers wrap many times.
    int64_t accepted = 0;
    int64_t refused = 0;
    const AllocationCounter counter;
    for (int step = 0; step < 33'000; ++step) {
        const Clock::time_point now = start_time + std::chrono::milliseconds(step * 3);
        for (const ThrottledCommand command : {ThrottledCommand::Place, ThrottledCommand::Amend, ThrottledCommand::Cancel}) {
            if (is_accepted(throttles.try_accept(command, now))) {
                ++accepted;
            } else if (!throttles.refusal_text(command).empty()) {
                ++refused;
            }
        }
    }
    const int64_t allocations = counter.count();

    EXPECT_EQ(allocations, 0);
    EXPECT_GT(accepted, 0);
    EXPECT_GT(refused, 0);
}

} // namespaces

// The gateway keeps a copy of every command it sends until it is answered, on the order path, so
// keeping and answering must never use the heap. Only creating the store may.
TEST(ThrottleHeapUseTest, KeepingAndAnsweringCommandsNeverUsesTheHeap) {
    pubsub_itc_fw::UnansweredCommandStore store(64 * 1024, 256);
    std::vector<std::string> cl_ord_ids;
    cl_ord_ids.reserve(1000);
    for (int number = 0; number < 1000; ++number) {
        cl_ord_ids.push_back("order-number-" + std::to_string(number));
    }
    const std::vector<uint8_t> envelope(150, 0x42);

    int64_t kept = 0;
    const AllocationCounter counter;
    // Every command is kept and then answered, a hundred commands behind, so the store wraps many times.
    for (size_t round = 0; round < 20; ++round) {
        for (size_t index = 0; index < cl_ord_ids.size(); ++index) {
            if (store.keep("MEMBER", cl_ord_ids[index], envelope.data(), envelope.size()) == pubsub_itc_fw::UnansweredCommandStore::Kept::kept) {
                ++kept;
            }
            static_cast<void>(store.answered("MEMBER", cl_ord_ids[(index + cl_ord_ids.size() - 100) % cl_ord_ids.size()]));
        }
    }
    const int64_t allocations = counter.count();
    EXPECT_GT(kept, 10'000) << "too few commands were kept for the measurement to mean anything";
    EXPECT_EQ(allocations, 0) << "keeping or answering a command used the heap";
}

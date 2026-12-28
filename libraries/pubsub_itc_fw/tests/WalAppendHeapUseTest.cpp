// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <new>
#include <string>
#include <vector>

#include <gtest/gtest.h>

#include <pubsub_itc_fw/Wal.hpp>

#include <pubsub_itc_fw/tests_common/ScratchDirectory.hpp>

/*
 * Checks that Wal::append never uses the heap, whatever the size of the record (docs/bug_list.md, BUG-0323; principle
 * F5). A sequencer and a matching engine call it on the thread that handles orders, for every record they write, and
 * most execution reports are more than 512 bytes long.
 *
 * The global operator new is replaced, for this whole test program, by one that counts the allocations made on the
 * calling thread while counting is switched on, and otherwise behaves as the standard one does. The first test makes an
 * allocation on purpose and requires it to be counted, so that a counter that had stopped counting cannot let the other
 * pass while measuring nothing.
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

namespace pubsub_itc_fw::tests {

TEST(WalAppendHeapUseTest, TheCounterCountsAnAllocationMadeOnPurpose) {
    const AllocationCounter counter;
    std::vector<int> values;
    values.reserve(100);
    values.push_back(1);
    EXPECT_GE(counter.count(), 1) << "the replacement operator new is not counting, so no other test here measures anything";
}

TEST(WalAppendHeapUseTest, AppendingRecordsOfEverySizeTheVenueWritesNeverUsesTheHeap) {
    const std::string directory = pubsub_itc_fw::tests_common::make_scratch_directory("wal_append_heap_use_test");
    // Large enough that no record here needs a new segment, so that only the append itself is counted.
    constexpr size_t segment_size = 4 * 1024 * 1024;
    // A technical event, a large new order, the largest payload that fits in 512 bytes with the WAL's own header, a
    // typical execution report, and larger records still.
    const std::vector<size_t> payload_sizes = {72, 423, 498, 499, 513, 900, 4000};
    {
        Wal wal;
        wal.open(directory, segment_size);
        int64_t seq_no = 0;
        for (const size_t payload_size : payload_sizes) {
            const std::vector<uint8_t> payload(payload_size, 0x5A);
            const AllocationCounter counter;
            for (int repeat = 0; repeat < 100; ++repeat) {
                ++seq_no;
                wal.append(seq_no, 1002, payload.data(), static_cast<int>(payload.size()), seq_no, 1);
            }
            EXPECT_EQ(counter.count(), 0) << "appending records of " << payload_size << " bytes allocated from the heap";
        }
    }
    pubsub_itc_fw::tests_common::remove_scratch_directory(directory);
}

} // namespaces

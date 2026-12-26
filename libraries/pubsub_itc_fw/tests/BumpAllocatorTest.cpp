// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <array>
#include <cstddef>
#include <cstdint>
#include <string_view>
#include <vector>

#include <gtest/gtest.h>

#include <pubsub_itc_fw/BumpAllocator.hpp>
#include <pubsub_itc_fw/PreconditionAssertion.hpp>

namespace pubsub_itc_fw::tests {

namespace {

constexpr size_t small_buffer_size = 256;
constexpr size_t large_buffer_size = 4096;

} // namespaces

class BumpAllocatorTest : public ::testing::Test {
  protected:
    std::array<uint8_t, small_buffer_size> small_buffer_{};
    std::array<uint8_t, large_buffer_size> large_buffer_{};
};

TEST_F(BumpAllocatorTest, ConstructionSucceedsWithValidArguments) {
    const BumpAllocator allocator(small_buffer_.data(), small_buffer_.size());
    EXPECT_EQ(allocator.bytes_capacity(), small_buffer_size);
    EXPECT_EQ(allocator.bytes_used(), 0U);
    EXPECT_EQ(allocator.bytes_remaining(), small_buffer_size);
}

TEST_F(BumpAllocatorTest, MeasuringModeConstructionSucceeds) {
    // nullptr + 0 is the measuring mode, equivalent to snprintf(nullptr, 0, ...).
    const BumpAllocator arena(nullptr, 0);
    EXPECT_EQ(arena.bytes_capacity(), 0U);
    EXPECT_EQ(arena.bytes_used(), 0U);
    EXPECT_TRUE(arena.is_measuring());
}

TEST_F(BumpAllocatorTest, MeasuringModeAllocateReturnsNullptr) {
    BumpAllocator arena(nullptr, 0);
    auto* ptr = arena.allocate<int32_t>(1);
    EXPECT_EQ(ptr, nullptr);
}

TEST_F(BumpAllocatorTest, MeasuringModeAllocateStillAdvancesBytesUsed) {
    // Even though no real buffer exists, bytes_used() tracks what would
    // have been needed -- exactly as snprintf returns the required length.
    BumpAllocator arena(nullptr, 0);
    [[maybe_unused]] auto* p1 = arena.allocate<int32_t>(4);
    EXPECT_EQ(arena.bytes_used(), sizeof(int32_t) * 4);
    [[maybe_unused]] auto* p2 = arena.allocate<int64_t>(2);
    EXPECT_GT(arena.bytes_used(), sizeof(int32_t) * 4);
}

// An allocator with no storage measures, and hands out no pointer, whatever capacity it was given. Measuring allocators
// are made with a capacity of zero, where every request exceeds the capacity anyway; this is the case where the
// capacity alone would let a request through, as when a caller passes the size it means to use later. Without the
// check for no storage, it would hand out the start of no storage plus an offset, a small address that is not
// nullptr after the first allocation, and an encoder that wrote through it would crash.
TEST_F(BumpAllocatorTest, AnAllocatorWithNoStorageNeverHandsOutAPointerWhateverItsCapacity) {
    BumpAllocator arena(nullptr, small_buffer_size);
    EXPECT_TRUE(arena.is_measuring());
    for (int i = 0; i < 4; ++i) {
        EXPECT_EQ(arena.allocate<int64_t>(2), nullptr) << "allocation " << i + 1;
    }
    EXPECT_EQ(arena.bytes_used(), sizeof(int64_t) * 4 * 2);
}

// A failed allocation still adds to bytes_used(), so that a measuring pass learns the size wanted, and so bytes_used()
// can exceed the capacity. bytes_remaining() must then be zero: a subtraction would wrap round to an enormous number,
// and the matching engine reads bytes_remaining() to decide whether a reply fits.
TEST_F(BumpAllocatorTest, NoBytesRemainOnceAnAllocationHasNotFitted) {
    BumpAllocator arena(small_buffer_.data(), small_buffer_.size());
    EXPECT_EQ(arena.allocate<uint8_t>(small_buffer_size + 1), nullptr);
    ASSERT_GT(arena.bytes_used(), arena.bytes_capacity());
    EXPECT_EQ(arena.bytes_remaining(), 0U);
}

TEST_F(BumpAllocatorTest, TwoPassPatternMeasureThenAllocate) {
    // Pass 1: measure with nullptr to discover bytes needed.
    BumpAllocator measuring_arena(nullptr, 0);
    [[maybe_unused]] auto* m1 = measuring_arena.allocate<int32_t>(4);
    [[maybe_unused]] auto* m2 = measuring_arena.allocate<int64_t>(2);
    const size_t needed = measuring_arena.bytes_used();
    EXPECT_GT(needed, 0U);

    // Pass 2: allocate a real buffer of exactly that size and retry.
    std::vector<uint8_t> real_storage(needed);
    BumpAllocator real_arena(real_storage.data(), needed);
    auto* r1 = real_arena.allocate<int32_t>(4);
    auto* r2 = real_arena.allocate<int64_t>(2);
    EXPECT_NE(r1, nullptr);
    EXPECT_NE(r2, nullptr);
    EXPECT_EQ(real_arena.bytes_used(), needed);
}

TEST_F(BumpAllocatorTest, ExhaustedBufferReturnsNullptrButStillTracksBytesUsed) {
    // When the real buffer is too small, allocate() returns nullptr but
    // bytes_used() still reflects the bytes that would have been needed.
    BumpAllocator arena(small_buffer_.data(), small_buffer_.size());
    [[maybe_unused]] auto* fill = arena.allocate<uint8_t>(small_buffer_size);
    const size_t used_before = arena.bytes_used();
    auto* ptr = arena.allocate<int32_t>(1);
    EXPECT_EQ(ptr, nullptr);
    EXPECT_GT(arena.bytes_used(), used_before);
}

TEST_F(BumpAllocatorTest, AllocateSingleInt32ReturnsNonNull) {
    BumpAllocator allocator(small_buffer_.data(), small_buffer_.size());
    auto* ptr = allocator.allocate<int32_t>(1);
    EXPECT_NE(ptr, nullptr);
}

TEST_F(BumpAllocatorTest, AllocateSingleInt32AdvancesCursor) {
    BumpAllocator allocator(small_buffer_.data(), small_buffer_.size());
    [[maybe_unused]] auto* ptr = allocator.allocate<int32_t>(1);
    EXPECT_EQ(allocator.bytes_used(), sizeof(int32_t));
}

TEST_F(BumpAllocatorTest, AllocateMultipleElementsAdvancesCursorCorrectly) {
    BumpAllocator allocator(small_buffer_.data(), small_buffer_.size());
    [[maybe_unused]] auto* ptr = allocator.allocate<int32_t>(4);
    EXPECT_EQ(allocator.bytes_used(), sizeof(int32_t) * 4);
}

TEST_F(BumpAllocatorTest, AllocateReturnsPointerInsideBackingBuffer) {
    BumpAllocator allocator(small_buffer_.data(), small_buffer_.size());
    auto* ptr = allocator.allocate<int32_t>(1);
    EXPECT_GE(reinterpret_cast<uint8_t*>(ptr), small_buffer_.data());
    EXPECT_LT(reinterpret_cast<uint8_t*>(ptr), small_buffer_.data() + small_buffer_.size());
}

TEST_F(BumpAllocatorTest, AllocateReturnsNullptrWhenCapacityExhausted) {
    BumpAllocator allocator(small_buffer_.data(), small_buffer_.size());
    [[maybe_unused]] auto* fill = allocator.allocate<uint8_t>(small_buffer_size);
    auto* ptr = allocator.allocate<uint8_t>(1);
    EXPECT_EQ(ptr, nullptr);
}

TEST_F(BumpAllocatorTest, AllocateReturnsNullptrWhenRequestExceedsRemainingCapacity) {
    BumpAllocator allocator(small_buffer_.data(), small_buffer_.size());
    [[maybe_unused]] auto* fill = allocator.allocate<uint8_t>(small_buffer_size - 4);
    auto* ptr = allocator.allocate<uint8_t>(8);
    EXPECT_EQ(ptr, nullptr);
}

TEST_F(BumpAllocatorTest, AllocateThrowsOnZeroElementCount) {
    BumpAllocator allocator(small_buffer_.data(), small_buffer_.size());
    EXPECT_THROW([&allocator]() { [[maybe_unused]] auto* ptr = allocator.allocate<int32_t>(0); }(), PreconditionAssertion);
}

TEST_F(BumpAllocatorTest, SuccessiveAllocationsDoNotOverlap) {
    BumpAllocator allocator(large_buffer_.data(), large_buffer_.size());
    auto* first = allocator.allocate<int32_t>(4);
    auto* second = allocator.allocate<int32_t>(4);
    ASSERT_NE(first, nullptr);
    ASSERT_NE(second, nullptr);
    EXPECT_GE(reinterpret_cast<uint8_t*>(second), reinterpret_cast<uint8_t*>(first) + sizeof(int32_t) * 4);
}

TEST_F(BumpAllocatorTest, AllocatedMemoryIsWritable) {
    BumpAllocator allocator(large_buffer_.data(), large_buffer_.size());
    auto* ptr = allocator.allocate<int32_t>(3);
    ASSERT_NE(ptr, nullptr);
    ptr[0] = 10;
    ptr[1] = 20;
    ptr[2] = 30;
    EXPECT_EQ(ptr[0], 10);
    EXPECT_EQ(ptr[1], 20);
    EXPECT_EQ(ptr[2], 30);
}

TEST_F(BumpAllocatorTest, ResetRestoresBytesUsedToZero) {
    BumpAllocator allocator(small_buffer_.data(), small_buffer_.size());
    [[maybe_unused]] auto* ptr = allocator.allocate<int32_t>(4);
    EXPECT_GT(allocator.bytes_used(), 0U);
    allocator.reset();
    EXPECT_EQ(allocator.bytes_used(), 0U);
}

TEST_F(BumpAllocatorTest, ResetRestoresFullCapacity) {
    BumpAllocator allocator(small_buffer_.data(), small_buffer_.size());
    [[maybe_unused]] auto* ptr = allocator.allocate<int32_t>(4);
    allocator.reset();
    EXPECT_EQ(allocator.bytes_remaining(), small_buffer_size);
}

TEST_F(BumpAllocatorTest, AllocationAfterResetSucceeds) {
    BumpAllocator allocator(small_buffer_.data(), small_buffer_.size());
    [[maybe_unused]] auto* fill = allocator.allocate<uint8_t>(small_buffer_size);
    allocator.reset();
    auto* ptr = allocator.allocate<uint8_t>(small_buffer_size);
    EXPECT_NE(ptr, nullptr);
}

TEST_F(BumpAllocatorTest, AlignmentIsCorrectForInt64AfterInt8) {
    BumpAllocator allocator(large_buffer_.data(), large_buffer_.size());
    [[maybe_unused]] auto* misalign = allocator.allocate<int8_t>(1);
    auto* ptr = allocator.allocate<int64_t>(1);
    ASSERT_NE(ptr, nullptr);
    EXPECT_EQ(reinterpret_cast<std::uintptr_t>(ptr) % alignof(int64_t), 0U);
}

TEST_F(BumpAllocatorTest, AlignmentIsCorrectForStringViewAfterInt8) {
    BumpAllocator allocator(large_buffer_.data(), large_buffer_.size());
    [[maybe_unused]] auto* misalign = allocator.allocate<int8_t>(1);
    auto* ptr = allocator.allocate<std::string_view>(1);
    ASSERT_NE(ptr, nullptr);
    EXPECT_EQ(reinterpret_cast<std::uintptr_t>(ptr) % alignof(std::string_view), 0U);
}

TEST_F(BumpAllocatorTest, BytesRemainingDecreasesAfterAllocation) {
    BumpAllocator allocator(small_buffer_.data(), small_buffer_.size());
    const size_t before = allocator.bytes_remaining();
    [[maybe_unused]] auto* ptr = allocator.allocate<int32_t>(1);
    EXPECT_LT(allocator.bytes_remaining(), before);
}

TEST_F(BumpAllocatorTest, BytesUsedPlusBytesRemainingEqualsCapacity) {
    BumpAllocator allocator(small_buffer_.data(), small_buffer_.size());
    [[maybe_unused]] auto* ptr = allocator.allocate<int32_t>(3);
    EXPECT_EQ(allocator.bytes_used() + allocator.bytes_remaining(), allocator.bytes_capacity());
}

TEST_F(BumpAllocatorTest, MultipleResetCyclesWorkCorrectly) {
    BumpAllocator allocator(small_buffer_.data(), small_buffer_.size());
    for (int cycle = 0; cycle < 5; ++cycle) {
        auto* ptr = allocator.allocate<int32_t>(4);
        EXPECT_NE(ptr, nullptr);
        allocator.reset();
        EXPECT_EQ(allocator.bytes_used(), 0U);
    }
}

TEST_F(BumpAllocatorTest, ExactCapacityAllocationSucceeds) {
    BumpAllocator allocator(small_buffer_.data(), small_buffer_.size());
    auto* ptr = allocator.allocate<uint8_t>(small_buffer_size);
    EXPECT_NE(ptr, nullptr);
    EXPECT_EQ(allocator.bytes_remaining(), 0U);
}

TEST_F(BumpAllocatorTest, OneByteOverCapacityFails) {
    BumpAllocator allocator(small_buffer_.data(), small_buffer_.size());
    auto* ptr = allocator.allocate<uint8_t>(small_buffer_size + 1);
    EXPECT_EQ(ptr, nullptr);
}

TEST_F(BumpAllocatorTest, UsableAsDecodeArena) {
    // Demonstrates the decode context naming convention.
    // A BumpAllocator named decode_arena is used to allocate view structs
    // during message decoding.
    BumpAllocator decode_arena(large_buffer_.data(), large_buffer_.size());
    auto* views = decode_arena.allocate<std::string_view>(4);
    ASSERT_NE(views, nullptr);
    views[0] = std::string_view("alpha");
    views[1] = std::string_view("beta");
    views[2] = std::string_view("gamma");
    views[3] = std::string_view("delta");
    EXPECT_EQ(views[2], "gamma");
    decode_arena.reset();
    EXPECT_EQ(decode_arena.bytes_used(), 0U);
}

TEST_F(BumpAllocatorTest, UsableAsEncodeArena) {
    // Demonstrates the encode context naming convention.
    // A BumpAllocator named encode_arena is used to allocate ListView data
    // arrays when building a message for encoding.
    BumpAllocator encode_arena(large_buffer_.data(), large_buffer_.size());
    auto* values = encode_arena.allocate<int32_t>(3);
    ASSERT_NE(values, nullptr);
    values[0] = 100;
    values[1] = 200;
    values[2] = 300;
    EXPECT_EQ(values[1], 200);
    encode_arena.reset();
    EXPECT_EQ(encode_arena.bytes_used(), 0U);
}

} // namespaces

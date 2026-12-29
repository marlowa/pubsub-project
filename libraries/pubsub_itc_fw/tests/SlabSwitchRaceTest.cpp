// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <thread>

#include <gtest/gtest.h>

#include <pubsub_itc_fw/ExpandableSlabAllocator.hpp>
#include <pubsub_itc_fw/SlabAllocator.hpp>
#include <pubsub_itc_fw/SlabHandle.hpp>
#include <pubsub_itc_fw/ThreadWithJoinTimeout.hpp>

/*
 * Makes a race happen every time that otherwise almost never does: another thread gives back the last chunk of the
 * current slab after ExpandableSlabAllocator::allocate has found that slab full, and before allocate has given up its own
 * hold on it. The other thread then does not take the slab's count to zero; allocate does, and so allocate must put the
 * slab on the queue of empty slabs itself, or the slab is never reclaimed.
 *
 * This is a program of its own because it compiles ExpandableSlabAllocator.cpp again, with
 * PUBSUB_ITC_FW_PAUSE_BEFORE_SLAB_SWITCH defined. The allocator then calls pause_before_slab_switch(), defined here, at
 * the moment the race needs. The library itself is built without it, and has no such call.
 */

namespace pubsub_itc_fw {

namespace {

constexpr size_t slab_size = 4096;

/// Gives back a chunk on a thread of its own, when it is told to.
class ChunkReturner {
  public:
    ~ChunkReturner() {
        finished_.store(true, std::memory_order_release);
        EXPECT_TRUE(thread_.join_with_timeout(std::chrono::seconds(10)));
    }

    explicit ChunkReturner(ExpandableSlabAllocator& allocator) : allocator_(allocator), thread_([this] { run(); }) {}

    ChunkReturner(const ChunkReturner&) = delete;
    ChunkReturner& operator=(const ChunkReturner&) = delete;

    /// The chunk that return_the_chunk() is to give back.
    void hold(SlabHandle handle, void* chunk) {
        handle_ = handle;
        chunk_ = chunk;
    }

    /**
     * Has the other thread write to the chunk and give it back, and waits until it has. The answer is read with no memory
     * ordering, on purpose: it must be the allocator that makes the other thread's writes visible to this one, and
     * ThreadSanitizer would not notice if it did not, had this wait done so.
     */
    void return_the_chunk() {
        const int64_t wanted = asked_.load(std::memory_order_relaxed) + 1;
        asked_.store(wanted, std::memory_order_release);
        while (returned_.load(std::memory_order_relaxed) != wanted) {
            std::this_thread::yield();
        }
    }

  private:
    void run() {
        int64_t done = 0;
        while (!finished_.load(std::memory_order_acquire)) {
            if (asked_.load(std::memory_order_acquire) == done) {
                std::this_thread::yield();
                continue;
            }
            *static_cast<int64_t*>(chunk_) = done;
            allocator_.deallocate(handle_, chunk_);
            ++done;
            returned_.store(done, std::memory_order_relaxed);
        }
    }

    ExpandableSlabAllocator& allocator_;
    SlabHandle handle_{};
    void* chunk_{nullptr};
    std::atomic<int64_t> asked_{0};
    std::atomic<int64_t> returned_{0};
    std::atomic<bool> finished_{false};
    ThreadWithJoinTimeout thread_;
};

// The allocator calls a plain function, which has no object to be told of the returner through.
// NOLINTNEXTLINE(cppcoreguidelines-avoid-non-const-global-variables)
ChunkReturner* returner_for_the_pause = nullptr;
// NOLINTNEXTLINE(cppcoreguidelines-avoid-non-const-global-variables)
int64_t pauses = 0;

} // namespaces

void pause_before_slab_switch(const SlabAllocator& full_slab) {
    if (returner_for_the_pause == nullptr) {
        return;
    }
    ++pauses;
    EXPECT_EQ(full_slab.outstanding_count(), 1) << "the slab should have had its one chunk outstanding when it was found full";
    returner_for_the_pause->return_the_chunk();
    // The count is not read again here, on purpose. outstanding_count() would make the other thread's work visible to this
    // thread, and so hide an allocator that did not, which is what ThreadSanitizer is to notice.
}

} // namespaces

namespace pubsub_itc_fw::tests {

TEST(SlabSwitchRaceTest, ASlabWhoseLastChunkIsReturnedJustBeforeTheSwitchIsReclaimed) {
    constexpr int switches = 1000;
    ExpandableSlabAllocator allocator(slab_size);
    ChunkReturner returner(allocator);
    pauses = 0;

    // Each chunk fills its slab, so every allocation after the first finds the slab full and switches to another.
    auto [first_handle, first_chunk] = allocator.allocate(slab_size);
    returner.hold(first_handle, first_chunk);
    returner_for_the_pause = &returner;
    for (int index = 0; index < switches; ++index) {
        const auto [handle, chunk] = allocator.allocate(slab_size);
        returner.hold(handle, chunk);
    }
    returner_for_the_pause = nullptr;

    EXPECT_EQ(pauses, switches) << "the race was not made to happen at every switch";
    // One slab is current, one is held over until the next is taken off the queue, and one waits on the queue.
    EXPECT_LE(allocator.slab_count(), 4) << "slabs whose last chunk was given back just before the switch were never reclaimed";
}

} // namespaces

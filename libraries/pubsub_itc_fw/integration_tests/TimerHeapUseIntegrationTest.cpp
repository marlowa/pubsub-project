// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <memory>
#include <new>
#include <thread>

#include <gtest/gtest.h>

#include <pubsub_itc_fw/ApplicationThread.hpp>
#include <pubsub_itc_fw/ApplicationThreadConfiguration.hpp>
#include <pubsub_itc_fw/DeadlineID.hpp>
#include <pubsub_itc_fw/DeadlineTable.hpp>
#include <pubsub_itc_fw/EventMessage.hpp>
#include <pubsub_itc_fw/FwLogLevel.hpp>
#include <pubsub_itc_fw/QuillLogger.hpp>
#include <pubsub_itc_fw/Reactor.hpp>
#include <pubsub_itc_fw/ReactorConfiguration.hpp>
#include <pubsub_itc_fw/ServiceRegistry.hpp>
#include <pubsub_itc_fw/ThreadID.hpp>
#include <pubsub_itc_fw/ThreadWithJoinTimeout.hpp>
#include <pubsub_itc_fw/TimerID.hpp>
#include <pubsub_itc_fw/TimerType.hpp>

#include <pubsub_itc_fw/tests_common/LoggerWithSink.hpp>
#include <pubsub_itc_fw/tests_common/TestConfigurations.hpp>

/*
 * Checks that starting and stopping timers, and adding and removing session deadlines, never use the heap during the
 * day, on the application thread or on the reactor thread (docs/framework/timers_created_once.md; principle F5).
 *
 * The global operator new is replaced, for this whole test program, by one that counts the allocations made on the
 * threads marked for counting while counting is switched on, and otherwise behaves as the standard one does. Two
 * threads are marked: the reactor's, by the test before it runs the reactor, and the application thread's, by the
 * thread itself while it initialises. Both are counted because a start is a command handled on the reactor thread,
 * and an allocation there costs every order as much as one on the thread that asked.
 *
 * The two threads are counted apart. The other tests make an allocation on each thread and require it to be counted in
 * that thread's count, so that a counter that had stopped counting on either thread cannot let the main test pass
 * while measuring nothing.
 */

namespace {

// The allocations counted on each of the two threads, kept apart so that each can be shown to be counted.
// NOLINTBEGIN(cppcoreguidelines-avoid-non-const-global-variables) -- the replaced operator new, which has no object to hold it, counts here
std::atomic<int64_t> allocations_on_the_reactor_thread{0};
std::atomic<int64_t> allocations_on_the_application_thread{0};
// Which of the two counts this thread's allocations go to, or none.
thread_local std::atomic<int64_t>* count_for_this_thread = nullptr;
std::atomic<bool> counting_switched_on{false};
// NOLINTEND(cppcoreguidelines-avoid-non-const-global-variables)

void* allocate(size_t bytes, size_t alignment) {
    std::atomic<int64_t>* const count = count_for_this_thread;
    if (count != nullptr && counting_switched_on.load(std::memory_order_relaxed)) {
        count->fetch_add(1, std::memory_order_relaxed);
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

using pubsub_itc_fw::tests_common::LoggerWithSink;
using pubsub_itc_fw::tests_common::make_allocator_config;
using pubsub_itc_fw::tests_common::make_queue_config;

namespace {

// A million starts and a million stops, shared among three timers of the three kinds, and as many deadlines added and
// removed.
constexpr int starts_and_stops = 1'000'000;

// The starts and stops are sent in chunks. Each chunk is followed by a start of the pacing timer, whose ring arrives only
// once the reactor has handled every command of the chunk, because the reactor takes a thread's commands in the order
// they were sent. Waiting for that ring before the next chunk keeps the commands waiting at any one time far below the
// room the command queue is given, so that the queue never has to grow, which would allocate.
constexpr int starts_and_stops_in_a_chunk = 500;
constexpr size_t commands_the_queue_has_room_for = 4096;

// Long enough that no timer started and at once stopped ever rings.
constexpr auto never_reached = std::chrono::seconds(60);

// Allocated on purpose by the threads of the tests that check the counter.
// NOLINTNEXTLINE(cppcoreguidelines-avoid-non-const-global-variables) -- kept where the compiler cannot prove the allocation unused and remove it
int* allocated_on_purpose = nullptr;

// What a TimerChurnThread does once counting is switched on.
enum class AllocationOnPurpose : uint8_t {
    None,                  // the measurement itself: start, stop, add and remove, and nothing else
    OnTheApplicationThread // one allocation on the application thread, to show the counter counts there
};

/**
 * @brief Starts and stops its timers and adds and removes deadlines, a million times each, in chunks.
 *
 * Every timer it uses, and its table of deadlines, are created while it initialises. The first chunk is not counted, so
 * that anything done once on a thread's first use of a path is not taken for a cost of the day. Counting is switched
 * on from the second chunk until the ring after the last.
 */
class TimerChurnThread : public ApplicationThread {
  public:
    TimerChurnThread(ConstructorToken token, QuillLogger& logger, Reactor& reactor, AllocationOnPurpose allocation_on_purpose)
        : ApplicationThread(token, logger, reactor, "TimerChurnThread", ThreadID{1}, make_queue_config(), make_allocator_config("TimerChurnPool"),
                            ApplicationThreadConfiguration{})
        , allocation_on_purpose_(allocation_on_purpose) {}

    std::atomic<bool> done{false};
    std::atomic<int> chunks_done{0};

  protected:
    void on_app_ready_event() override {
        count_for_this_thread = &allocations_on_the_application_thread;
        one_off_ = create_timer(TimerType(TimerType::SingleShot));
        recurring_ = create_timer(TimerType(TimerType::Recurring));
        checked_between_messages_ = create_recurring_timer_checked_between_messages();
        pacer_ = create_timer(TimerType(TimerType::SingleShot));
        deadlines_.create_timer(*this);
        start_timer(pacer_, std::chrono::microseconds{0});
    }

    void on_timer_event(TimerID id) override {
        if (id == pacer_) {
            on_pacer();
            return;
        }
        static_cast<void>(deadlines_.on_timer(id, [](DeadlineID /*deadline*/, int64_t /*key*/) {}));
    }

    void on_itc_message(const EventMessage& /*message*/) override {}

  private:
    void on_pacer() {
        const int chunk = chunks_done.load(std::memory_order_relaxed);
        if (chunk == 1) {
            counting_switched_on.store(true, std::memory_order_release);
            if (allocation_on_purpose_ == AllocationOnPurpose::OnTheApplicationThread) {
                allocated_on_purpose = new int(1);
            }
        }
        if (chunk * starts_and_stops_in_a_chunk >= starts_and_stops + starts_and_stops_in_a_chunk) {
            counting_switched_on.store(false, std::memory_order_release);
            done.store(true, std::memory_order_release);
            return;
        }
        const TimerID timers[] = {one_off_, recurring_, checked_between_messages_};
        for (int index = 0; index < starts_and_stops_in_a_chunk; ++index) {
            const TimerID timer = timers[index % 3];
            start_timer(timer, never_reached);
            stop_timer(timer);
            deadlines_.remove(deadlines_.add(never_reached, index));
        }
        chunks_done.store(chunk + 1, std::memory_order_relaxed);
        start_timer(pacer_, std::chrono::microseconds{0});
    }

    const AllocationOnPurpose allocation_on_purpose_;
    TimerID one_off_{};
    TimerID recurring_{};
    TimerID checked_between_messages_{};
    TimerID pacer_{};
    DeadlineTable deadlines_{get_logger(), "TimerChurnThread", 4};
};

} // namespaces

class TimerHeapUseIntegrationTest : public ::testing::Test {
  protected:
    void SetUp() override {
        allocations_on_the_reactor_thread.store(0);
        allocations_on_the_application_thread.store(0);
        counting_switched_on.store(false);
        // Pushed far beyond the length of the test, so that the reactor's own housekeeping does not run during it.
        configuration_.inactivity_check_interval_ = std::chrono::seconds(600);
        configuration_.init_phase_timeout_ = std::chrono::milliseconds(5000);
        configuration_.shutdown_timeout_ = std::chrono::milliseconds(500);
        configuration_.command_allocator_configuration_.objects_per_pool = commands_the_queue_has_room_for;
        reactor_ = std::make_unique<Reactor>(configuration_, registry_, logger_.logger);
    }

    void TearDown() override {
        counting_switched_on.store(false);
        if (!reactor_->is_finished()) {
            reactor_->shutdown("test complete");
        }
        if (reactor_thread_ && !reactor_thread_->join_with_timeout(std::chrono::seconds(10))) {
            FAIL() << "the reactor thread did not finish";
        }
        reactor_.reset();
        delete allocated_on_purpose;
        allocated_on_purpose = nullptr;
    }

    // Runs the reactor on a thread whose allocations are counted, and waits for the churn to finish.
    bool run_until_done(const std::shared_ptr<TimerChurnThread>& thread) {
        reactor_->register_thread(thread);
        reactor_thread_ = std::make_unique<ThreadWithJoinTimeout>([this] {
            count_for_this_thread = &allocations_on_the_reactor_thread;
            reactor_->run();
        });
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(120);
        while (!thread->done.load(std::memory_order_acquire) && std::chrono::steady_clock::now() < deadline && !reactor_->is_finished()) {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        return thread->done.load(std::memory_order_acquire);
    }

    // At Info, the level the venue runs at. At Debug the reactor writes a line for every command it takes, two million in
    // this test, and when Quill's background thread falls behind, Quill allocates a larger queue for the reactor thread's
    // log records. That is a cost of logging at Debug, which depends on how busy the machine is, not of timers.
    LoggerWithSink logger_{FwLogLevel::Info};
    ServiceRegistry registry_;
    ReactorConfiguration configuration_;
    std::unique_ptr<Reactor> reactor_;
    std::unique_ptr<ThreadWithJoinTimeout> reactor_thread_;
};

TEST_F(TimerHeapUseIntegrationTest, AMillionStartsAndStopsAndDeadlinesUseNoHeap) {
    auto thread = ApplicationThread::create<TimerChurnThread>(logger_.logger, *reactor_, AllocationOnPurpose::None);
    ASSERT_TRUE(run_until_done(thread)) << "the churn did not finish within two minutes; " << thread->chunks_done.load() << " chunks done";
    // The first chunk, not counted, and then enough chunks for a million starts and stops.
    EXPECT_EQ(thread->chunks_done.load(), 1 + starts_and_stops / starts_and_stops_in_a_chunk);
    EXPECT_EQ(allocations_on_the_application_thread.load(), 0) << "starting and stopping timers, or adding and removing deadlines, allocated on the "
                                                                  "application thread";
    EXPECT_EQ(allocations_on_the_reactor_thread.load(), 0) << "handling the starts and stops of timers allocated on the reactor thread";
}

TEST_F(TimerHeapUseIntegrationTest, AnAllocationOnTheApplicationThreadIsCounted) {
    auto thread = ApplicationThread::create<TimerChurnThread>(logger_.logger, *reactor_, AllocationOnPurpose::OnTheApplicationThread);
    ASSERT_TRUE(run_until_done(thread)) << "the churn did not finish within two minutes; " << thread->chunks_done.load() << " chunks done";
    EXPECT_GE(allocations_on_the_application_thread.load(), 1) << "the allocation made on purpose on the application thread was not counted";
}

// The reactor thread is shown to be counted by switching counting on before the reactor runs: it then allocates as it
// creates the thread's timers and starts the thread, and those allocations must be counted.
TEST_F(TimerHeapUseIntegrationTest, AnAllocationOnTheReactorThreadIsCounted) {
    counting_switched_on.store(true);
    auto thread = ApplicationThread::create<TimerChurnThread>(logger_.logger, *reactor_, AllocationOnPurpose::None);
    reactor_->register_thread(thread);
    reactor_thread_ = std::make_unique<ThreadWithJoinTimeout>([this] {
        count_for_this_thread = &allocations_on_the_reactor_thread;
        reactor_->run();
    });
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (thread->chunks_done.load() < 1 && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    counting_switched_on.store(false);
    ASSERT_GE(thread->chunks_done.load(), 1) << "the thread never started its churn";
    EXPECT_GE(allocations_on_the_reactor_thread.load(), 1) << "the reactor thread's allocations as it created the timers were not counted";
}

} // namespaces

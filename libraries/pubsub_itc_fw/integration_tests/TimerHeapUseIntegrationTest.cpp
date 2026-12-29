// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <memory>
#include <new>
#include <string>
#include <string_view>
#include <thread>
#include <utility>

#include <gtest/gtest.h>

#include <pubsub_itc_fw/ApplicationThread.hpp>
#include <pubsub_itc_fw/ApplicationThreadConfiguration.hpp>
#include <pubsub_itc_fw/ConnectionID.hpp>
#include <pubsub_itc_fw/DeadlineID.hpp>
#include <pubsub_itc_fw/DeadlineTable.hpp>
#include <pubsub_itc_fw/EventMessage.hpp>
#include <pubsub_itc_fw/FwLogLevel.hpp>
#include <pubsub_itc_fw/NetworkEndpointConfiguration.hpp>
#include <pubsub_itc_fw/ProtocolType.hpp>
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

#include <variable_length_test_protocol.hpp>

/*
 * Checks that starting and stopping timers, and adding and removing session deadlines, never use the heap during the
 * day, on the application thread or on the reactor thread (docs/framework/timers_created_once.md; principle F5); and
 * that the reactor thread does not use it to carry messages or in its housekeeping.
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

namespace {

constexpr int16_t pdu_id_data_query = 300;

// Answers not counted, so that anything done once on the first use of a path is not taken for a cost of the day.
constexpr int exchanges_before_counting = 500;
constexpr int exchanges_counted = 20'000;

/// Sends every message it receives back to where it came from.
class EchoThread : public ApplicationThread {
  public:
    EchoThread(ConstructorToken token, QuillLogger& logger, Reactor& reactor)
        : ApplicationThread(token, logger, reactor, "EchoThread", ThreadID{2}, make_queue_config(), make_allocator_config("EchoPool"),
                            ApplicationThreadConfiguration{}) {}

  protected:
    void on_framework_pdu_message(const EventMessage& message) override {
        DataQuery answer{};
        answer.query_name = std::string_view("answer");
        send_pdu(message.connection_id(), pdu_id_data_query, 0, answer);
    }

    void on_itc_message(const EventMessage& /*message*/) override {}
};

/// Connects to the service it is given, sends a message, and sends another each time it is answered.
class AskingThread : public ApplicationThread {
  public:
    AskingThread(ConstructorToken token, QuillLogger& logger, Reactor& reactor, std::string service_name)
        : ApplicationThread(token, logger, reactor, "AskingThread", ThreadID{1}, make_queue_config(), make_allocator_config("AskingPool"),
                            ApplicationThreadConfiguration{})
        , service_name_(std::move(service_name)) {}

    std::atomic<int> answers{0};

  protected:
    void on_app_ready_event() override {
        connect_to_service(service_name_);
    }

    void on_connection_established(ConnectionID id) override {
        ask(id);
    }

    void on_framework_pdu_message(const EventMessage& message) override {
        const int so_far = answers.fetch_add(1) + 1;
        if (so_far == exchanges_before_counting) {
            counting_switched_on.store(true, std::memory_order_release);
        }
        if (so_far == exchanges_before_counting + exchanges_counted) {
            counting_switched_on.store(false, std::memory_order_release);
            return;
        }
        ask(message.connection_id());
    }

    void on_itc_message(const EventMessage& /*message*/) override {}

  private:
    void ask(ConnectionID id) {
        DataQuery question{};
        question.query_name = std::string_view("question");
        send_pdu(id, pdu_id_data_query, 0, question);
    }

    const std::string service_name_;
};

} // namespaces

namespace {

// More timers than an application thread sets aside at once, which is 64.
constexpr int timers_ringing_together = 100;

/// Handles data before timers, and has many timers ring while it is busy, so that they are all set aside together.
class DeferringThread : public ApplicationThread {
  public:
    DeferringThread(ConstructorToken token, QuillLogger& logger, Reactor& reactor)
        : ApplicationThread(token, logger, reactor, "DeferringThread", ThreadID{1}, make_queue_config(), make_allocator_config("DeferringPool"),
                            ApplicationThreadConfiguration{}) {}

    std::atomic<int> rung{0};
    std::atomic<bool> in_order{true};

  protected:
    [[nodiscard]] bool prioritise_data_over_timers() const override {
        return true;
    }

    void on_app_ready_event() override {
        count_for_this_thread = &allocations_on_the_application_thread;
        for (TimerID& timer : timers_) {
            timer = create_timer(TimerType(TimerType::SingleShot));
        }
        start_timer(timers_[0], std::chrono::milliseconds(1));
    }

    void on_timer_event(TimerID id) override {
        const int index = rung.load();
        if (id != timers_[static_cast<size_t>(index)]) {
            in_order.store(false);
        }
        if (index == 0) {
            // Each rings a little after the one before it, and all of them ring while this thread sleeps.
            for (size_t later = 1; later < timers_.size(); ++later) {
                start_timer(timers_[later], std::chrono::microseconds(500 * later));
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(200));
            counting_switched_on.store(true);
        }
        if (index + 1 == timers_ringing_together) {
            counting_switched_on.store(false);
        }
        rung.store(index + 1);
    }

    void on_itc_message(const EventMessage& /*message*/) override {}

  private:
    std::array<TimerID, timers_ringing_together> timers_{};
};

} // namespaces

// Setting timer events aside while there is data to handle does not use the heap, however many ring together, and every
// one of them is handled, in the order they rang.
TEST_F(TimerHeapUseIntegrationTest, SettingTimerEventsAsideUsesNoHeap) {
    auto thread = ApplicationThread::create<DeferringThread>(logger_.logger, *reactor_);
    reactor_->register_thread(thread);
    reactor_thread_ = std::make_unique<ThreadWithJoinTimeout>([this] { reactor_->run(); });
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
    while (thread->rung.load() < timers_ringing_together && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    EXPECT_EQ(thread->rung.load(), timers_ringing_together);
    EXPECT_TRUE(thread->in_order.load()) << "the timer events were not handled in the order they rang";
    EXPECT_EQ(allocations_on_the_application_thread.load(), 0) << "setting timer events aside allocated on the application thread";
}

// The reactor thread that carries messages does not use the heap, neither to read from and write to a connection it made,
// however long the name of the service, nor in its housekeeping, which runs every 2 milliseconds here so that it runs
// many times while the messages flow (docs/bug_list.md, BUG-0363). A name of more than 15 characters is what matters:
// a copy of a shorter one is kept inside the string and would not show.
TEST_F(TimerHeapUseIntegrationTest, CarryingMessagesAndHousekeepingUseNoHeapOnTheReactorThread) {
    const std::string service_name = "a_service_whose_name_is_longer_than_fifteen_characters";
    configuration_.inactivity_check_interval_ = std::chrono::milliseconds(2);

    const ServiceRegistry no_services;
    Reactor echoing_reactor(configuration_, no_services, logger_.logger);
    echoing_reactor.register_inbound_listener(NetworkEndpointConfiguration{"127.0.0.1", 0}, ThreadID{2});
    echoing_reactor.register_thread(ApplicationThread::create<EchoThread>(logger_.logger, echoing_reactor));
    ThreadWithJoinTimeout echoing_reactor_thread([&echoing_reactor] { echoing_reactor.run(); });
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(60);
    while (!echoing_reactor.is_initialized() && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }

    registry_.add(service_name, NetworkEndpointConfiguration{"127.0.0.1", echoing_reactor.get_inbound_listener_port(0)}, NetworkEndpointConfiguration{});
    reactor_ = std::make_unique<Reactor>(configuration_, registry_, logger_.logger);
    auto asking = ApplicationThread::create<AskingThread>(logger_.logger, *reactor_, service_name);
    reactor_->register_thread(asking);
    const auto started = std::chrono::steady_clock::now();
    reactor_thread_ = std::make_unique<ThreadWithJoinTimeout>([this] {
        count_for_this_thread = &allocations_on_the_reactor_thread;
        reactor_->run();
    });
    while (asking->answers.load() < exchanges_before_counting + exchanges_counted && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    counting_switched_on.store(false);
    const auto taken = std::chrono::steady_clock::now() - started;

    EXPECT_EQ(asking->answers.load(), exchanges_before_counting + exchanges_counted);
    EXPECT_GT(taken, 20 * configuration_.inactivity_check_interval_) << "the messages were over before the housekeeping had run many times";
    EXPECT_EQ(allocations_on_the_reactor_thread.load(), 0) << "the reactor thread used the heap while it carried messages";

    reactor_->shutdown("test complete");
    echoing_reactor.shutdown("test complete");
    EXPECT_TRUE(echoing_reactor_thread.join_with_timeout(std::chrono::seconds(10)));
}

namespace {

/// Uses every byte it is sent, at once, and counts how many times it was sent some.
class TakingThread : public ApplicationThread {
  public:
    TakingThread(ConstructorToken token, QuillLogger& logger, Reactor& reactor)
        : ApplicationThread(token, logger, reactor, "TakingThread", ThreadID{1}, make_queue_config(), make_allocator_config("TakingPool"),
                            ApplicationThreadConfiguration{}) {}

    std::atomic<int64_t> bytes_taken{0};

  protected:
    void on_raw_socket_message(const EventMessage& message) override {
        const int64_t received = message.tail_position() + message.payload_size();
        const int64_t new_bytes = received - bytes_taken.load(std::memory_order_relaxed);
        if (new_bytes > 0) {
            commit_raw_bytes(message.connection_id(), new_bytes);
            bytes_taken.store(received, std::memory_order_release);
        }
    }

    void on_itc_message(const EventMessage& /*message*/) override {}
};

} // namespaces

// The reactor thread does not use the heap to read from a connection it accepted, however long the peer's address. The
// peer's address here is longer than the 15 characters that a string holds without the heap. 127.0.0.1 with a port of
// five digits is exactly 15, so a peer at that address would not show a copy being made.
TEST_F(TimerHeapUseIntegrationTest, ReadingFromAPeerWithALongAddressUsesNoHeapOnTheReactorThread) {
    constexpr int64_t raw_buffer_capacity = 65'536;
    configuration_.inactivity_check_interval_ = std::chrono::milliseconds(2);
    reactor_ = std::make_unique<Reactor>(configuration_, registry_, logger_.logger);
    reactor_->register_inbound_listener(NetworkEndpointConfiguration{"127.0.0.1", 0}, ThreadID{1}, ProtocolType{ProtocolType::RawBytes}, raw_buffer_capacity);
    auto taking = ApplicationThread::create<TakingThread>(logger_.logger, *reactor_);
    reactor_->register_thread(taking);
    reactor_thread_ = std::make_unique<ThreadWithJoinTimeout>([this] {
        count_for_this_thread = &allocations_on_the_reactor_thread;
        reactor_->run();
    });
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(60);
    while (!reactor_->is_initialized() && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }

    const int peer = ::socket(AF_INET, SOCK_STREAM, 0);
    ASSERT_NE(peer, -1);
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = ::inet_addr("127.100.100.100");
    ASSERT_EQ(::bind(peer, reinterpret_cast<const sockaddr*>(&address), sizeof(address)), 0);
    address.sin_addr.s_addr = ::inet_addr("127.0.0.1");
    address.sin_port = htons(reactor_->get_inbound_listener_port(0));
    ASSERT_EQ(::connect(peer, reinterpret_cast<const sockaddr*>(&address), sizeof(address)), 0);

    // One byte at a time, each sent once the one before it has been taken, so that each is a read of its own.
    int64_t sent = 0;
    while (sent < exchanges_before_counting + exchanges_counted && std::chrono::steady_clock::now() < deadline) {
        if (sent == exchanges_before_counting) {
            counting_switched_on.store(true);
        }
        ASSERT_EQ(::send(peer, "x", 1, MSG_NOSIGNAL), 1);
        ++sent;
        while (taking->bytes_taken.load(std::memory_order_acquire) < sent && std::chrono::steady_clock::now() < deadline) {
            std::this_thread::yield();
        }
    }
    counting_switched_on.store(false);
    ::close(peer);

    EXPECT_EQ(taking->bytes_taken.load(), exchanges_before_counting + exchanges_counted);
    EXPECT_EQ(allocations_on_the_reactor_thread.load(), 0) << "the reactor thread used the heap while it read from a peer";
}

} // namespaces

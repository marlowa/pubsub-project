// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <future>
#include <iostream>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <pthread.h>

#include <gtest/gtest.h>

#include <pubsub_itc_fw/AllocatorConfiguration.hpp>
#include <pubsub_itc_fw/ApplicationThread.hpp>
#include <pubsub_itc_fw/ApplicationThreadConfiguration.hpp>
#include <pubsub_itc_fw/BackoffWithYield.hpp>
#include <pubsub_itc_fw/ConnectionID.hpp>
#include <pubsub_itc_fw/EventType.hpp>
#include <pubsub_itc_fw/HighResolutionClock.hpp>
#include <pubsub_itc_fw/PreconditionAssertion.hpp>
#include <pubsub_itc_fw/QueueConfiguration.hpp>
#include <pubsub_itc_fw/QuillLogger.hpp>
#include <pubsub_itc_fw/Reactor.hpp>
#include <pubsub_itc_fw/ServiceRegistry.hpp>
#include <pubsub_itc_fw/ThreadID.hpp>
#include <pubsub_itc_fw/ThreadLifecycleState.hpp>
#include <pubsub_itc_fw/ThreadWithJoinTimeout.hpp>

#include <pubsub_itc_fw/EventMessage.hpp>
#include <pubsub_itc_fw/TimerID.hpp>
#include <pubsub_itc_fw/TimerType.hpp>
#include <pubsub_itc_fw/tests_common/LoggerWithSink.hpp>

using pubsub_itc_fw::tests_common::LoggerWithSink;
using namespace pubsub_itc_fw;

namespace {

// Helpers: QueueConfiguration, AllocatorConfiguration
// Note: the parameter values here are different from the helpers in TestConfigurations
QueueConfiguration make_queue_config() {
    QueueConfiguration configuration{};
    configuration.low_watermark = 1;
    configuration.high_watermark = 3;
    configuration.for_client_use = nullptr;
    configuration.gone_below_low_watermark_handler = nullptr;
    configuration.gone_above_high_watermark_handler = nullptr;
    return configuration;
}

AllocatorConfiguration make_allocator_config() {
    AllocatorConfiguration configuration{};
    configuration.pool_name = "ATestPool";
    configuration.objects_per_pool = 128;
    configuration.initial_pools = 1;
    configuration.expansion_threshold_hint = 0;
    configuration.handler_for_pool_exhausted = nullptr;
    configuration.handler_for_invalid_free = nullptr;
    configuration.handler_for_huge_pages_error = nullptr;
    configuration.use_huge_pages_flag = UseHugePagesFlag(UseHugePagesFlag::DoNotUseHugePages);
    configuration.context = nullptr;
    return configuration;
}

class ApplicationThreadTestEnv : public ::testing::Environment {
  public:
    LoggerWithSink* logger_with_sink = nullptr;
    Reactor* reactor = nullptr;

    void SetUp() override {
        // Create long-lived logger + sink
        logger_with_sink = new LoggerWithSink();
    }

    void TearDown() override {
        delete logger_with_sink;
    }
};

// Register this environment ONLY for this translation unit
// NOLINTNEXTLINE(cppcoreguidelines-avoid-non-const-global-variables) -- GoogleTest registers a test environment through a global
::testing::Environment* const app_thread_env = ::testing::AddGlobalTestEnvironment(new ApplicationThreadTestEnv());

ApplicationThreadTestEnv* env() {
    return dynamic_cast<ApplicationThreadTestEnv*>(app_thread_env);
}

class ApplicationThreadTest : public ::testing::Test {
  public:
    ApplicationThreadTest() : logger_with_sink_(*env()->logger_with_sink) {}

    void SetUp() override {
        logger_with_sink_.clear();
        reactor_configuration_.inactivity_check_interval_ = std::chrono::milliseconds(100);
        reactor_ = std::make_unique<Reactor>(reactor_configuration_, service_registry_, logger_with_sink_.logger);
        reactor_thread_.reset(); // not started yet
    }

    void TearDown() override {
        if (!reactor_->is_finished()) {
            reactor_->shutdown("Test End, forcing reactor shutdown");
        }
        if (reactor_thread_) {
            join_reactor_or_die(std::chrono::seconds(2));
        }
        reactor_.reset();
    }

    void join_reactor_or_die(std::chrono::milliseconds timeout) const {
        ASSERT_TRUE(reactor_thread_); // if this fails, it's a test bug

        if (!reactor_thread_->join_with_timeout(timeout)) {
            std::cerr << "FATAL: reactor thread did not join (timeout " << timeout.count() << " ms)\n";
            std::terminate();
        }
    }

    LoggerWithSink& logger_with_sink_;
    ReactorConfiguration reactor_configuration_;
    ServiceRegistry service_registry_;
    std::unique_ptr<Reactor> reactor_;
    std::unique_ptr<ThreadWithJoinTimeout> reactor_thread_;
};

// Test subclass of ApplicationThread
class TestThread : public ApplicationThread {
  public:
    ~TestThread() override = default;

    TestThread(ConstructorToken token, QuillLogger& logger, Reactor& reactor, const std::string& name, ThreadID id, const QueueConfiguration& queue_config,
               const AllocatorConfiguration& allocator_config)
        : ApplicationThread(token, logger, reactor, name, id, queue_config, allocator_config, ApplicationThreadConfiguration{}) {}

    void on_initial_event() override {
        last_processed_type.store(EventType(EventType::Initial), std::memory_order_release);
        processed_count.fetch_add(1, std::memory_order_release);
    }

    void on_app_ready_event() override {
        last_processed_type.store(EventType(EventType::AppReady), std::memory_order_release);
        processed_count.fetch_add(1, std::memory_order_release);
    }

    void on_itc_message([[maybe_unused]] const EventMessage& message) override {
        last_processed_type.store(EventType(EventType::InterthreadCommunication), std::memory_order_release);
        if (throw_on_message.load(std::memory_order_acquire)) {
            throw std::runtime_error("Test exception");
        }
        processed_count.fetch_add(1, std::memory_order_release);
    }

    void on_raw_socket_message([[maybe_unused]] const EventMessage& message) override {
        last_processed_type.store(EventType(EventType::RawSocketCommunication), std::memory_order_release);
    }

    void on_timer_event([[maybe_unused]] TimerID id) override {
        last_processed_type.store(EventType(EventType::Timer), std::memory_order_release);
        processed_count.fetch_add(1, std::memory_order_release);
    }

    std::atomic<int> processed_count{0};
    std::atomic<bool> throw_on_message{false};
    std::atomic<EventType> last_processed_type{EventType(EventType::None)};
};

// A thread that polls its empty queue before blocking. The window is a constructor argument so
// one test can compare a spinning thread against a blocking one under identical load.
class SpinningTestThread : public ApplicationThread {
  public:
    ~SpinningTestThread() override = default;

    SpinningTestThread(ConstructorToken token, QuillLogger& logger, Reactor& reactor, const std::string& name, ThreadID id,
                       const QueueConfiguration& queue_config, const AllocatorConfiguration& allocator_config, std::chrono::microseconds spin)
        : ApplicationThread(token, logger, reactor, name, id, queue_config, allocator_config, make_config(spin)) {}

    std::atomic<int> messages_seen{0};

    void on_initial_event() override {}
    void on_app_ready_event() override {}

    void on_itc_message([[maybe_unused]] const EventMessage& message) override {
        messages_seen.fetch_add(1, std::memory_order_release);
    }

  private:
    static ApplicationThreadConfiguration make_config(std::chrono::microseconds spin) {
        ApplicationThreadConfiguration configuration;
        configuration.spin_before_block = spin;
        return configuration;
    }
};

// A thread constructed with a configuration the test chooses, for the checks made on the buffer sizes.
class ConfiguredTestThread : public ApplicationThread {
  public:
    ~ConfiguredTestThread() override = default;

    ConfiguredTestThread(ConstructorToken token, QuillLogger& logger, Reactor& reactor, const std::string& name, ThreadID id,
                         const QueueConfiguration& queue_config, const AllocatorConfiguration& allocator_config,
                         const ApplicationThreadConfiguration& thread_config)
        : ApplicationThread(token, logger, reactor, name, id, queue_config, allocator_config, thread_config) {}

    void on_itc_message([[maybe_unused]] const EventMessage& message) override {}

    // send_pdu_payload is for the thread itself to call; this lets a test call it from outside.
    bool send_payload_for_test(const std::vector<uint8_t>& payload) {
        return send_pdu_payload(ConnectionID{}, 1, 0, payload.data(), payload.size());
    }
};

class TestThreadOneOffTimer : public TestThread {
  public:
    TestThreadOneOffTimer(ConstructorToken token, QuillLogger& logger, Reactor& reactor, const std::string& name, ThreadID id,
                          const QueueConfiguration& queue_config, const AllocatorConfiguration& allocator_config)
        : TestThread(token, logger, reactor, name, id, queue_config, allocator_config) {}

    void on_initial_event() override {
        TestThread::on_initial_event();
        start_timer(create_timer(TimerType(TimerType::SingleShot)), std::chrono::milliseconds(5));
    }
};

class TestThreadRecurringTimer : public TestThread {
  public:
    TestThreadRecurringTimer(ConstructorToken token, QuillLogger& logger, Reactor& reactor, const std::string& name, ThreadID id,
                             const QueueConfiguration& queue_config, const AllocatorConfiguration& allocator_config)
        : TestThread(token, logger, reactor, name, id, queue_config, allocator_config) {}

    void on_initial_event() override {
        TestThread::on_initial_event();
        start_timer(create_timer(TimerType(TimerType::Recurring)), std::chrono::milliseconds(5));
    }

    std::atomic<int>* counter{nullptr};
    void on_timer_event([[maybe_unused]] TimerID id) override {
        counter->fetch_add(1, std::memory_order_release);
    }
};

class TestThreadStopTimer : public TestThread {
  public:
    TestThreadStopTimer(ConstructorToken token, QuillLogger& logger, Reactor& reactor, const std::string& name, ThreadID id,
                        const QueueConfiguration& queue_config, const AllocatorConfiguration& allocator_config)
        : TestThread(token, logger, reactor, name, id, queue_config, allocator_config) {}

    void on_initial_event() override {
        TestThread::on_initial_event();
        tick_id_ = create_timer(TimerType(TimerType::Recurring));
        start_timer(tick_id_, std::chrono::milliseconds(5));
    }

    std::atomic<int>* counter{nullptr};
    void on_timer_event([[maybe_unused]] TimerID id) override {
        counter->fetch_add(1, std::memory_order_release);
    }

    void on_itc_message([[maybe_unused]] const EventMessage& message) override {
        stop_timer(tick_id_);
    }

  private:
    TimerID tick_id_{};
};

// Exposes ApplicationThread's protected base methods so their default
// (non-overridden) implementations can be exercised directly.
class BaseCallbackThread : public TestThread {
  public:
    using TestThread::TestThread;

    void invoke_on_connection_established(ConnectionID id) {
        ApplicationThread::on_connection_established(id);
    }

    void invoke_on_connection_failed(const std::string& reason) {
        ApplicationThread::on_connection_failed(reason);
    }

    void invoke_on_connection_lost(const ConnectionID& id, const std::string& reason) {
        ApplicationThread::on_connection_lost(id, reason);
    }

    void invoke_on_framework_pdu_message(const EventMessage& message) {
        ApplicationThread::on_framework_pdu_message(message);
    }

    void invoke_register_extra_thread(pthread_t id, const std::string& name) {
        register_extra_thread(id, name);
    }
};

class TestThreadNameTimer : public TestThread {
  public:
    std::atomic<bool> fired{false};
    TimerID scheduled_id{};
    TimerID fired_id{};
    TestThreadNameTimer(ConstructorToken token, QuillLogger& logger, Reactor& reactor, const std::string& name, ThreadID id,
                        const QueueConfiguration& queue_config, const AllocatorConfiguration& allocator_config)
        : TestThread(token, logger, reactor, name, id, queue_config, allocator_config) {}

    void on_initial_event() override {
        TestThread::on_initial_event();
        scheduled_id = create_timer(TimerType(TimerType::SingleShot));
        start_timer(scheduled_id, std::chrono::milliseconds(5));
    }

    void on_timer_event(TimerID id) override {
        fired_id = id;
        fired.store(true, std::memory_order_release);
    }
};

class TestThreadMultiTimer : public TestThread {
  public:
    std::atomic<int>* a{nullptr};
    std::atomic<int>* b{nullptr};

    TestThreadMultiTimer(ConstructorToken token, QuillLogger& logger, Reactor& reactor, const std::string& name, ThreadID id,
                         const QueueConfiguration& queue_config, const AllocatorConfiguration& allocator_config)
        : TestThread(token, logger, reactor, name, id, queue_config, allocator_config) {}

    void on_initial_event() override {
        TestThread::on_initial_event();
        a_id_ = create_timer(TimerType(TimerType::Recurring));
        b_id_ = create_timer(TimerType(TimerType::Recurring));
        start_timer(a_id_, std::chrono::milliseconds(5));
        start_timer(b_id_, std::chrono::milliseconds(7));
    }

    void on_timer_event(TimerID id) override {
        if (id == a_id_) {
            a->fetch_add(1);
        }
        if (id == b_id_) {
            b->fetch_add(1);
        }
    }

    void on_itc_message([[maybe_unused]] const EventMessage& message) override {
        stop_timer(a_id_);
        stop_timer(b_id_);
    }

  private:
    TimerID a_id_{};
    TimerID b_id_{};
};

} // un-named namespace

TEST_F(ApplicationThreadTest, GetThreadNameReturnsCorrectName) {
    auto thread = ApplicationThread::create<TestThread>(logger_with_sink_.logger, *reactor_, "GetThreadNameTest", ThreadID(123), make_queue_config(),
                                                        make_allocator_config());

    EXPECT_EQ(thread->get_thread_name(), "GetThreadNameTest");
}

TEST_F(ApplicationThreadTest, ThreadIDOfZeroReserved) {
    EXPECT_THROW(
        ApplicationThread::create<TestThread>(logger_with_sink_.logger, *reactor_, "TestThread", ThreadID(0), make_queue_config(), make_allocator_config()),
        PreconditionAssertion); // NOLINT(cppcoreguidelines-avoid-goto,hicpp-avoid-goto)
}

namespace {

// Creates a recurring timer while it initialises and tries to start it with no interval, keeping what it was told.
class NoIntervalThread : public TestThread {
  public:
    using TestThread::TestThread;

    std::atomic<bool> tried{false};
    std::string refusal;

    void on_initial_event() override {
        TestThread::on_initial_event();
        const TimerID id = create_timer(TimerType(TimerType::Recurring));
        try {
            start_timer(id, std::chrono::microseconds{0});
        } catch (const PreconditionAssertion& exception) {
            refusal = exception.what();
        }
        tried.store(true, std::memory_order_release);
    }
};

} // namespaces

TEST_F(ApplicationThreadTest, ARecurringTimerOfNoIntervalIsRefused) {
    auto thread = ApplicationThread::create<NoIntervalThread>(logger_with_sink_.logger, *reactor_, "NoIntervalTest", ThreadID(124), make_queue_config(),
                                                              make_allocator_config());
    reactor_->register_thread(thread);
    reactor_thread_ = std::make_unique<ThreadWithJoinTimeout>([this] { reactor_->run(); });
    for (int i = 0; i < 2000 && !thread->tried.load(std::memory_order_acquire); ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    ASSERT_TRUE(thread->tried.load(std::memory_order_acquire)) << "the thread never initialised";
    // The text is checked because other refusals throw the same exception.
    EXPECT_NE(thread->refusal.find("greater than zero"), std::string::npos) << "refusal: '" << thread->refusal << "'";
}

// TEST 1: Start and shutdown
// What: Verifies that the thread transitions to running and then cleanly
//       shuts down via ApplicationThread::shutdown.
// Why:  Confirms the basic lifecycle wiring (start + shutdown) is correct.
// How:  Start the thread, wait briefly, assert is_running() is true, then
//       call shutdown and assert is_running() is false.
TEST_F(ApplicationThreadTest, StartAndShutdown) {
    auto thread =
        ApplicationThread::create<TestThread>(logger_with_sink_.logger, *reactor_, "TestThread1", ThreadID(1), make_queue_config(), make_allocator_config());

    reactor_->register_thread(thread);
    reactor_thread_ = std::make_unique<ThreadWithJoinTimeout>([this] { reactor_->run(); });

    // Wait until Reactor has started the thread and it is Operational
    for (int i = 0; i < 5000 && thread->get_lifecycle_state().as_tag() < ThreadLifecycleState::Operational; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }

    thread->shutdown("normal");
    EXPECT_FALSE(thread->is_running());
}

// TEST 2: Message processing
// What: Ensures that messages enqueued to the thread's queue are eventually
//       processed by process_message.
// Why:  Validates the basic producer/consumer path and that the internal
//       run loop is actually draining the queue.
// How:  Start the thread, enqueue a single Initial event, wait, then
//       shutdown and assert processed_count >= 1.
TEST_F(ApplicationThreadTest, MessageProcessing) {
    auto thread = ApplicationThread::create<TestThread>(logger_with_sink_.logger, *reactor_, "TestThreadMessageProcessing", ThreadID(2), make_queue_config(),
                                                        make_allocator_config());

    // Start Reactor in background thread; it will start the thread for us.
    reactor_->register_thread(thread);
    reactor_thread_ = std::make_unique<ThreadWithJoinTimeout>([this] { reactor_->run(); });

    // Wait until Reactor has started the thread and it is Operational
    for (int i = 0; i < 5000 && thread->get_lifecycle_state().as_tag() < ThreadLifecycleState::Operational; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }

    thread->shutdown("done");

    EXPECT_GE(thread->processed_count.load(), 2); // init and appReady
}

// TEST 3: Pause/resume
// What: Verifies that pausing the thread prevents message processing until
//       resume is called.
// Why:  Confirms that the pause flag is honored by the run loop and that
//       messages are not lost but processed after resume.
// How:  Pause the thread, enqueue a message, assert processed_count == 0,
//       then resume, wait, and assert processed_count >= 1.
TEST_F(ApplicationThreadTest, PauseResume) {
    // Wrap the thread in a shared_ptr to ensure shared_from_this works
    auto thread =
        ApplicationThread::create<TestThread>(logger_with_sink_.logger, *reactor_, "TestThread2", ThreadID(1), make_queue_config(), make_allocator_config());

    reactor_->register_thread(thread);
    reactor_thread_ = std::make_unique<ThreadWithJoinTimeout>([this] { reactor_->run(); });

    // Wait until Reactor has started the thread and it is Operational
    for (int i = 0; i < 5000 && thread->get_lifecycle_state().as_tag() < ThreadLifecycleState::Operational; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }

    EXPECT_EQ(thread->processed_count.load(), 2); // init, appReady
    thread->pause();

    EventMessage message = EventMessage::create_itc_message(thread->get_thread_id(), nullptr, 0);
    thread->post_message(ThreadID(1), std::move(message));

    std::this_thread::sleep_for(std::chrono::milliseconds(20));

    thread->resume();

    // Give it time to process the queued message after resume
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    EXPECT_EQ(thread->processed_count.load(), 3); // init, appReady and ITC
    thread->shutdown("done");
}

// TEST 4: Exception triggers Reactor shutdown
// What: Ensures that an exception thrown from process_message causes the
//       Reactor to be shut down and the thread to stop running.
// Why:  This is the fatal-path contract: unhandled exceptions in the
//       application thread should trigger a Reactor shutdown.
// How:  Configure the TestThread to throw on message, enqueue a message,
//       wait, then assert that reactor is finished and !thread.is_running().
TEST_F(ApplicationThreadTest, ExceptionTriggersShutdown) {
    auto thread =
        ApplicationThread::create<TestThread>(logger_with_sink_.logger, *reactor_, "TestThread3", ThreadID(1), make_queue_config(), make_allocator_config());

    thread->throw_on_message.store(true, std::memory_order_release);

    reactor_->register_thread(thread);
    reactor_thread_ = std::make_unique<ThreadWithJoinTimeout>([this] { reactor_->run(); });

    // Wait until Reactor has started the thread and it is Operational
    for (int i = 0; i < 200 && thread->get_lifecycle_state().as_tag() < ThreadLifecycleState::Operational; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }

    // Post an ITC message that will cause the thread to throw
    EventMessage message = EventMessage::create_itc_message(thread->get_thread_id(), nullptr, 0);
    thread->post_message(ThreadID(1), std::move(message));

    // Wait until the message is processed (which will throw)
    for (int i = 0; i < 100 && thread->processed_count.load() == 0; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }

    EXPECT_GT(thread->processed_count.load(std::memory_order_acquire), 0);

    // Now wait for the reactor to observe shutdown
    for (int i = 0; i < 100 && !reactor_->is_finished(); ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }

    EXPECT_FALSE(thread->is_running());
    join_reactor_or_die(std::chrono::milliseconds(500));
}

// TEST 5: Queue shutdown behavior
// What: Verifies that once the queue is shut down, further messages are
//       dropped and not processed.
// Why:  Confirms the shutdown semantics of LockFreeMessageQueue and the
//       ApplicationThread wrapper around it.
// How:  Shutdown the thread, then enqueue a message and wait; assert that
//       processed_count remains 0.
TEST_F(ApplicationThreadTest, QueueShutdownDropsMessages) {
    auto thread =
        ApplicationThread::create<TestThread>(logger_with_sink_.logger, *reactor_, "TestThread4", ThreadID(1), make_queue_config(), make_allocator_config());

    reactor_->register_thread(thread);
    reactor_thread_ = std::make_unique<ThreadWithJoinTimeout>([this] { reactor_->run(); });

    // Wait until Reactor has started the thread and it is Operational
    for (int i = 0; i < 200 && thread->get_lifecycle_state().as_tag() < ThreadLifecycleState::Operational; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }

    std::this_thread::sleep_for(std::chrono::milliseconds(10));

    thread->shutdown("test");

    EventMessage message = EventMessage::create_itc_message(thread->get_thread_id(), nullptr, 0);
    thread->post_message(ThreadID(1), std::move(message));

    std::this_thread::sleep_for(std::chrono::milliseconds(20));

    EXPECT_EQ(thread->processed_count.load(), 2); // init and appReady counts only
}

// TEST 6: Timestamp semantics
// What: Checks that the timestamp setters/getters on ApplicationThread
//       behave as simple value holders.
// Why:  These timestamps are used for latency measurement; correctness
//       here avoids subtle timing bugs later.
// How:  Set start and finish timestamps and assert they are returned
//       unchanged by the getters.
TEST_F(ApplicationThreadTest, TimestampSemantics) {
    auto thread =
        ApplicationThread::create<TestThread>(logger_with_sink_.logger, *reactor_, "TestThread5", ThreadID(1), make_queue_config(), make_allocator_config());

    auto before = HighResolutionClock::now();
    thread->set_time_event_started(before);

    auto after = before + std::chrono::milliseconds(5);
    thread->set_time_event_finished(after);

    EXPECT_EQ(thread->get_time_event_started(), before);
    EXPECT_EQ(thread->get_time_event_finished(), after);
}

// What: The times an application thread records around each handler, written on one thread while
//       another reads them, as the reactor reads them once a second to find a stuck handler.
// Why:  BUG-0129. Held as plain members, the two times were written by the application thread and read
//       by the reactor thread with nothing to synchronise them, which is a data race and undefined
//       behaviour. Held as atomics, they are not.
// How:  One thread stores both times a hundred thousand times while this thread reads them. The test's
//       assertion only checks the reads saw increasing values; what it exists for is the ThreadSanitizer
//       build, which reports the race when the members are plain and nothing when they are atomic.
TEST_F(ApplicationThreadTest, HandlerTimesWrittenOnOneThreadAndReadOnAnotherAreNotARace) {
    auto thread =
        ApplicationThread::create<TestThread>(logger_with_sink_.logger, *reactor_, "TimesThread", ThreadID(1), make_queue_config(), make_allocator_config());

    constexpr int64_t writes = 100'000;
    const HighResolutionClock::time_point origin{};
    ThreadWithJoinTimeout writer([&thread, origin] {
        for (int64_t i = 1; i <= writes; ++i) {
            thread->set_time_event_started(origin + std::chrono::nanoseconds{i});
            thread->set_time_event_finished(origin + std::chrono::nanoseconds{i});
        }
    });

    HighResolutionClock::time_point last_seen = origin;
    bool went_backwards = false;
    while (thread->get_time_event_finished() < origin + std::chrono::nanoseconds{writes}) {
        const HighResolutionClock::time_point seen = thread->get_time_event_started();
        went_backwards = went_backwards || seen < last_seen;
        last_seen = seen;
    }
    ASSERT_TRUE(writer.join_with_timeout(std::chrono::seconds{30}));
    EXPECT_FALSE(went_backwards);
    EXPECT_EQ(thread->get_time_event_started(), origin + std::chrono::nanoseconds{writes});
}

// TEST 7: Logging verification
// What: Ensures that the ApplicationThread emits at least one log message
//       during its lifecycle (start/shutdown path).
// Why:  Confirms that the logger wiring is live and that logs are routed
//       to the configured TestSink.
// How:  Clear the sink, start and shutdown the thread, then assert that
//       at least one log record was captured and that it mentions "shutdown".
TEST_F(ApplicationThreadTest, LoggingVerification) {
    auto thread =
        ApplicationThread::create<TestThread>(logger_with_sink_.logger, *reactor_, "TestThread6", ThreadID(1), make_queue_config(), make_allocator_config());

    reactor_->register_thread(thread);
    reactor_thread_ = std::make_unique<ThreadWithJoinTimeout>([this] { reactor_->run(); });

    // Wait until Reactor has started the thread and it is Operational
    for (int i = 0; i < 200 && thread->get_lifecycle_state().as_tag() < ThreadLifecycleState::Operational; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }

    std::this_thread::sleep_for(std::chrono::milliseconds(10));

    thread->shutdown("shutdown log test");

    EXPECT_GE(logger_with_sink_.count(), 1);
    EXPECT_TRUE(logger_with_sink_.contains_message("shutdown log test"));
}

// TEST 8: Pause/resume under load
// What: Stress-tests pause/resume semantics under a burst of messages.
// Why:  Ensures that pausing under load does not lose messages and that
//       they are processed once the thread is resumed.
// How:  Pause the thread, enqueue many messages, assert no processing,
//       then resume, wait, and assert processed_count > 0.
TEST_F(ApplicationThreadTest, PauseResumeUnderLoad) {
    auto thread =
        ApplicationThread::create<TestThread>(logger_with_sink_.logger, *reactor_, "TestThread7", ThreadID(1), make_queue_config(), make_allocator_config());

    reactor_->register_thread(thread);
    reactor_thread_ = std::make_unique<ThreadWithJoinTimeout>([this] { reactor_->run(); });

    // Wait until Reactor has started the thread and it is Operational
    for (int i = 0; i < 200 && thread->get_lifecycle_state().as_tag() < ThreadLifecycleState::Operational; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }

    thread->pause();

    // Enqueue a burst of messages while paused
    for (int i = 0; i < 50; ++i) {
        EventMessage message = EventMessage::create_itc_message(thread->get_thread_id(), nullptr, 0);
        thread->post_message(ThreadID(1), std::move(message));
    }

    std::this_thread::sleep_for(std::chrono::milliseconds(30));

    // Should not have processed anything yet (other than init and appReady)
    EXPECT_EQ(thread->processed_count.load(), 2);

    thread->resume();
    std::this_thread::sleep_for(std::chrono::milliseconds(30));

    thread->shutdown("done");

    EXPECT_GT(thread->processed_count.load(), 2);
}

// TEST 9: Watermark transitions
// What: Verifies that the high/low watermark handlers are invoked exactly
//       once when the queue crosses the configured thresholds.
// Why:  Confirms the hysteresis semantics of LockFreeMessageQueue and that
//       ApplicationThread's queue wiring preserves them.
// How:  Install handlers that bump atomics, push enough messages to cross
//       the high watermark, then drain via shutdown and assert each handler
//       fired exactly once.
// TEST 9: Watermark transitions
// What: Verifies that the high/low watermark handlers are invoked exactly
//       once when the queue crosses the configured thresholds.
// Why:  Confirms the hysteresis semantics of LockFreeMessageQueue and that
//       ApplicationThread's queue wiring preserves them.
// How:  Pause the thread to prevent draining, enqueue messages to cross
//       the high watermark, then resume and wait for both watermarks to
//       fire using futures for deterministic synchronization.
TEST_F(ApplicationThreadTest, WatermarkTransitions) {
    QueueConfiguration qc = make_queue_config();
    qc.low_watermark = 1;
    qc.high_watermark = 3;

    std::atomic<int> high_triggered{0};
    std::atomic<int> low_triggered{0};

    // Synchronization primitives for deterministic waiting
    std::atomic<bool> high_fired{false};
    std::atomic<bool> low_fired{false};
    std::promise<void> high_promise;
    std::promise<void> low_promise;
    auto high_future = high_promise.get_future();
    auto low_future = low_promise.get_future();

    // Handlers now signal via promises when they fire
    qc.gone_above_high_watermark_handler = [&](void*) {
        high_triggered.fetch_add(1, std::memory_order_release);
        // Only set promise once to avoid multiple set_value() calls
        if (!high_fired.exchange(true, std::memory_order_acq_rel)) {
            high_promise.set_value();
        }
    };

    qc.gone_below_low_watermark_handler = [&](void*) {
        low_triggered.fetch_add(1, std::memory_order_release);
        // Only set promise once
        if (!low_fired.exchange(true, std::memory_order_acq_rel)) {
            low_promise.set_value();
        }
    };

    auto thread = ApplicationThread::create<TestThread>(logger_with_sink_.logger, *reactor_, "TestThread8", ThreadID(1), qc, make_allocator_config());

    reactor_->register_thread(thread);
    reactor_thread_ = std::make_unique<ThreadWithJoinTimeout>([this] { reactor_->run(); });

    // Wait until Reactor has started the thread and it is Operational
    for (int i = 0; i < 200 && thread->get_lifecycle_state().as_tag() < ThreadLifecycleState::Operational; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }

    std::this_thread::sleep_for(std::chrono::milliseconds(10));

    // CRITICAL: Pause the thread to prevent it from draining the queue
    // while we're enqueuing messages. This ensures the queue will actually
    // reach the high watermark.
    thread->pause();

    // Enqueue 4 messages while paused (high watermark is 3)
    for (int i = 0; i < 4; ++i) {
        EventMessage message = EventMessage::create_itc_message(thread->get_thread_id(), nullptr, 0);
        thread->post_message(ThreadID(1), std::move(message));
    }

    // Give a moment for the enqueue operations to complete
    std::this_thread::sleep_for(std::chrono::milliseconds(5));

    // Resume thread so it can process messages and trigger watermarks
    thread->resume();

    // Wait for high watermark handler to fire (timeout after 1 second)
    auto high_status = high_future.wait_for(std::chrono::seconds(1));
    ASSERT_EQ(high_status, std::future_status::ready) << "High watermark handler did not fire within timeout";

    // Wait for low watermark handler to fire (timeout after 1 second)
    auto low_status = low_future.wait_for(std::chrono::seconds(1));
    ASSERT_EQ(low_status, std::future_status::ready) << "Low watermark handler did not fire within timeout";

    // Clean shutdown
    thread->shutdown("done");

    // Verify each handler fired exactly once
    EXPECT_EQ(high_triggered.load(), 1);
    EXPECT_EQ(low_triggered.load(), 1);
}

// TEST 10: Exception logging contains thread metadata
// What: Ensures that when an exception occurs in the thread, the log
//       message includes both the thread name and thread ID.
// Why:  This is critical for diagnosing failures in production; logs
//       must carry enough metadata to identify the failing thread.
// How:  Force an exception, then scan TestSink::records() for a message
//       containing "MetaThread" and "[42]".
TEST_F(ApplicationThreadTest, ExceptionLoggingContainsThreadMetadata) {
    auto thread =
        ApplicationThread::create<TestThread>(logger_with_sink_.logger, *reactor_, "TestThread9", ThreadID(1), make_queue_config(), make_allocator_config());

    thread->throw_on_message.store(true, std::memory_order_release);

    reactor_->register_thread(thread);
    reactor_thread_ = std::make_unique<ThreadWithJoinTimeout>([this] { reactor_->run(); });

    // Wait until Reactor is initialised which means the thread has received appReady
    for (int i = 0; i < 200 && !reactor_->is_initialized(); ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }

    EventMessage message = EventMessage::create_itc_message(thread->get_thread_id(), nullptr, 0);
    thread->post_message(ThreadID(1), std::move(message));

    // 1. Wait until the message is processed (which will then throw)
    for (int i = 0; i < 100 && thread->processed_count.load(std::memory_order_acquire) == 0; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    EXPECT_GT(thread->processed_count.load(std::memory_order_acquire), 0);

    // 2. Wait until the reactor has shut down (exception handler finished)
    std::this_thread::sleep_for(reactor_configuration_.inactivity_check_interval_);
    EXPECT_TRUE(reactor_->is_finished());

    // 3. Wait until everything logged so far has been delivered to the sink
    logger_with_sink_.logger.flush();

    const std::vector<std::string> records = logger_with_sink_.records();
    ASSERT_FALSE(records.empty());

    bool found = false;
    for (const auto& rec : records) {
        const auto& message_text = rec;
        if (message_text.find("TestThread9") != std::string::npos && message_text.find('1') != std::string::npos) {
            found = true;
            break;
        }
    }

    EXPECT_TRUE(found) << "No log record contained both thread name and ID";
}

// TEST 11: Message ordering preserved
// What: Checks that messages are processed in FIFO order by the thread's
//       queue and run loop.
// Why:  Ordering guarantees are important for many application-level
//       protocols; this test gives a basic sanity check.
// How:  Enqueue three events with distinct types and assert that the last
//       processed type is the last one enqueued.
TEST_F(ApplicationThreadTest, MessageOrderingPreserved) {
    auto thread =
        ApplicationThread::create<TestThread>(logger_with_sink_.logger, *reactor_, "TestThread10", ThreadID(10), make_queue_config(), make_allocator_config());

    thread->throw_on_message.store(false, std::memory_order_release); // ensure that we don't throw when ITC message rcvd

    reactor_->register_thread(thread);
    reactor_thread_ = std::make_unique<ThreadWithJoinTimeout>([this] { reactor_->run(); });

    // Wait until Reactor has started the thread and it is Operational
    for (int i = 0; i < 200 && thread->get_lifecycle_state().as_tag() < ThreadLifecycleState::Operational; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }

    // Enqueue 2 messages which should both be processed.
    EventMessage m1 = EventMessage::create_itc_message(ThreadID(1), nullptr, 0);
    EventMessage m2 = EventMessage::create_raw_socket_message(ConnectionID{}, nullptr, 0, 0, {});
    thread->post_message(ThreadID(10), std::move(m1));
    thread->post_message(ThreadID(10), std::move(m2));

    for (int i = 0; i < 200 && thread->processed_count.load() < 4; ++i) { // init, appReady and the 2 above
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }

    thread->shutdown("done");

    EXPECT_EQ(thread->last_processed_type.load(std::memory_order_acquire), EventType(EventType::RawSocketCommunication));
}

#if 0
// We might have to remove this test, quill seems too sensitive.
// TEST 12: Logger isolation across threads
// What: Ensures that two ApplicationThread instances using different
//       QuillLogger instances do not leak logs into each other's sinks.
// Why:  Confirms logger isolation and that the logging backend respects
//       the configured sinks per logger.
// How:  Create two loggers + sinks, run two threads, shutdown with
//       different reasons, and assert each sink only contains its own
//       shutdown reason.
TEST_F(ApplicationThreadTest, LoggerIsolationAcrossThreads)
{
    auto logger1 = std::make_unique<LoggerWithSink>();
    auto logger2 = std::make_unique<LoggerWithSink>();

    logger1->clear();
    logger2->clear();

    ReactorConfiguration configuration{};
    Reactor reactor(configuration, logger1->logger);

    auto t1 = std::make_shared<TestThread>(logger1->logger,
                      *reactor_, "TestThread101", ThreadID(1),
                      make_queue_config(), make_allocator_config());
    auto t2 = std::make_shared<TestThread>(logger2->logger,
                      *reactor_, "TestThread102", ThreadID(2),
                      make_queue_config(), make_allocator_config());

    // Run local Reactor in background so we don't block the test
    ThreadWithJoinTimeout reactor_thread([&] {
        reactor.register_thread(t1);
        reactor.register_thread(t2);
        reactor.run();
    });

    // Wait until Reactor has started the threads and they are Operational
    for (int i = 0; i < 200 &&
                    t1->get_lifecycle_state().as_tag() < ThreadLifecycleState::Operational &&
                    t2->get_lifecycle_state().as_tag() < ThreadLifecycleState::Operational; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }

    t1->shutdown("one");
    t2->shutdown("two");

    EXPECT_GT(logger1->count(), 0);
    EXPECT_GT(logger2->count(), 0);

    EXPECT_TRUE(logger1->contains_message("one"));
    EXPECT_TRUE(logger2->contains_message("two"));

    EXPECT_FALSE(logger1->contains_message("two"));
    EXPECT_FALSE(logger2->contains_message("one"));
}
#endif

TEST_F(ApplicationThreadTest, DoubleStartThrowsException) {
    auto thread =
        ApplicationThread::create<TestThread>(logger_with_sink_.logger, *reactor_, "TestThread11", ThreadID(1), make_queue_config(), make_allocator_config());

    reactor_->register_thread(thread);
    reactor_thread_ = std::make_unique<ThreadWithJoinTimeout>([this] { reactor_->run(); });

    // Wait until Reactor has started the thread and it is Operational
    for (int i = 0; i < 200 && thread->get_lifecycle_state().as_tag() < ThreadLifecycleState::Operational; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }

    // What: Verifies that calling start() twice throws PreconditionAssertion
    // Why:  Prevents undefined behavior from multiple thread starts
    // How:  Start thread, then attempt to start again

    EXPECT_THROW(thread->start(), PreconditionAssertion); // NOLINT(cppcoreguidelines-avoid-goto,hicpp-avoid-goto)
    thread->shutdown("done");
}

TEST_F(ApplicationThreadTest, ShutdownBeforeStartIsGraceful) {
    // What: Verifies that calling shutdown() on a never-started thread is safe
    // Why:  Edge case handling - cleanup without initialization
    // How:  Create thread, call shutdown without start

    auto thread =
        ApplicationThread::create<TestThread>(logger_with_sink_.logger, *reactor_, "TestThread12", ThreadID(1), make_queue_config(), make_allocator_config());

    // Should not crash or hang
    EXPECT_NO_THROW(thread->shutdown("never started")); // NOLINT(cppcoreguidelines-avoid-goto,hicpp-avoid-goto)
    EXPECT_FALSE(thread->is_running());
}

TEST_F(ApplicationThreadTest, JoinWithTimeoutSucceeds) {
    // What: Verifies join_with_timeout returns true when thread finishes
    // Why:  Tests the join mechanism works correctly

    auto thread =
        ApplicationThread::create<TestThread>(logger_with_sink_.logger, *reactor_, "TestThread13", ThreadID(1), make_queue_config(), make_allocator_config());

    thread->throw_on_message.store(true, std::memory_order_release);

    reactor_->register_thread(thread);
    reactor_thread_ = std::make_unique<ThreadWithJoinTimeout>([this] { reactor_->run(); });

    // Wait until Reactor has started the thread and it is Operational
    for (int i = 0; i < 200 && thread->get_lifecycle_state().as_tag() < ThreadLifecycleState::Operational; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }

    thread->shutdown("test");

    // Thread should finish quickly
    const bool joined = thread->join_with_timeout(std::chrono::milliseconds(500));
    EXPECT_TRUE(joined);
}

TEST_F(ApplicationThreadTest, JoinWithTimeoutBeforeStartReturnsFalse) {
    // What: Verifies join_with_timeout returns false when thread never started
    // Why:  Edge case - joining a thread that doesn't exist

    auto thread =
        ApplicationThread::create<TestThread>(logger_with_sink_.logger, *reactor_, "TestThread14", ThreadID(1), make_queue_config(), make_allocator_config());

    // Should return false immediately
    const bool joined = thread->join_with_timeout(std::chrono::milliseconds(100));
    EXPECT_FALSE(joined);
}

TEST_F(ApplicationThreadTest, TimestampGettersAndSetters) {
    // What: Verifies timestamp tracking functionality
    // Why:  These are used for latency measurement in production

    auto thread =
        ApplicationThread::create<TestThread>(logger_with_sink_.logger, *reactor_, "TestThread15", ThreadID(1), make_queue_config(), make_allocator_config());

    auto now = HighResolutionClock::now();
    auto later = now + std::chrono::milliseconds(100);

    thread->set_time_event_started(now);
    thread->set_time_event_finished(later);

    EXPECT_EQ(thread->get_time_event_started(), now);
    EXPECT_EQ(thread->get_time_event_finished(), later);
}

TEST_F(ApplicationThreadTest, InitialEventFlagTracking) {
    // What: Verifies has_processed_initial_event flag works
    // Why:  Used for initialization sequencing in production

    auto thread =
        ApplicationThread::create<TestThread>(logger_with_sink_.logger, *reactor_, "TestThread16", ThreadID(1), make_queue_config(), make_allocator_config());

    EXPECT_FALSE(thread->has_processed_initial());

    thread->set_lifecycle_state(ThreadLifecycleState::InitialProcessed);

    EXPECT_TRUE(thread->has_processed_initial());
}

TEST_F(ApplicationThreadTest, ThreadNameAndIDGetters) {
    // What: Verifies thread metadata is correctly stored and retrieved
    // Why:  Critical for debugging and logging

    const std::string expected_name = "MyTestThread";
    const ThreadID expected_id(123);

    auto thread =
        ApplicationThread::create<TestThread>(logger_with_sink_.logger, *reactor_, expected_name, expected_id, make_queue_config(), make_allocator_config());

    EXPECT_EQ(thread->get_thread_name(), expected_name);
    EXPECT_EQ(thread->get_thread_id(), expected_id);
}

TEST_F(ApplicationThreadTest, MultiplePauseResumeCycles) {
    // What: Verifies pause/resume can be called multiple times
    // Why:  Tests state machine robustness

    auto thread = ApplicationThread::create<TestThread>(logger_with_sink_.logger, *reactor_, "TestThreadMessageProcessing", ThreadID(3), make_queue_config(),
                                                        make_allocator_config());

    reactor_->register_thread(thread);
    reactor_thread_ = std::make_unique<ThreadWithJoinTimeout>([this] { reactor_->run(); });

    // Wait until Reactor has started the thread and it is Operational
    for (int i = 0; i < 200 && thread->get_lifecycle_state().as_tag() < ThreadLifecycleState::Operational; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }

    // Cycle 1
    thread->pause();
    EventMessage message1 = EventMessage::create_itc_message(thread->get_thread_id(), nullptr, 0);
    thread->post_message(ThreadID(3), std::move(message1));
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
    EXPECT_EQ(thread->processed_count.load(), 2); // includes init and appReady

    thread->resume();
    // Wait for processing
    for (int i = 0; i < 100 && thread->processed_count.load() == 2; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }

    EXPECT_EQ(thread->processed_count.load(), 3); // ITC message picked up

    // Cycle 2
    thread->pause();
    EventMessage message2 = EventMessage::create_itc_message(thread->get_thread_id(), nullptr, 0);
    thread->post_message(ThreadID(3), std::move(message2));
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
    EXPECT_EQ(thread->processed_count.load(), 3); // Still 1 ITC

    thread->resume();
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    EXPECT_EQ(thread->processed_count.load(), 4);

    thread->shutdown("done");
}

TEST_F(ApplicationThreadTest, ExceptionTriggersReactorShutdown) {
    // What: Verifies that reactor.shutdown() is called when exception occurs
    // Why:  Critical contract - unhandled exception is fatal

    auto thread =
        ApplicationThread::create<TestThread>(logger_with_sink_.logger, *reactor_, "TestThread18", ThreadID(18), make_queue_config(), make_allocator_config());

    thread->throw_on_message.store(true);

    reactor_->register_thread(thread);
    reactor_thread_ = std::make_unique<ThreadWithJoinTimeout>([this] { reactor_->run(); });

    // Wait until Reactor has started the thread and it is Operational
    for (int i = 0; i < 200 && thread->get_lifecycle_state().as_tag() < ThreadLifecycleState::Operational; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }

    EventMessage message = EventMessage::create_itc_message(thread->get_thread_id(), nullptr, 0);
    thread->post_message(ThreadID(18), std::move(message));

    // Wait until the reactor has actually shut down
    for (int i = 0; i < 100 && !reactor_->is_finished(); ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }

    // Exception is thrown such that count is not incremented.
    EXPECT_EQ(thread->processed_count.load(std::memory_order_acquire), 2); // only init and appReady

    // Verify reactor's shutdown was called
    EXPECT_TRUE(reactor_->is_finished());
    EXPECT_FALSE(thread->is_running());
}

TEST_F(ApplicationThreadTest, InterThreadRoutingDeliversMessage) {
    const QueueConfiguration qc = make_queue_config();
    const AllocatorConfiguration ac = make_allocator_config();

    auto thread_a = ApplicationThread::create<TestThread>(logger_with_sink_.logger, *reactor_, "ThreadA", ThreadID(1), qc, ac);
    auto thread_b = ApplicationThread::create<TestThread>(logger_with_sink_.logger, *reactor_, "ThreadB", ThreadID(2), qc, ac);

    reactor_->register_thread(thread_a);
    reactor_->register_thread(thread_b);
    reactor_thread_ = std::make_unique<ThreadWithJoinTimeout>([this] { reactor_->run(); });

    // Wait until Reactor has started the threads and they are Operational
#ifdef USING_VALGRIND
    const int max_waits = 5000; // ThreadSanitizer and Valgrind builds start many times more slowly
#else
    const int max_waits = 200;
#endif
    for (int i = 0; i < max_waits && (thread_a->get_lifecycle_state().as_tag() < ThreadLifecycleState::Operational ||
                                      thread_b->get_lifecycle_state().as_tag() < ThreadLifecycleState::Operational || !reactor_->is_initialized());
         ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }

    // Send an ITC message from A -> B
    EventMessage message = EventMessage::create_itc_message(thread_a->get_thread_id(), nullptr, 0);
    thread_a->post_message(ThreadID(2), std::move(message));

    // Wait for B to process the message
    {
        BackoffWithYield backoff;
        while (thread_b->last_processed_type.load(std::memory_order_acquire) != EventType(EventType::InterthreadCommunication)) {
            backoff.pause();
        }
    }

    EXPECT_EQ(thread_b->last_processed_type.load(std::memory_order_acquire), EventType(EventType::InterthreadCommunication));
}

TEST_F(ApplicationThreadTest, OneOffTimerFiresOnce) {
    auto thread = ApplicationThread::create<TestThreadOneOffTimer>(logger_with_sink_.logger, *reactor_, "TimerThread", ThreadID(1), make_queue_config(),
                                                                   make_allocator_config());

    reactor_->register_thread(thread);
    reactor_thread_ = std::make_unique<ThreadWithJoinTimeout>([this] { reactor_->run(); });

    // Wait until Reactor has started the thread and it is Operational
    // This will start the timer inside the init event handler.
    for (int i = 0; i < 200 && thread->get_lifecycle_state().as_tag() < ThreadLifecycleState::Operational; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }

    // Wait for the timer to fire
    for (int i = 0; i < 200 && thread->last_processed_type.load() != EventType(EventType::Timer); ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }

    thread->shutdown("done");

    EXPECT_EQ(thread->last_processed_type.load(), EventType(EventType::Timer));
}

TEST_F(ApplicationThreadTest, RecurringTimerFiresMultipleTimes) {
    std::atomic<int> count{0};

    auto cthread = ApplicationThread::create<TestThreadRecurringTimer>(logger_with_sink_.logger, *reactor_, "TimerThread1", ThreadID(1), make_queue_config(),
                                                                       make_allocator_config());
    cthread->counter = &count;

    reactor_->register_thread(cthread);
    reactor_thread_ = std::make_unique<ThreadWithJoinTimeout>([this] { reactor_->run(); });

    // Wait until Reactor has started the thread and it is Operational
    // This will start the timer.
    for (int i = 0; i < 200 && cthread->get_lifecycle_state().as_tag() < ThreadLifecycleState::Operational; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }

    // Wait for several rings
    for (int i = 0; i < 200 && count.load() < 3; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }

    cthread->shutdown("done");

    EXPECT_GE(count.load(), 3);
}

TEST_F(ApplicationThreadTest, StoppingATimerStopsItsEvents) {
    std::atomic<int> count{0};

    auto cthread = ApplicationThread::create<TestThreadStopTimer>(logger_with_sink_.logger, *reactor_, "TimerThread", ThreadID(1), make_queue_config(),
                                                                  make_allocator_config());
    cthread->counter = &count;

    reactor_->register_thread(cthread);
    reactor_thread_ = std::make_unique<ThreadWithJoinTimeout>([this] { reactor_->run(); });

    // Wait until Reactor has started the thread and it is Operational
    // This will start the timer
    for (int i = 0; i < 200 && cthread->get_lifecycle_state().as_tag() < ThreadLifecycleState::Operational; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }

    // Wait for at least one ring
    for (int i = 0; i < 200 && count.load() == 0; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }

    // send an ITC message to cancel timer (note we are sending as if from and to are the same)
    EventMessage message = EventMessage::create_itc_message(cthread->get_thread_id(), nullptr, 0);
    cthread->post_message(ThreadID(1), std::move(message));

    const int after_cancel = count.load();

    // Wait a bit longer -- count should not increase
    std::this_thread::sleep_for(std::chrono::milliseconds(50));

    cthread->shutdown("done");

    EXPECT_EQ(count.load(), after_cancel);
}

TEST_F(ApplicationThreadTest, TimerIdMapping) {
    auto thread = ApplicationThread::create<TestThreadNameTimer>(logger_with_sink_.logger, *reactor_, "TimerThread", ThreadID(1), make_queue_config(),
                                                                 make_allocator_config());

    reactor_->register_thread(thread);
    reactor_thread_ = std::make_unique<ThreadWithJoinTimeout>([this] { reactor_->run(); });

    // Wait until Operational
    // This will start the timer
    for (int i = 0; i < 200 && thread->get_lifecycle_state().as_tag() < ThreadLifecycleState::Operational; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }

    for (int i = 0; i < 200 && !thread->fired.load(std::memory_order_acquire); ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }

    thread->shutdown("done");
    EXPECT_TRUE(thread->fired.load(std::memory_order_acquire));
    EXPECT_EQ(thread->fired_id, thread->scheduled_id);
    EXPECT_TRUE(thread->scheduled_id.is_valid());
}

TEST_F(ApplicationThreadTest, MultipleTimersIndependent) {
    std::atomic<int> a_count{0};
    std::atomic<int> b_count{0};

    auto thread =
        ApplicationThread::create<TestThread>(logger_with_sink_.logger, *reactor_, "TimerThread1", ThreadID(1), make_queue_config(), make_allocator_config());

    auto mthread = ApplicationThread::create<TestThreadMultiTimer>(logger_with_sink_.logger, *reactor_, "TimerThread2", ThreadID(2), make_queue_config(),
                                                                   make_allocator_config());
    mthread->a = &a_count;
    mthread->b = &b_count;

    reactor_->register_thread(thread);
    reactor_->register_thread(mthread);
    reactor_thread_ = std::make_unique<ThreadWithJoinTimeout>([this] { reactor_->run(); });

    // Wait until Reactor is initialized
    // This will start both timers.
    for (int i = 0; i < 200 && !reactor_->is_initialized(); ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }

#ifdef USING_VALGRIND
    const int max_iterations = 3000; // ~3 seconds
#else
    const int max_iterations = 300; // ~300 ms
#endif
    for (int i = 0; i < max_iterations && (a_count.load() < 2 || b_count.load() < 2); ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }

    // Post ITC message to cancel the timers.
    EventMessage message = EventMessage::create_itc_message(thread->get_thread_id(), nullptr, 0);
    mthread->post_message(ThreadID(1), std::move(message));

    mthread->shutdown("done");
    EXPECT_GE(a_count.load(), 2);
    EXPECT_GE(b_count.load(), 2);
}

TEST_F(ApplicationThreadTest, CreatingTimerFromWrongThreadThrows) {
    auto thread =
        ApplicationThread::create<TestThread>(logger_with_sink_.logger, *reactor_, "TestThread1", ThreadID(1), make_queue_config(), make_allocator_config());

    reactor_->register_thread(thread);
    reactor_thread_ = std::make_unique<ThreadWithJoinTimeout>([this] { reactor_->run(); });

    // Wait until Reactor has started the thread and it is Operational
    for (int i = 0; i < 200 && thread->get_lifecycle_state().as_tag() < ThreadLifecycleState::Operational; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }

    EXPECT_THROW(static_cast<void>(thread->create_timer(TimerType(TimerType::SingleShot))),
                 PreconditionAssertion); // NOLINT(cppcoreguidelines-avoid-goto,hicpp-avoid-goto)
}

struct DefaultHandlerProbe : public ApplicationThread {
    using ApplicationThread::ApplicationThread;
    // Override the one pure virtual
    void on_itc_message([[maybe_unused]] const EventMessage& event_message) override {}

    using ApplicationThread::on_app_ready_event;
    using ApplicationThread::on_initial_event;
    using ApplicationThread::on_pubsub_message;
    using ApplicationThread::on_raw_socket_message;
    using ApplicationThread::on_termination_event;
    using ApplicationThread::on_timer_event;
};

TEST_F(ApplicationThreadTest, DefaultHandlersAreCallableAndNoop) {
    auto t = ApplicationThread::create<DefaultHandlerProbe>(logger_with_sink_.logger, *reactor_, "DefaultHandlerProbe", ThreadID(999), make_queue_config(),
                                                            make_allocator_config(), ApplicationThreadConfiguration{});

    // Call each default handler once
    t->on_initial_event();
    t->on_app_ready_event();
    t->on_termination_event("reason");
    t->on_timer_event(TimerID{});
    t->on_pubsub_message(EventMessage::create_pubsub_message(nullptr, 0, 0, 0));
    t->on_raw_socket_message(EventMessage::create_raw_socket_message(ConnectionID{}, nullptr, 0, 0, {}));
}

// Timer-deferral ordering tests (prioritise_data_over_timers)

namespace {

// Thread that arms a short timer in on_initial_event(), then blocks waiting
// for the test to enqueue an ITC event and signal "go".  Records every Timer
// and ITC event in arrival order so tests can assert processing sequence.
// Thread that arms a short timer in on_app_ready_event(), then blocks waiting
// for the test to enqueue an ITC event and signal "go".  Blocking in
// on_app_ready_event() (not on_initial_event()) is important: the reactor sets
// ThreadLifecycleState::Operational AFTER on_app_ready_event() returns, so the
// ITC message must arrive in the queue AFTER on_app_ready_event() unblocks to
// avoid the "non-reactor event before Operational" precondition check.
class TimerPriorityThread : public ApplicationThread {
  public:
    explicit TimerPriorityThread(ConstructorToken token, QuillLogger& logger, Reactor& reactor, const std::string& name, ThreadID id,
                                 const QueueConfiguration& queue_config, const AllocatorConfiguration& allocator_config, bool prioritise)
        : ApplicationThread(token, logger, reactor, name, id, queue_config, allocator_config, ApplicationThreadConfiguration{}), prioritise_(prioritise) {}

    bool prioritise_data_over_timers() const override {
        return prioritise_;
    }

    void on_app_ready_event() override {
        // Arm a short timer then block.  The test waits for ready_future_, sleeps
        // to let the timer fire, enqueues an ITC, then signals go_promise_.
        // Both Timer and ITC land in the queue while the thread is blocked here.
        // When go_future_ returns, on_app_ready_event() returns, the reactor sets
        // Operational, and the drain loop finds Timer + ITC in the queue.
        start_timer(create_timer(TimerType(TimerType::SingleShot)), std::chrono::milliseconds(10));
        ready_promise_.set_value();
        go_future_.wait();
    }

    void on_timer_event([[maybe_unused]] TimerID id) override {
        const std::lock_guard<std::mutex> lock(mutex_);
        events_.emplace_back(EventType::Timer);
        done_.fetch_add(1, std::memory_order_release);
    }

    void on_itc_message([[maybe_unused]] const EventMessage& message) override {
        const std::lock_guard<std::mutex> lock(mutex_);
        events_.emplace_back(EventType::InterthreadCommunication);
        done_.fetch_add(1, std::memory_order_release);
    }

    std::vector<EventType> recorded_events() {
        const std::lock_guard<std::mutex> lock(mutex_);
        return events_;
    }

    std::atomic<int> done_{0};
    std::promise<void> go_promise_;
    std::future<void> go_future_{go_promise_.get_future()};
    std::promise<void> ready_promise_;
    std::future<void> ready_future_{ready_promise_.get_future()};

  private:
    bool prioritise_;
    std::mutex mutex_;
    std::vector<EventType> events_;
};

} // namespaces

// What: With prioritise_data_over_timers()=true, an ITC event enqueued AFTER
//       a Timer event is processed BEFORE the Timer within the same drain cycle.
// Why:  Proves that SequencerThread (which overrides to return true) will always
//       handle WalAck/ER PDUs before heartbeat or snapshot timers that happened
//       to land in the same epoll_wait wakeup, removing timer-induced jitter
//       from the WAL acknowledgement path.
// How:  Block the thread in on_initial_event() after arming a 10ms timer.
//       Wait 30ms (timer fires, reactor enqueues Timer event).
//       Enqueue an ITC event (arrives after Timer in queue).
//       Release the thread - it drains both from the queue.
//       Assert ITC is recorded before Timer.
TEST_F(ApplicationThreadTest, PrioritisesDataOverTimers) {
    auto thread = ApplicationThread::create<TimerPriorityThread>(logger_with_sink_.logger, *reactor_, "PriorityThread", ThreadID(1), make_queue_config(),
                                                                 make_allocator_config(), true);
    reactor_->register_thread(thread);
    reactor_thread_ = std::make_unique<ThreadWithJoinTimeout>([this] { reactor_->run(); });

    // Wait until on_app_ready_event() has armed the timer and is blocking.
    thread->ready_future_.wait();

    // Sleep long enough for the reactor to fire the timerfd and enqueue the Timer event.
    std::this_thread::sleep_for(std::chrono::milliseconds(30));

    // Enqueue an ITC event - arrives AFTER the Timer event in the queue.
    thread->enqueue(EventMessage::create_itc_message(ThreadID(99), nullptr, 0));

    // Unblock on_initial_event(); thread will now drain both events.
    thread->go_promise_.set_value();

    // Wait for both events to be processed.
    for (int i = 0; i < 2000 && thread->done_.load(std::memory_order_acquire) < 2; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }

    reactor_->shutdown("done");
    join_reactor_or_die(std::chrono::seconds(2));

    auto events = thread->recorded_events();
    ASSERT_GE(static_cast<int>(events.size()), 2) << "Expected at least Timer and ITC events";

    auto itc_position = std::find(events.begin(), events.end(), EventType(EventType::InterthreadCommunication));
    auto timer_position = std::find(events.begin(), events.end(), EventType(EventType::Timer));
    ASSERT_NE(itc_position, events.end()) << "ITC event was never processed";
    ASSERT_NE(timer_position, events.end()) << "Timer event was never processed";
    EXPECT_LT(itc_position, timer_position) << "Expected ITC (data) to be processed before Timer when prioritise_data_over_timers=true";
}

// Note: a companion test verifying FIFO ordering without prioritisation was
// considered but is inherently racy. Whether the Timer event arrives in the
// queue before the ITC event depends on how quickly the reactor processes the
// StartTimer command, which is not deterministic under scheduler load. The
// positive PrioritisesDataOverTimers test above is sufficient to prove the
// deferral mechanism works.

// Base-class default methods (exercised without a running thread)

TEST_F(ApplicationThreadTest, BaseConnectionCallbacksAreSafeNoOps) {
    auto thread = ApplicationThread::create<BaseCallbackThread>(logger_with_sink_.logger, *reactor_, "BaseCallbacks", ThreadID(60), make_queue_config(),
                                                                make_allocator_config());

    thread->invoke_on_connection_established(ConnectionID{7, "svc"});
    thread->invoke_on_connection_failed("connect refused");
    thread->invoke_on_connection_lost(ConnectionID{7, "svc"}, "peer closed");
    thread->invoke_on_framework_pdu_message(EventMessage::create_reactor_event(EventType(EventType::FrameworkPdu)));

    SUCCEED();
}

TEST_F(ApplicationThreadTest, GetLoggerReturnsTheConstructionLogger) {
    auto thread = ApplicationThread::create<BaseCallbackThread>(logger_with_sink_.logger, *reactor_, "GetLogger", ThreadID(61), make_queue_config(),
                                                                make_allocator_config());

    EXPECT_EQ(&thread->get_logger(), &logger_with_sink_.logger);
}

TEST_F(ApplicationThreadTest, RegisterExtraThreadAppendsToExtraThreads) {
    auto thread = ApplicationThread::create<BaseCallbackThread>(logger_with_sink_.logger, *reactor_, "ExtraThreads", ThreadID(62), make_queue_config(),
                                                                make_allocator_config());

    EXPECT_TRUE(thread->get_extra_threads().empty());

    thread->invoke_register_extra_thread(::pthread_self(), "aux");

    EXPECT_EQ(thread->get_extra_threads().size(), static_cast<size_t>(1));
}

TEST_F(ApplicationThreadTest, GetPthreadIdBeforeStartThrows) {
    auto thread = ApplicationThread::create<BaseCallbackThread>(logger_with_sink_.logger, *reactor_, "PthreadId", ThreadID(63), make_queue_config(),
                                                                make_allocator_config());

    EXPECT_THROW({ [[maybe_unused]] const pthread_t id = thread->get_pthread_id(); }, PreconditionAssertion);
}

// Spin-before-block: polling an empty queue instead of blocking on it immediately.
//
// The mechanism is a latency optimisation with no visible effect on behaviour, which is
// exactly the kind of change that can be silently broken. These check the behaviour that must
// not change -- every message still arrives, exactly once -- rather than the timing, which is
// far too dependent on the machine to assert on in a unit test.

TEST_F(ApplicationThreadTest, NegativeSpinBeforeBlockIsRejected) {
    // A negative window would make the deadline lie in the past and the spin a no-op, which
    // would look like the feature silently doing nothing rather than being misconfigured.
    EXPECT_THROW(
        {
            auto thread = ApplicationThread::create<SpinningTestThread>(logger_with_sink_.logger, *reactor_, "NegativeSpin", ThreadID(70), make_queue_config(),
                                                                        make_allocator_config(), std::chrono::microseconds{-1});
        },
        PreconditionAssertion);
}

TEST_F(ApplicationThreadTest, SpinningThreadDeliversEveryMessage) {
    // A window long enough that most of these messages land inside it, so the spin path is
    // the one under test rather than an occasional visitor.
    auto thread = ApplicationThread::create<SpinningTestThread>(logger_with_sink_.logger, *reactor_, "SpinDelivers", ThreadID(71), make_queue_config(),
                                                                make_allocator_config(), std::chrono::microseconds{500});
    reactor_->register_thread(thread);
    reactor_thread_ = std::make_unique<ThreadWithJoinTimeout>([this] { reactor_->run(); });

    for (int i = 0; i < 5000 && thread->get_lifecycle_state().as_tag() < ThreadLifecycleState::Operational; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    ASSERT_EQ(thread->get_lifecycle_state().as_tag(), ThreadLifecycleState::Operational);

    // Sent with a gap shorter than the window, so delivery goes through the spin, and enough
    // of them that a spin which dropped or double-counted one would show up.
    constexpr int message_count = 200;
    for (int i = 0; i < message_count; ++i) {
        EventMessage message = EventMessage::create_itc_message(thread->get_thread_id(), nullptr, 0);
        thread->post_message(ThreadID(71), std::move(message));
        std::this_thread::sleep_for(std::chrono::microseconds(100));
    }

    for (int i = 0; i < 2000 && thread->messages_seen.load(std::memory_order_acquire) < message_count; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }

    EXPECT_EQ(thread->messages_seen.load(std::memory_order_acquire), message_count) << "the spin path lost or duplicated messages";
    thread->shutdown("done");
}

TEST_F(ApplicationThreadTest, SpinningThreadStillShutsDownPromptly) {
    // The spin sits between the queue emptying and the blocking wait, so a shutdown arriving
    // mid-spin must still be noticed. A spin that ignored the lifecycle state would hang here
    // for its whole window on every pass, and a long window would stall termination.
    auto thread = ApplicationThread::create<SpinningTestThread>(logger_with_sink_.logger, *reactor_, "SpinShutdown", ThreadID(72), make_queue_config(),
                                                                make_allocator_config(), std::chrono::microseconds{5000});
    reactor_->register_thread(thread);
    reactor_thread_ = std::make_unique<ThreadWithJoinTimeout>([this] { reactor_->run(); });

    for (int i = 0; i < 5000 && thread->get_lifecycle_state().as_tag() < ThreadLifecycleState::Operational; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    ASSERT_EQ(thread->get_lifecycle_state().as_tag(), ThreadLifecycleState::Operational);

    const auto started = std::chrono::steady_clock::now();
    thread->shutdown("done");
    for (int i = 0; i < 3000 && thread->get_lifecycle_state().as_tag() < ThreadLifecycleState::ShuttingDown; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    const auto elapsed = std::chrono::steady_clock::now() - started;

    EXPECT_GE(thread->get_lifecycle_state().as_tag(), ThreadLifecycleState::ShuttingDown);
    EXPECT_LT(std::chrono::duration_cast<std::chrono::milliseconds>(elapsed).count(), 3000) << "shutdown was delayed by the spin";
}

TEST_F(ApplicationThreadTest, EveryWaitHasExactlyOneOutcome) {
#ifdef VALGRIND_BUILD
    // Polling before blocking is compiled out of Valgrind builds (see ApplicationThread::run_internal),
    // so there is nothing here to check.
    GTEST_SKIP() << "polling before blocking is compiled out of this build";
#endif
    // The identity that makes the other numbers worth reading: a thread that polls before
    // blocking either finds work during the poll or goes on to block, never both and never
    // neither. If this ever fails, the counting is wrong and nothing else here means anything.
    auto thread = ApplicationThread::create<SpinningTestThread>(logger_with_sink_.logger, *reactor_, "WaitOutcomes", ThreadID(75), make_queue_config(),
                                                                make_allocator_config(), std::chrono::microseconds{40});
    reactor_->register_thread(thread);
    reactor_thread_ = std::make_unique<ThreadWithJoinTimeout>([this] { reactor_->run(); });

    for (int i = 0; i < 5000 && thread->get_lifecycle_state().as_tag() < ThreadLifecycleState::Operational; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    ASSERT_EQ(thread->get_lifecycle_state().as_tag(), ThreadLifecycleState::Operational);

    constexpr int message_count = 200;
    for (int i = 0; i < message_count; ++i) {
        EventMessage message = EventMessage::create_itc_message(thread->get_thread_id(), nullptr, 0);
        thread->post_message(ThreadID(75), std::move(message));
        std::this_thread::sleep_for(std::chrono::microseconds(200));
    }
    for (int i = 0; i < 2000 && thread->messages_seen.load(std::memory_order_acquire) < message_count; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    ASSERT_EQ(thread->messages_seen.load(std::memory_order_acquire), message_count);

    thread->shutdown("done");
    for (int i = 0; i < 3000 && !thread->has_exited(); ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }

    EXPECT_EQ(thread->spins_entered(), thread->spins_caught() + thread->waits_blocked())
        << "entered " << thread->spins_entered() << ", caught " << thread->spins_caught() << ", blocked " << thread->waits_blocked();
}

TEST_F(ApplicationThreadTest, PollingFindsWorkThatWouldOtherwiseHaveBlocked) {
#ifdef VALGRIND_BUILD
    // Polling before blocking is compiled out of Valgrind builds (see ApplicationThread::run_internal),
    // so there is nothing here to check.
    GTEST_SKIP() << "polling before blocking is compiled out of this build";
#endif
    // What the setting claims to do. Messages are posted with a gap well inside the polling
    // window, so a working poll catches some of them without the thread ever blocking.
    //
    // The assertion is only that it catches something, deliberately. How large a share it
    // catches depends on the machine and on how the drain batches messages -- measured against
    // a running venue it was about one wait in three -- and pinning a ratio here would produce
    // a test that fails on a different machine for no useful reason.
    auto thread = ApplicationThread::create<SpinningTestThread>(logger_with_sink_.logger, *reactor_, "PollingCatches", ThreadID(76), make_queue_config(),
                                                                make_allocator_config(), std::chrono::microseconds{2000});
    reactor_->register_thread(thread);
    reactor_thread_ = std::make_unique<ThreadWithJoinTimeout>([this] { reactor_->run(); });

    for (int i = 0; i < 5000 && thread->get_lifecycle_state().as_tag() < ThreadLifecycleState::Operational; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    ASSERT_EQ(thread->get_lifecycle_state().as_tag(), ThreadLifecycleState::Operational);

    constexpr int message_count = 200;
    for (int i = 0; i < message_count; ++i) {
        EventMessage message = EventMessage::create_itc_message(thread->get_thread_id(), nullptr, 0);
        thread->post_message(ThreadID(76), std::move(message));
        // Busy-wait rather than sleep: the scheduler does not honour a request this short, and
        // a longer gap would fall outside the window and prove nothing.
        const auto until = std::chrono::steady_clock::now() + std::chrono::microseconds{300};
        while (std::chrono::steady_clock::now() < until) {}
    }
    for (int i = 0; i < 2000 && thread->messages_seen.load(std::memory_order_acquire) < message_count; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    ASSERT_EQ(thread->messages_seen.load(std::memory_order_acquire), message_count);

    EXPECT_GT(thread->spins_caught(), 0U) << "polling never found work in " << thread->spins_entered() << " attempts; the window was 2000us and messages "
                                          << "were posted 300us apart, so it should have caught many";
    thread->shutdown("done");
}

TEST_F(ApplicationThreadTest, AThreadWithNoPollingWindowNeverPolls) {
    // The control. Without this, a test that passes because the poll is always entered would
    // look the same as one that passes because the setting works.
    auto thread = ApplicationThread::create<SpinningTestThread>(logger_with_sink_.logger, *reactor_, "NoPolling", ThreadID(77), make_queue_config(),
                                                                make_allocator_config(), std::chrono::microseconds{0});
    reactor_->register_thread(thread);
    reactor_thread_ = std::make_unique<ThreadWithJoinTimeout>([this] { reactor_->run(); });

    for (int i = 0; i < 5000 && thread->get_lifecycle_state().as_tag() < ThreadLifecycleState::Operational; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    ASSERT_EQ(thread->get_lifecycle_state().as_tag(), ThreadLifecycleState::Operational);

    for (int i = 0; i < 50; ++i) {
        EventMessage message = EventMessage::create_itc_message(thread->get_thread_id(), nullptr, 0);
        thread->post_message(ThreadID(77), std::move(message));
        std::this_thread::sleep_for(std::chrono::microseconds(200));
    }
    for (int i = 0; i < 2000 && thread->messages_seen.load(std::memory_order_acquire) < 50; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }

    EXPECT_EQ(thread->spins_entered(), 0U);
    EXPECT_EQ(thread->spins_caught(), 0U);
    EXPECT_GT(thread->waits_blocked(), 0U) << "a thread that never polls must block instead";
    thread->shutdown("done");
}

TEST_F(ApplicationThreadTest, AThreadTakesTheLargestMessageFromItsReactor) {
    auto thread = ApplicationThread::create<TestThread>(logger_with_sink_.logger, *reactor_, "LargestMessageTest", ThreadID(125), make_queue_config(),
                                                        make_allocator_config());
    EXPECT_EQ(thread->largest_message_bytes(), reactor_configuration_.largest_message_bytes);
    EXPECT_EQ(thread->largest_message_bytes(), size_t{1024 * 1024});
}

TEST_F(ApplicationThreadTest, AnOutboundSlabThatCannotHoldTheLargestMessageIsRefused) {
    ApplicationThreadConfiguration configuration;
    // Exactly the largest message, with no room for the PDU header in front of it.
    configuration.outbound_slab_size = reactor_configuration_.largest_message_bytes;
    try {
        static_cast<void>(ApplicationThread::create<ConfiguredTestThread>(logger_with_sink_.logger, *reactor_, "SmallSlabTest", ThreadID(126),
                                                                          make_queue_config(), make_allocator_config(), configuration));
        FAIL() << "a thread whose outbound slab cannot hold the largest message was constructed";
    } catch (const PreconditionAssertion& refusal) {
        EXPECT_NE(std::string(refusal.what()).find("outbound_slab_size"), std::string::npos) << refusal.what();
    }
}

TEST_F(ApplicationThreadTest, ADecodeArenaSmallerThanTheLargestMessageIsRefused) {
    ApplicationThreadConfiguration configuration;
    configuration.inbound_decode_arena_size = reactor_configuration_.largest_message_bytes - 1;
    try {
        static_cast<void>(ApplicationThread::create<ConfiguredTestThread>(logger_with_sink_.logger, *reactor_, "SmallArenaTest", ThreadID(127),
                                                                          make_queue_config(), make_allocator_config(), configuration));
        FAIL() << "a thread whose decode arena is smaller than the largest message was constructed";
    } catch (const PreconditionAssertion& refusal) {
        EXPECT_NE(std::string(refusal.what()).find("inbound_decode_arena_size"), std::string::npos) << refusal.what();
    }
}

TEST_F(ApplicationThreadTest, ASendLargerThanTheLargestMessageIsRefusedToItsCaller) {
    auto thread = ApplicationThread::create<ConfiguredTestThread>(logger_with_sink_.logger, *reactor_, "TooLargeSendTest", ThreadID(128), make_queue_config(),
                                                                  make_allocator_config(), ApplicationThreadConfiguration{});
    // One byte over the limit. The refusal comes before anything is allocated or handed to the reactor, so the
    // connection need not exist.
    const std::vector<uint8_t> payload(thread->largest_message_bytes() + 1, 0x5a);

    EXPECT_FALSE(thread->send_payload_for_test(payload));
    EXPECT_EQ(thread->sends_refused_as_too_large(), 1);

    EXPECT_FALSE(thread->send_payload_for_test(payload));
    EXPECT_EQ(thread->sends_refused_as_too_large(), 2);
}

TEST(ReactorLargestMessageTest, AnInboundSlabThatCannotHoldTheLargestMessageIsRefused) {
    LoggerWithSink logger_with_sink;
    const ServiceRegistry registry;
    ReactorConfiguration configuration;
    configuration.inbound_slab_size = configuration.largest_message_bytes - 1;
    try {
        const Reactor reactor(configuration, registry, logger_with_sink.logger);
        FAIL() << "a reactor whose inbound slab cannot hold the largest message was constructed";
    } catch (const PreconditionAssertion& refusal) {
        EXPECT_NE(std::string(refusal.what()).find("inbound_slab_size"), std::string::npos) << refusal.what();
    }
}

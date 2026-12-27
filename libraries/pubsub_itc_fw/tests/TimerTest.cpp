// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <fcntl.h>
#include <sys/resource.h>
#include <sys/timerfd.h>
#include <unistd.h>

#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <system_error>
#include <thread>
#include <vector>

#include <gtest/gtest.h>

#include <pubsub_itc_fw/ApplicationThread.hpp>
#include <pubsub_itc_fw/ApplicationThreadConfiguration.hpp>
#include <pubsub_itc_fw/DeadlineID.hpp>
#include <pubsub_itc_fw/DeadlineTable.hpp>
#include <pubsub_itc_fw/EventMessage.hpp>
#include <pubsub_itc_fw/HighResolutionClock.hpp>
#include <pubsub_itc_fw/PreconditionAssertion.hpp>
#include <pubsub_itc_fw/QuillLogger.hpp>
#include <pubsub_itc_fw/Reactor.hpp>
#include <pubsub_itc_fw/ReactorConfiguration.hpp>
#include <pubsub_itc_fw/ServiceRegistry.hpp>
#include <pubsub_itc_fw/ThreadID.hpp>
#include <pubsub_itc_fw/ThreadLifecycleState.hpp>
#include <pubsub_itc_fw/Timer.hpp>
#include <pubsub_itc_fw/TimerArmingNumber.hpp>
#include <pubsub_itc_fw/TimerHandler.hpp>
#include <pubsub_itc_fw/TimerID.hpp>
#include <pubsub_itc_fw/TimerType.hpp>

#include <pubsub_itc_fw/tests_common/LoggerWithSink.hpp>
#include <pubsub_itc_fw/tests_common/TestConfigurations.hpp>

using pubsub_itc_fw::tests_common::LoggerWithSink;
using pubsub_itc_fw::tests_common::make_allocator_config;
using pubsub_itc_fw::tests_common::make_queue_config;
namespace pubsub_itc_fw::tests {

namespace {

constexpr auto interval = std::chrono::milliseconds(100);
constexpr auto long_interval = std::chrono::milliseconds(500);
constexpr int wait_milliseconds = 3000;

// Short enough that a few hundred startings take under a second, long enough that the
// reactor deals with each ring comfortably before the next.
constexpr auto rearm_interval = std::chrono::milliseconds(1);

// What the reactor itself keeps open once running: the epoll descriptor, the wakeup
// eventfd, the signalfd, the backstop timerfd, each application thread's eventfd, and
// whatever the logger holds. Well under the hundreds a per-arming leak produces.
constexpr size_t reactor_descriptor_allowance = 32;

size_t open_descriptors() {
    size_t count = 0;
    for (const auto& entry : std::filesystem::directory_iterator("/proc/self/fd")) {
        (void)entry;
        ++count;
    }
    return count;
}

// Counts only timer descriptors, so an assertion can name the exact number of timers
// the process is holding rather than a total that moves for unrelated reasons.
size_t open_timer_descriptors() {
    size_t count = 0;
    for (const auto& entry : std::filesystem::directory_iterator("/proc/self/fd")) {
        std::error_code error_code;
        const std::filesystem::path target = std::filesystem::read_symlink(entry.path(), error_code);
        if (!error_code && target.string() == "anon_inode:[timerfd]") {
            ++count;
        }
    }
    return count;
}

} // namespaces

// Fixture

class TimerTest : public ::testing::Test {
  protected:
    void SetUp() override {
        logger_ = std::make_unique<LoggerWithSink>();
        make_reactor(std::chrono::milliseconds(2000));
    }

    // Replaces the reactor with one that allows each thread the given time to report itself ready. A test whose
    // thread does a lot of work before it reports itself ready calls this before creating that thread.
    void make_reactor(std::chrono::milliseconds init_phase_timeout) {
        ReactorConfiguration configuration;
        configuration.inactivity_check_interval_ = std::chrono::milliseconds(50);
        configuration.init_phase_timeout_ = init_phase_timeout;
        configuration.shutdown_timeout_ = std::chrono::milliseconds(200);
        reactor_ = std::make_unique<Reactor>(configuration, registry_, logger_->logger);
    }

    void TearDown() override {
        if (!reactor_->is_finished()) {
            reactor_->shutdown("test complete");
        }
        if (reactor_thread_.joinable()) {
            reactor_thread_.join();
        }
        reactor_.reset();
        logger_.reset();
    }

    void start_reactor() {
        reactor_thread_ = std::thread([this] { reactor_->run(); });
    }

    bool wait_for(const std::function<bool()>& pred, int timeout_ms = wait_milliseconds) {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
        while (!pred()) {
            if (reactor_->is_finished()) {
                return false;
            }
            if (std::chrono::steady_clock::now() > deadline) {
                return false;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        return true;
    }

    std::unique_ptr<LoggerWithSink> logger_;
    ServiceRegistry registry_;
    std::unique_ptr<Reactor> reactor_;
    std::thread reactor_thread_;
};

// OneOffTimerThread -- creates and starts a single one-off timer in on_app_ready_event

class OneOffTimerThread : public ApplicationThread {
  public:
    OneOffTimerThread(ConstructorToken token, QuillLogger& logger, Reactor& reactor)
        : ApplicationThread(token, logger, reactor, "OneOffTimerThread", ThreadID{1}, make_queue_config(), make_allocator_config("OneOffPool"),
                            ApplicationThreadConfiguration{}) {}

    std::atomic<int> fire_count{0};
    mutable std::mutex ids_mutex;
    std::vector<TimerID> fired_ids;
    TimerID one_off_id{};

  protected:
    void on_app_ready_event() override {
        one_off_id = create_timer(TimerType(TimerType::SingleShot));
        start_timer(one_off_id, interval);
    }

    void on_timer_event(TimerID id) override {
        const std::lock_guard lock(ids_mutex);
        fired_ids.push_back(id);
        fire_count.fetch_add(1, std::memory_order_release);
    }

    void on_itc_message(const EventMessage& /*message*/) override {}
};

// Creates and starts a one-off timer of no interval in on_app_ready_event: a timer that is already due, as a caller arming a timer
// for a deadline that has just arrived asks for.
class ZeroIntervalTimerThread : public ApplicationThread {
  public:
    ZeroIntervalTimerThread(ConstructorToken token, QuillLogger& logger, Reactor& reactor)
        : ApplicationThread(token, logger, reactor, "ZeroIntervalTimerThread", ThreadID{1}, make_queue_config(), make_allocator_config("ZeroPool"),
                            ApplicationThreadConfiguration{}) {}

    std::atomic<int> fire_count{0};

  protected:
    void on_app_ready_event() override {
        start_timer(create_timer(TimerType(TimerType::SingleShot)), std::chrono::microseconds{0});
    }

    void on_timer_event(TimerID /*id*/) override {
        fire_count.fetch_add(1, std::memory_order_release);
    }

    void on_itc_message(const EventMessage& /*message*/) override {}
};

// A one-off timer of no interval fires, once and at once. A timerfd given a time of zero is disarmed, so such a timer
// used never to fire, and a caller that rounded a remaining time down to zero waited for ever (BUG-0239).
TEST_F(TimerTest, AOneOffTimerOfNoIntervalFiresAtOnce) {
    auto t = ApplicationThread::create<ZeroIntervalTimerThread>(logger_->logger, *reactor_);
    reactor_->register_thread(t);
    start_reactor();

    ASSERT_TRUE(wait_for([&] { return t->fire_count.load(std::memory_order_acquire) >= 1; }, 1000)) << "A one-off timer of no interval never fired";
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    EXPECT_EQ(t->fire_count.load(std::memory_order_acquire), 1);
}

TEST_F(TimerTest, OneOffTimerFiresExactlyOnce) {
    auto t = ApplicationThread::create<OneOffTimerThread>(logger_->logger, *reactor_);
    reactor_->register_thread(t);
    start_reactor();

    ASSERT_TRUE(wait_for([&] { return t->fire_count.load(std::memory_order_acquire) >= 1; })) << "One-off timer never fired";

    std::this_thread::sleep_for(interval * 3);
    EXPECT_EQ(t->fire_count.load(std::memory_order_acquire), 1) << "One-off timer fired more than once";
}

TEST_F(TimerTest, OneOffTimerDeliversCorrectIdToCallback) {
    auto t = ApplicationThread::create<OneOffTimerThread>(logger_->logger, *reactor_);
    reactor_->register_thread(t);
    start_reactor();

    ASSERT_TRUE(wait_for([&] { return t->fire_count.load(std::memory_order_acquire) >= 1; })) << "One-off timer never fired";

    reactor_->shutdown("test complete");
    reactor_thread_.join();

    const std::lock_guard lock(t->ids_mutex);
    ASSERT_EQ(t->fired_ids.size(), 1U);
    EXPECT_EQ(t->fired_ids[0], t->one_off_id);
    EXPECT_TRUE(t->one_off_id.is_valid());
}

// RecurringTimerThread -- starts a recurring timer; stops it itself at cancel_after

class RecurringTimerThread : public ApplicationThread {
  public:
    RecurringTimerThread(ConstructorToken token, QuillLogger& logger, Reactor& reactor)
        : ApplicationThread(token, logger, reactor, "RecurringTimerThread", ThreadID{1}, make_queue_config(), make_allocator_config("RecurringPool"),
                            ApplicationThreadConfiguration{}) {}

    static constexpr int cancel_after = 4;
    std::atomic<int> fire_count{0};
    TimerID recurring_id{};

  protected:
    void on_app_ready_event() override {
        recurring_id = create_timer(TimerType(TimerType::Recurring));
        start_timer(recurring_id, interval);
    }

    void on_timer_event(TimerID id) override {
        if (id != recurring_id) {
            return;
        }
        const int n = fire_count.fetch_add(1, std::memory_order_acq_rel) + 1;
        if (n >= cancel_after) {
            stop_timer(recurring_id);
        }
    }

    void on_itc_message(const EventMessage& /*message*/) override {}
};

TEST_F(TimerTest, RecurringTimerFiresMultipleTimes) {
    auto t = ApplicationThread::create<RecurringTimerThread>(logger_->logger, *reactor_);
    reactor_->register_thread(t);
    start_reactor();

    ASSERT_TRUE(wait_for([&] { return t->fire_count.load(std::memory_order_acquire) >= RecurringTimerThread::cancel_after; }))
        << "Recurring timer did not fire " << RecurringTimerThread::cancel_after << " times";
}

TEST_F(TimerTest, RecurringTimerStopsFiringAfterCancel) {
    auto t = ApplicationThread::create<RecurringTimerThread>(logger_->logger, *reactor_);
    reactor_->register_thread(t);
    start_reactor();

    ASSERT_TRUE(wait_for([&] { return t->fire_count.load(std::memory_order_acquire) >= RecurringTimerThread::cancel_after; }))
        << "Recurring timer did not reach cancel threshold";

    // Allow time for the stop command to be processed by the reactor.
    std::this_thread::sleep_for(interval * 2);
    const int stable_count = t->fire_count.load(std::memory_order_acquire);

    std::this_thread::sleep_for(interval * 3);
    EXPECT_EQ(t->fire_count.load(std::memory_order_acquire), stable_count) << "Recurring timer continued to fire after cancel";
}

// CancelBeforeExpiryThread -- starts a one-off and stops it immediately

class CancelBeforeExpiryThread : public ApplicationThread {
  public:
    CancelBeforeExpiryThread(ConstructorToken token, QuillLogger& logger, Reactor& reactor)
        : ApplicationThread(token, logger, reactor, "CancelBeforeExpiryThread", ThreadID{1}, make_queue_config(), make_allocator_config("CancelPool"),
                            ApplicationThreadConfiguration{}) {}

    std::atomic<bool> ready{false};
    std::atomic<int> fire_count{0};

  protected:
    void on_app_ready_event() override {
        const TimerID id = create_timer(TimerType(TimerType::SingleShot));
        start_timer(id, long_interval);
        stop_timer(id);
        ready.store(true, std::memory_order_release);
    }

    void on_timer_event(TimerID /*id*/) override {
        fire_count.fetch_add(1, std::memory_order_release);
    }

    void on_itc_message(const EventMessage& /*message*/) override {}
};

// Starts and stops one timer many times, one after another, so that the reactor arms and disarms its descriptor many
// times while another thread of the process is opening and closing files.
class StartedAndStoppedManyTimesThread : public ApplicationThread {
  public:
    static constexpr int startings = 20'000;

    StartedAndStoppedManyTimesThread(ConstructorToken token, QuillLogger& logger, Reactor& reactor)
        : ApplicationThread(token, logger, reactor, "StartedAndStoppedManyTimesThread", ThreadID{1}, make_queue_config(),
                            make_allocator_config("StartStopPool"), ApplicationThreadConfiguration{}) {}

    std::atomic<bool> done{false};
    std::atomic<int> rings{0};

  protected:
    void on_app_ready_event() override {
        const TimerID id = create_timer(TimerType(TimerType::SingleShot));
        for (int starting = 0; starting < startings; ++starting) {
            start_timer(id, long_interval);
            stop_timer(id);
        }
        // A last start to ring, so that every stop before it has been dealt with by the time it does.
        start_timer(id, interval);
    }

    void on_timer_event(TimerID /*id*/) override {
        rings.fetch_add(1, std::memory_order_acq_rel);
        done.store(true, std::memory_order_release);
    }

    void on_itc_message(const EventMessage& /*message*/) override {}
};

// docs/bug_list.md, BUG-0295: stopping a timer must never close a descriptor. Closed when it should not be, a descriptor
// number can be reused by a file another thread opens in between, and a later close falls on that file and closes it
// under that thread. The test's own thread opens, checks and closes /dev/null over and over while the reactor starts and
// stops one timer 20,000 times, and counts each time it found its own descriptor closed by someone else. Only the last
// start rings: every earlier one was stopped before its 500 ms were up.
TEST_F(TimerTest, StartingAndStoppingATimerManyTimesClosesNoOtherThreadsFile) {
    // The thread starts and stops the timer 20,000 times before it reports itself ready. That takes under 2 seconds in an
    // ordinary build and more in a build instrumented for coverage, so the thread is given 30 seconds, not 2.
    make_reactor(std::chrono::seconds(30));
    auto t = ApplicationThread::create<StartedAndStoppedManyTimesThread>(logger_->logger, *reactor_);
    reactor_->register_thread(t);
    start_reactor();
    int closed_under_this_thread = 0;
    int opened = 0;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{60};
    while (!t->done.load(std::memory_order_acquire) && std::chrono::steady_clock::now() < deadline) {
        const int fd = ::open("/dev/null", O_RDONLY | O_CLOEXEC);
        ASSERT_GE(fd, 0);
        ++opened;
        if (::fcntl(fd, F_GETFD) == -1) {
            ++closed_under_this_thread;
            continue;
        }
        if (::close(fd) != 0) {
            ++closed_under_this_thread;
        }
    }
    ASSERT_TRUE(t->done.load(std::memory_order_acquire)) << "the timer's starts and stops were not all dealt with within a minute";
    EXPECT_EQ(closed_under_this_thread, 0) << "of " << opened << " files this thread opened, " << closed_under_this_thread << " were closed by another thread";
    std::this_thread::sleep_for(interval * 2);
    EXPECT_EQ(t->rings.load(std::memory_order_acquire), 1) << "a start that was stopped still rang";
}

TEST_F(TimerTest, CancelledOneOffTimerNeverFires) {
    auto t = ApplicationThread::create<CancelBeforeExpiryThread>(logger_->logger, *reactor_);
    reactor_->register_thread(t);
    start_reactor();

    ASSERT_TRUE(wait_for([&] { return t->ready.load(std::memory_order_acquire); })) << "Thread did not reach on_app_ready_event";

    std::this_thread::sleep_for(long_interval + interval);
    EXPECT_EQ(t->fire_count.load(std::memory_order_acquire), 0) << "Cancelled timer fired";
}

// CancelUnsetTimerThread -- stops a timer it created but never started, then starts
// another. Stopping a timer that is not running does nothing, so the reactor keeps
// running and the other timer still fires.

class CancelUnsetTimerThread : public ApplicationThread {
  public:
    CancelUnsetTimerThread(ConstructorToken token, QuillLogger& logger, Reactor& reactor)
        : ApplicationThread(token, logger, reactor, "CancelUnsetTimerThread", ThreadID{1}, make_queue_config(), make_allocator_config("CancelUnsetPool"),
                            ApplicationThreadConfiguration{}) {}

    std::atomic<int> fire_count{0};
    TimerID real_id{};

  protected:
    void on_app_ready_event() override {
        const TimerID never_started = create_timer(TimerType(TimerType::SingleShot));
        real_id = create_timer(TimerType(TimerType::SingleShot));
        stop_timer(never_started); // never started -- must do nothing, not crash
        start_timer(real_id, interval);
    }

    void on_timer_event(TimerID id) override {
        if (id == real_id) {
            fire_count.fetch_add(1, std::memory_order_release);
        }
    }

    void on_itc_message(const EventMessage& /*message*/) override {}
};

TEST_F(TimerTest, StoppingATimerNeverStartedIsHarmless) {
    auto t = ApplicationThread::create<CancelUnsetTimerThread>(logger_->logger, *reactor_);
    reactor_->register_thread(t);
    start_reactor();

    ASSERT_TRUE(wait_for([&] { return t->fire_count.load(std::memory_order_acquire) >= 1; }))
        << "Reactor did not survive stopping a timer never started, or the other timer never fired";
    EXPECT_FALSE(reactor_->is_finished()) << "Reactor terminated after stopping a timer never started";
}

// TwoTimersThread -- two independent one-off timers, distinguished by their ids

class TwoTimersThread : public ApplicationThread {
  public:
    TwoTimersThread(ConstructorToken token, QuillLogger& logger, Reactor& reactor)
        : ApplicationThread(token, logger, reactor, "TwoTimersThread", ThreadID{1}, make_queue_config(), make_allocator_config("TwoTimersPool"),
                            ApplicationThreadConfiguration{}) {}

    std::atomic<int> alpha_count{0};
    std::atomic<int> beta_count{0};
    TimerID alpha_id{};
    TimerID beta_id{};

  protected:
    void on_app_ready_event() override {
        alpha_id = create_timer(TimerType(TimerType::SingleShot));
        beta_id = create_timer(TimerType(TimerType::SingleShot));
        start_timer(alpha_id, interval);
        start_timer(beta_id, interval * 2);
    }

    void on_timer_event(TimerID id) override {
        if (id == alpha_id) {
            alpha_count.fetch_add(1, std::memory_order_release);
        } else if (id == beta_id) {
            beta_count.fetch_add(1, std::memory_order_release);
        }
    }

    void on_itc_message(const EventMessage& /*message*/) override {}
};

TEST_F(TimerTest, TwoIndependentTimersEachFireOnce) {
    auto t = ApplicationThread::create<TwoTimersThread>(logger_->logger, *reactor_);
    reactor_->register_thread(t);
    start_reactor();

    ASSERT_TRUE(wait_for([&] { return t->alpha_count.load(std::memory_order_acquire) >= 1; })) << "Timer 'alpha' never fired";
    ASSERT_TRUE(wait_for([&] { return t->beta_count.load(std::memory_order_acquire) >= 1; })) << "Timer 'beta' never fired";

    std::this_thread::sleep_for(interval * 3);
    EXPECT_EQ(t->alpha_count.load(std::memory_order_acquire), 1) << "'alpha' fired more than once";
    EXPECT_EQ(t->beta_count.load(std::memory_order_acquire), 1) << "'beta' fired more than once";
    EXPECT_NE(t->alpha_id, t->beta_id) << "each timer must get its own id";
}

// RescheduleTimerThread -- starts a one-off timer again from its own callback

class RescheduleTimerThread : public ApplicationThread {
  public:
    RescheduleTimerThread(ConstructorToken token, QuillLogger& logger, Reactor& reactor)
        : ApplicationThread(token, logger, reactor, "RescheduleTimerThread", ThreadID{1}, make_queue_config(), make_allocator_config("ReschedulePool"),
                            ApplicationThreadConfiguration{}) {}

    std::atomic<int> fire_count{0};
    TimerID current_id{};

  protected:
    void on_app_ready_event() override {
        current_id = create_timer(TimerType(TimerType::SingleShot));
        start_timer(current_id, interval);
    }

    void on_timer_event(TimerID id) override {
        if (id != current_id) {
            return;
        }
        const int n = fire_count.fetch_add(1, std::memory_order_acq_rel) + 1;
        if (n == 1) {
            // On the first fire, start the same timer again.
            start_timer(current_id, interval);
        }
    }

    void on_itc_message(const EventMessage& /*message*/) override {}
};

TEST_F(TimerTest, RescheduledTimerFiresTwice) {
    auto t = ApplicationThread::create<RescheduleTimerThread>(logger_->logger, *reactor_);
    reactor_->register_thread(t);
    start_reactor();

    ASSERT_TRUE(wait_for([&] { return t->fire_count.load(std::memory_order_acquire) >= 2; })) << "Timer did not fire twice after rescheduling";
}

// ManyTimersThread -- several independent one-off timers, each identified by its id.
// Exercises the reactor holding multiple timerfds for one thread simultaneously.

class ManyTimersThread : public ApplicationThread {
  public:
    static constexpr int timer_count = 5;

    ManyTimersThread(ConstructorToken token, QuillLogger& logger, Reactor& reactor)
        : ApplicationThread(token, logger, reactor, "ManyTimersThread", ThreadID{1}, make_queue_config(), make_allocator_config("ManyTimersPool"),
                            ApplicationThreadConfiguration{}) {}

    std::atomic<int> distinct_fired{0};

  protected:
    void on_app_ready_event() override {
        for (int index = 0; index < timer_count; ++index) {
            ids_[index] = create_timer(TimerType(TimerType::SingleShot));
            start_timer(ids_[index], interval + std::chrono::milliseconds(10 * index));
        }
    }

    void on_timer_event(TimerID id) override {
        for (int index = 0; index < timer_count; ++index) {
            if (id == ids_[index] && !seen_[index]) {
                seen_[index] = true;
                distinct_fired.fetch_add(1, std::memory_order_release);
                return;
            }
        }
    }

    void on_itc_message(const EventMessage& /*message*/) override {}

  private:
    TimerID ids_[timer_count]{};
    bool seen_[timer_count]{};
};

TEST_F(TimerTest, ManyIndependentTimersAllFireOnce) {
    auto t = ApplicationThread::create<ManyTimersThread>(logger_->logger, *reactor_);
    reactor_->register_thread(t);
    start_reactor();

    ASSERT_TRUE(wait_for([&] { return t->distinct_fired.load(std::memory_order_acquire) >= ManyTimersThread::timer_count; }))
        << "Not all independent timers fired";
}

// CancelOneOfTwoThread -- two recurring timers; stop one, the other keeps firing.
// Exercises stop_timer_fd disarming a single timerfd while leaving the thread's
// other timer running.

class CancelOneOfTwoThread : public ApplicationThread {
  public:
    CancelOneOfTwoThread(ConstructorToken token, QuillLogger& logger, Reactor& reactor)
        : ApplicationThread(token, logger, reactor, "CancelOneOfTwoThread", ThreadID{1}, make_queue_config(), make_allocator_config("CancelOneOfTwoPool"),
                            ApplicationThreadConfiguration{}) {}

    std::atomic<int> keep_count{0};
    std::atomic<int> drop_count{0};
    std::atomic<bool> dropped{false};
    TimerID keep_id{};
    TimerID drop_id{};

  protected:
    void on_app_ready_event() override {
        keep_id = create_timer(TimerType(TimerType::Recurring));
        drop_id = create_timer(TimerType(TimerType::Recurring));
        start_timer(keep_id, interval);
        start_timer(drop_id, interval);
    }

    void on_timer_event(TimerID id) override {
        if (id == keep_id) {
            const int n = keep_count.fetch_add(1, std::memory_order_acq_rel) + 1;
            if (n == 2 && !dropped.load(std::memory_order_acquire)) {
                stop_timer(drop_id);
                dropped.store(true, std::memory_order_release);
            }
        } else if (id == drop_id) {
            drop_count.fetch_add(1, std::memory_order_release);
        }
    }

    void on_itc_message(const EventMessage& /*message*/) override {}
};

TEST_F(TimerTest, CancellingOneTimerLeavesTheOtherRunning) {
    auto t = ApplicationThread::create<CancelOneOfTwoThread>(logger_->logger, *reactor_);
    reactor_->register_thread(t);
    start_reactor();

    ASSERT_TRUE(wait_for([&] { return t->dropped.load(std::memory_order_acquire); })) << "Never reached the cancel point";

    std::this_thread::sleep_for(interval * 2);
    const int drop_at_cancel = t->drop_count.load(std::memory_order_acquire);
    const int keep_at_cancel = t->keep_count.load(std::memory_order_acquire);

    // The kept timer must keep firing; the dropped one must stop.
    ASSERT_TRUE(wait_for([&] { return t->keep_count.load(std::memory_order_acquire) > keep_at_cancel; })) << "Kept timer stopped firing";
    std::this_thread::sleep_for(interval * 2);
    EXPECT_EQ(t->drop_count.load(std::memory_order_acquire), drop_at_cancel) << "Cancelled timer kept firing";
}

// SlowHandlerThread -- a recurring timer of 2 ms whose handler takes 100 ms the first time it runs, so that about fifty
// rings come while it runs. It counts how often the handler runs within 10 ms of the end of that slow run. If every ring
// waited in the queue, the handler would run about fifty times at once there; with at most one ring of the timer waiting,
// it runs once for all of them, and then at the timer's interval, about five times in the 10 ms.

constexpr auto slow_handler_interval = std::chrono::milliseconds(2);
constexpr auto slow_handler_first_run = std::chrono::milliseconds(100);
constexpr auto slow_handler_window = std::chrono::milliseconds(10);

class SlowHandlerThread : public ApplicationThread {
  public:
    SlowHandlerThread(ConstructorToken token, QuillLogger& logger, Reactor& reactor)
        : ApplicationThread(token, logger, reactor, "SlowHandlerThread", ThreadID{1}, make_queue_config(), make_allocator_config("SlowHandlerPool"),
                            ApplicationThreadConfiguration{}) {}

    std::atomic<int> fire_count{0};
    std::atomic<int> runs_soon_after_the_slow_run{0};
    std::atomic<int64_t> slow_run_ended_ns{0};

  protected:
    void on_app_ready_event() override {
        recurring_id_ = create_timer(TimerType(TimerType::Recurring));
        start_timer(recurring_id_, slow_handler_interval);
    }

    void on_timer_event(TimerID id) override {
        if (id != recurring_id_) {
            return;
        }
        const int64_t now_ns = std::chrono::steady_clock::now().time_since_epoch().count();
        if (fire_count.fetch_add(1, std::memory_order_acq_rel) == 0) {
            std::this_thread::sleep_for(slow_handler_first_run);
            slow_run_ended_ns.store(std::chrono::steady_clock::now().time_since_epoch().count(), std::memory_order_release);
            return;
        }
        if (now_ns - slow_run_ended_ns.load(std::memory_order_acquire) < std::chrono::nanoseconds(slow_handler_window).count()) {
            runs_soon_after_the_slow_run.fetch_add(1, std::memory_order_acq_rel);
        }
    }

    void on_itc_message(const EventMessage& /*message*/) override {}

  private:
    TimerID recurring_id_{};
};

// RunsAgainAtOnceThread -- a recurring timer of 20 ms whose handler takes 110 ms the first time it runs. Several rings
// come while it runs, and one of them waits in the queue, so the handler runs again as soon as the slow run returns,
// not at the timer's next ring, about 10 ms later. That holds only if the thread clears the number saying a ring is
// waiting before it runs the handler: cleared after, every ring during the slow run would be held back and lost.

constexpr auto runs_again_interval = std::chrono::milliseconds(20);
constexpr auto runs_again_first_run = std::chrono::milliseconds(110);

class RunsAgainAtOnceThread : public ApplicationThread {
  public:
    RunsAgainAtOnceThread(ConstructorToken token, QuillLogger& logger, Reactor& reactor)
        : ApplicationThread(token, logger, reactor, "RunsAgainThread", ThreadID{1}, make_queue_config(), make_allocator_config("RunsAgainPool"),
                            ApplicationThreadConfiguration{}) {}

    std::atomic<int64_t> slow_run_ended_ns{0};
    std::atomic<int64_t> next_run_began_ns{0};

  protected:
    void on_app_ready_event() override {
        recurring_id_ = create_timer(TimerType(TimerType::Recurring));
        start_timer(recurring_id_, runs_again_interval);
    }

    void on_timer_event(TimerID id) override {
        if (id != recurring_id_) {
            return;
        }
        const int64_t now_ns = std::chrono::steady_clock::now().time_since_epoch().count();
        if (slow_run_ended_ns.load(std::memory_order_acquire) == 0) {
            std::this_thread::sleep_for(runs_again_first_run);
            slow_run_ended_ns.store(std::chrono::steady_clock::now().time_since_epoch().count(), std::memory_order_release);
            return;
        }
        if (next_run_began_ns.load(std::memory_order_acquire) == 0) {
            next_run_began_ns.store(now_ns, std::memory_order_release);
        }
    }

    void on_itc_message(const EventMessage& /*message*/) override {}

  private:
    TimerID recurring_id_{};
};

// RearmingOneOffThread -- starts a one-off again from its own callback a fixed number of
// times, then stops. This is the shape a gateway uses for a periodic report it wants to
// reschedule from the callback. The timer keeps its one descriptor throughout, so the
// number of descriptors the process holds does not grow with the number of startings.

class RearmingOneOffThread : public ApplicationThread {
  public:
    static constexpr int target_armings = 250;

    RearmingOneOffThread(ConstructorToken token, QuillLogger& logger, Reactor& reactor)
        : ApplicationThread(token, logger, reactor, "RearmingOneOffThread", ThreadID{1}, make_queue_config(), make_allocator_config("RearmingPool"),
                            ApplicationThreadConfiguration{}) {}

    std::atomic<int> armings{0};

  protected:
    void on_app_ready_event() override {
        current_id_ = create_timer(TimerType(TimerType::SingleShot));
        start_timer(current_id_, rearm_interval);
        armings.fetch_add(1, std::memory_order_release);
    }

    void on_timer_event(TimerID id) override {
        if (id != current_id_) {
            return;
        }
        if (armings.load(std::memory_order_acquire) >= target_armings) {
            return;
        }
        start_timer(current_id_, rearm_interval);
        armings.fetch_add(1, std::memory_order_release);
    }

    void on_itc_message(const EventMessage& /*message*/) override {}

  private:
    TimerID current_id_{};
};

TEST_F(TimerTest, RepeatedlyRearmedOneOffTimerLeaksNoDescriptors) {
    const size_t before_reactor = open_descriptors();

    auto t = ApplicationThread::create<RearmingOneOffThread>(logger_->logger, *reactor_);
    reactor_->register_thread(t);
    start_reactor();

    ASSERT_TRUE(wait_for([&] { return t->armings.load(std::memory_order_acquire) >= RearmingOneOffThread::target_armings; }))
        << "the thread reached only " << t->armings.load(std::memory_order_acquire) << " of " << RearmingOneOffThread::target_armings << " armings";

    // The last few starts are still in flight when the final one is counted. Wait for the
    // total to settle rather than sampling once.
    ASSERT_TRUE(wait_for([&] { return open_descriptors() <= before_reactor + reactor_descriptor_allowance; }))
        << open_descriptors() << " descriptors open after " << RearmingOneOffThread::target_armings << " armings; there were " << before_reactor
        << " before the reactor started, so starting a timer again is creating descriptors";
}

// A timer's descriptor is made when the timer is created, kept while it rings and stops, and closed only when the
// reactor shuts down, so that nothing during the day makes or closes a descriptor.
TEST_F(TimerTest, ATimerKeepsItsDescriptorUntilTheReactorShutsDown) {
    // Counted before the one-off exists: the reactor's own housekeeping timer, and any timer descriptor that
    // something else in this process holds. Earlier tests may leave some open on purpose -- a reactor
    // kept alive because a test abandoned a thread keeps its housekeeping timer -- so the count is not assumed.
    const size_t timer_descriptors_before = open_timer_descriptors();
    auto t = ApplicationThread::create<OneOffTimerThread>(logger_->logger, *reactor_);
    reactor_->register_thread(t);
    start_reactor();

    ASSERT_TRUE(wait_for([&] { return t->fire_count.load(std::memory_order_acquire) >= 1; })) << "One-off timer never fired";
    std::this_thread::sleep_for(interval);
    EXPECT_EQ(open_timer_descriptors(), timer_descriptors_before + 1) << "the one-off timer's descriptor did not stay open after it rang";

    reactor_->shutdown("test complete");
    reactor_thread_.join();
    EXPECT_LE(open_timer_descriptors(), timer_descriptors_before) << "the reactor's shutdown left the one-off timer's descriptor open";
}

// FloodedThread -- a thread that, like the sequencer, prioritises data over timers, and is sent more messages than it
// can handle at once: each takes about a millisecond. It counts how often its recurring timer runs while the messages
// are still being handled. The timer is either an ordinary one or one checked between messages.

constexpr int flood_messages = 600;
constexpr auto flood_message_cost = std::chrono::milliseconds(1);
constexpr auto flood_timer_interval = std::chrono::milliseconds(20);

// Which kind of recurring timer a FloodedThread creates.
enum class FloodedThreadTimer : uint8_t {
    Ordinary,              // created by create_timer: it runs only when its ring is taken from the queue
    CheckedBetweenMessages // created by create_recurring_timer_checked_between_messages
};

class FloodedThread : public ApplicationThread {
  public:
    FloodedThread(ConstructorToken token, QuillLogger& logger, Reactor& reactor, FloodedThreadTimer timer_kind)
        : ApplicationThread(token, logger, reactor, "FloodedThread", ThreadID{1}, make_queue_config(), make_allocator_config("FloodedPool"),
                            ApplicationThreadConfiguration{})
        , timer_kind_(timer_kind) {}

    std::atomic<int> messages_handled{0};
    std::atomic<int> timer_runs_during_the_flood{0};
    std::atomic<int> timer_runs{0};
    std::atomic<bool> timer_started{false};
    std::atomic<int64_t> flood_ended_ns{0};
    std::atomic<int> timer_runs_soon_after_the_flood{0};

  protected:
    bool prioritise_data_over_timers() const override {
        return true;
    }

    void on_app_ready_event() override {
        timer_id_ = timer_kind_ == FloodedThreadTimer::CheckedBetweenMessages ? create_recurring_timer_checked_between_messages()
                                                                              : create_timer(TimerType(TimerType::Recurring));
        start_timer(timer_id_, flood_timer_interval);
        timer_started.store(true, std::memory_order_release);
    }

    void on_timer_event(TimerID id) override {
        if (id != timer_id_) {
            return;
        }
        timer_runs.fetch_add(1, std::memory_order_acq_rel);
        const int handled = messages_handled.load(std::memory_order_acquire);
        if (handled > 0 && handled < flood_messages) {
            timer_runs_during_the_flood.fetch_add(1, std::memory_order_acq_rel);
        }
        const int64_t ended_ns = flood_ended_ns.load(std::memory_order_acquire);
        const int64_t now_ns = std::chrono::steady_clock::now().time_since_epoch().count();
        if (ended_ns != 0 && now_ns - ended_ns < std::chrono::nanoseconds(flood_timer_interval / 2).count()) {
            timer_runs_soon_after_the_flood.fetch_add(1, std::memory_order_acq_rel);
        }
    }

    void on_itc_message(const EventMessage& /*message*/) override {
        const auto until = std::chrono::steady_clock::now() + flood_message_cost;
        while (std::chrono::steady_clock::now() < until) {}
        if (messages_handled.fetch_add(1, std::memory_order_acq_rel) + 1 == flood_messages) {
            flood_ended_ns.store(std::chrono::steady_clock::now().time_since_epoch().count(), std::memory_order_release);
        }
    }

  private:
    const FloodedThreadTimer timer_kind_;
    TimerID timer_id_{};
};

namespace {

// Starts the thread, then sends it half the messages at once, faster than it handles them, and the other half three
// timer intervals later, and waits until it has handled them all. The thread is still busy with the first half when the
// second arrives, so a ring of the timer is put in the queue between the two halves, ahead of the second. A thread
// that did not hold its timer events back would then run the timer in the middle of the flood; with every message
// sent at once, every ring would be queued behind them all, and the order of the queue alone would hold it back.
bool flood(const std::shared_ptr<FloodedThread>& thread, const std::function<bool(std::function<bool()>, int)>& wait_for) {
    if (!wait_for([&] { return thread->timer_started.load(std::memory_order_acquire); }, wait_milliseconds)) {
        return false;
    }
    for (int index = 0; index < flood_messages / 2; ++index) {
        thread->post_message(ThreadID{1}, EventMessage::create_itc_message(thread->get_thread_id(), nullptr, 0));
    }
    std::this_thread::sleep_for(3 * flood_timer_interval);
    for (int index = flood_messages / 2; index < flood_messages; ++index) {
        thread->post_message(ThreadID{1}, EventMessage::create_itc_message(thread->get_thread_id(), nullptr, 0));
    }
    return wait_for([&] { return thread->messages_handled.load(std::memory_order_acquire) >= flood_messages; }, 10 * wait_milliseconds);
}

} // namespaces

// The flood is real: an ordinary timer does not run at all while the messages are handled, because its event waits
// until the queue is empty. Without this, the next test could pass because the thread was never kept busy.
TEST_F(TimerTest, AnOrdinaryTimerDoesNotRunWhileAThreadThatPrioritisesDataIsFlooded) {
    auto thread = ApplicationThread::create<FloodedThread>(logger_->logger, *reactor_, FloodedThreadTimer::Ordinary);
    reactor_->register_thread(thread);
    start_reactor();
    ASSERT_TRUE(flood(thread, [this](const std::function<bool()>& pred, int timeout_ms) { return wait_for(pred, timeout_ms); }));
    EXPECT_EQ(thread->timer_runs_during_the_flood.load(), 0);
}

// About 600 ms of work and a 20 ms timer: some thirty intervals pass while the thread serves its messages first. Within
// half an interval of the last message, the timer runs once for all of them, not thirty times back to back. Exactly once
// is not asked for, in case the timer's next ring falls in that half interval on a loaded machine.
TEST_F(TimerTest, AThreadServingDataFirstRunsItsTimerOnceAfterAFlood) {
    auto thread = ApplicationThread::create<FloodedThread>(logger_->logger, *reactor_, FloodedThreadTimer::Ordinary);
    reactor_->register_thread(thread);
    start_reactor();
    ASSERT_TRUE(flood(thread, [this](const std::function<bool()>& pred, int timeout_ms) { return wait_for(pred, timeout_ms); }));
    std::this_thread::sleep_for(flood_timer_interval);
    const int runs = thread->timer_runs_soon_after_the_flood.load();
    EXPECT_GE(runs, 1) << "the timer did not run after the flood";
    EXPECT_LE(runs, 2) << "the rings of the timer that came during the flood each waited in the queue, and each ran";
}

// ThreeTimersFloodedThread -- a thread that serves data first, with three recurring timers of 1, 5 and 20 ms, flooded
// with the same messages as FloodedThread. Each timer has its own number saying a ring of it is waiting, so a ring of
// one held back must not hold back the others: after the flood, each runs, and none more than a few times at once.

constexpr std::array<std::chrono::milliseconds, 3> three_timer_intervals{std::chrono::milliseconds(1), std::chrono::milliseconds(5),
                                                                         std::chrono::milliseconds(20)};

class ThreeTimersFloodedThread : public ApplicationThread {
  public:
    ThreeTimersFloodedThread(ConstructorToken token, QuillLogger& logger, Reactor& reactor)
        : ApplicationThread(token, logger, reactor, "ThreeTimersThread", ThreadID{1}, make_queue_config(), make_allocator_config("ThreeTimersPool"),
                            ApplicationThreadConfiguration{}) {}

    std::atomic<int> messages_handled{0};
    std::atomic<bool> timer_started{false};
    std::atomic<int64_t> flood_ended_ns{0};
    std::array<std::atomic<int>, 3> runs_soon_after_the_flood{};

  protected:
    bool prioritise_data_over_timers() const override {
        return true;
    }

    void on_app_ready_event() override {
        for (size_t index = 0; index < ids_.size(); ++index) {
            ids_.at(index) = create_timer(TimerType(TimerType::Recurring));
            start_timer(ids_.at(index), three_timer_intervals.at(index));
        }
        timer_started.store(true, std::memory_order_release);
    }

    void on_timer_event(TimerID id) override {
        const int64_t ended_ns = flood_ended_ns.load(std::memory_order_acquire);
        const int64_t now_ns = std::chrono::steady_clock::now().time_since_epoch().count();
        // Half a millisecond: within that, each timer can have run only for the rings that waited through the flood.
        if (ended_ns == 0 || now_ns - ended_ns >= std::chrono::nanoseconds(std::chrono::microseconds(500)).count()) {
            return;
        }
        for (size_t index = 0; index < ids_.size(); ++index) {
            if (ids_.at(index) == id) {
                runs_soon_after_the_flood.at(index).fetch_add(1, std::memory_order_acq_rel);
            }
        }
    }

    void on_itc_message(const EventMessage& /*message*/) override {
        const auto until = std::chrono::steady_clock::now() + flood_message_cost;
        while (std::chrono::steady_clock::now() < until) {}
        if (messages_handled.fetch_add(1, std::memory_order_acq_rel) + 1 == flood_messages) {
            flood_ended_ns.store(std::chrono::steady_clock::now().time_since_epoch().count(), std::memory_order_release);
        }
    }

  private:
    std::array<TimerID, 3> ids_{};
};

// Some 600, 120 and 30 intervals of the three timers pass during the flood. Each timer runs once for all of them, and at
// most twice, in case its own next ring falls in the half millisecond after the flood.
TEST_F(TimerTest, EachOfABusyThreadsTimersRunsOnceAfterAFloodWhateverItsInterval) {
    auto thread = ApplicationThread::create<ThreeTimersFloodedThread>(logger_->logger, *reactor_);
    reactor_->register_thread(thread);
    start_reactor();
    ASSERT_TRUE(wait_for([&] { return thread->timer_started.load(std::memory_order_acquire); }));
    for (int index = 0; index < flood_messages; ++index) {
        thread->post_message(ThreadID{1}, EventMessage::create_itc_message(thread->get_thread_id(), nullptr, 0));
    }
    ASSERT_TRUE(wait_for([&] { return thread->messages_handled.load(std::memory_order_acquire) >= flood_messages; }, 10 * wait_milliseconds));
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
    for (size_t index = 0; index < three_timer_intervals.size(); ++index) {
        const int runs = thread->runs_soon_after_the_flood.at(index).load();
        EXPECT_GE(runs, 1) << "the timer of " << three_timer_intervals.at(index).count() << " ms did not run after the flood";
        EXPECT_LE(runs, 2) << "the timer of " << three_timer_intervals.at(index).count() << " ms ran " << runs << " times at once after the flood";
    }
}

// About 600 ms of work and a 20 ms timer: the timer checked between messages runs throughout, about 30 times. At
// least 15 is asked for, so that a slow or loaded machine does not fail the test.
TEST_F(TimerTest, ATimerCheckedBetweenMessagesRunsWhileTheThreadIsFlooded) {
    auto thread = ApplicationThread::create<FloodedThread>(logger_->logger, *reactor_, FloodedThreadTimer::CheckedBetweenMessages);
    reactor_->register_thread(thread);
    start_reactor();
    ASSERT_TRUE(flood(thread, [this](const std::function<bool()>& pred, int timeout_ms) { return wait_for(pred, timeout_ms); }));
    EXPECT_GE(thread->timer_runs_during_the_flood.load(), 15);
}

// With nothing to do, the timer checked between messages runs from its queued event alone, at its interval and not
// twice as often: over 500 ms of a 20 ms timer, about 25 runs. The bounds allow for a loaded machine.
TEST_F(TimerTest, AnIdleThreadRunsATimerCheckedBetweenMessagesAtItsInterval) {
    auto thread = ApplicationThread::create<FloodedThread>(logger_->logger, *reactor_, FloodedThreadTimer::CheckedBetweenMessages);
    reactor_->register_thread(thread);
    start_reactor();
    ASSERT_TRUE(wait_for([&] { return thread->timer_started.load(std::memory_order_acquire); }));
    const int runs_before = thread->timer_runs.load();
    std::this_thread::sleep_for(std::chrono::milliseconds(500));
    const int runs = thread->timer_runs.load() - runs_before;
    EXPECT_GE(runs, 10);
    EXPECT_LE(runs, 30);
}

// At least one run soon after the slow one shows that the rings that came during it were not lost. At most ten allows for
// the five or so at the timer's own interval, and is far below the fifty that would run if every ring had waited.
TEST_F(TimerTest, SlowHandlerCoalescesExpirations) {
    auto t = ApplicationThread::create<SlowHandlerThread>(logger_->logger, *reactor_);
    reactor_->register_thread(t);
    start_reactor();

    ASSERT_TRUE(wait_for([&] { return t->slow_run_ended_ns.load(std::memory_order_acquire) != 0; })) << "the slow run never finished";
    std::this_thread::sleep_for(slow_handler_window * 5);
    const int runs = t->runs_soon_after_the_slow_run.load(std::memory_order_acquire);
    EXPECT_GE(runs, 1) << "the rings that came during the slow run were lost";
    EXPECT_LE(runs, 10) << "the rings that came during the slow run each waited in the queue, and each ran";
}

// StartedAgainBeforeItsRingIsTakenThread -- on a message, starts a one-off timer of 1 ms, waits long enough that its ring
// is already in the thread's queue, then starts the same timer again for 300 ms. The ring in the queue belongs to the
// first start and must be dropped, so the timer runs once, about 300 ms later, and not at once. This is done on a message
// and not in on_app_ready_event, because on_app_ready_event runs before the reactor enters its event loop: the reactor
// would then receive both starts together, and the first would never ring.

constexpr auto ring_already_queued_wait = std::chrono::milliseconds(50);
constexpr auto second_start_interval = std::chrono::milliseconds(300);

class StartedAgainBeforeItsRingIsTakenThread : public ApplicationThread {
  public:
    StartedAgainBeforeItsRingIsTakenThread(ConstructorToken token, QuillLogger& logger, Reactor& reactor)
        : ApplicationThread(token, logger, reactor, "StartedAgainThread", ThreadID{1}, make_queue_config(), make_allocator_config("StartedAgainPool"),
                            ApplicationThreadConfiguration{}) {}

    std::atomic<int> fire_count{0};
    std::atomic<int64_t> second_start_ns{0};
    std::atomic<int64_t> first_fire_ns{0};

  protected:
    void on_app_ready_event() override {
        id_ = create_timer(TimerType(TimerType::SingleShot));
    }

    void on_itc_message(const EventMessage& /*message*/) override {
        start_timer(id_, std::chrono::milliseconds(1));
        // The thread is busy here, so the first start's ring waits in the queue.
        std::this_thread::sleep_for(ring_already_queued_wait);
        start_timer(id_, second_start_interval);
        second_start_ns.store(std::chrono::steady_clock::now().time_since_epoch().count(), std::memory_order_release);
    }

    void on_timer_event(TimerID id) override {
        if (id != id_) {
            return;
        }
        if (fire_count.fetch_add(1, std::memory_order_acq_rel) == 0) {
            first_fire_ns.store(std::chrono::steady_clock::now().time_since_epoch().count(), std::memory_order_release);
        }
    }

  private:
    TimerID id_{};
};

TEST_F(TimerTest, ARingFromAnEarlierStartIsDropped) {
    auto t = ApplicationThread::create<StartedAgainBeforeItsRingIsTakenThread>(logger_->logger, *reactor_);
    reactor_->register_thread(t);
    start_reactor();
    ASSERT_TRUE(wait_for([&] { return t->get_lifecycle_state().as_tag() == ThreadLifecycleState::Operational; })) << "the thread never became operational";
    t->post_message(ThreadID{1}, EventMessage::create_itc_message(t->get_thread_id(), nullptr, 0));

    ASSERT_TRUE(wait_for([&] { return t->fire_count.load(std::memory_order_acquire) >= 1; })) << "the timer never ran";
    std::this_thread::sleep_for(second_start_interval);
    EXPECT_EQ(t->fire_count.load(std::memory_order_acquire), 1) << "the ring of the first start was not dropped";
    const auto waited = std::chrono::nanoseconds(t->first_fire_ns.load() - t->second_start_ns.load());
    // A little short of the interval is allowed, because the second start was counted just after it was asked for.
    EXPECT_GE(waited, second_start_interval - std::chrono::milliseconds(20))
        << "the timer ran " << std::chrono::duration_cast<std::chrono::milliseconds>(waited).count()
        << " ms after it was started again, which is the ring of the first start";
}

// RunningTimersThread -- records what timer_is_running says at each point in the life of a one-off and a recurring timer.

class RunningTimersThread : public ApplicationThread {
  public:
    RunningTimersThread(ConstructorToken token, QuillLogger& logger, Reactor& reactor)
        : ApplicationThread(token, logger, reactor, "RunningTimersThread", ThreadID{1}, make_queue_config(), make_allocator_config("RunningPool"),
                            ApplicationThreadConfiguration{}) {}

    std::atomic<bool> one_off_running_once_created{true};
    std::atomic<bool> one_off_running_once_started{false};
    std::atomic<bool> one_off_running_in_its_own_handler{true};
    std::atomic<bool> recurring_running_in_its_own_handler{false};
    std::atomic<bool> recurring_running_once_stopped{true};
    std::atomic<bool> done{false};

  protected:
    void on_app_ready_event() override {
        one_off_ = create_timer(TimerType(TimerType::SingleShot));
        recurring_ = create_timer(TimerType(TimerType::Recurring));
        one_off_running_once_created.store(timer_is_running(one_off_));
        start_timer(one_off_, interval);
        one_off_running_once_started.store(timer_is_running(one_off_));
        start_timer(recurring_, interval * 2);
    }

    void on_timer_event(TimerID id) override {
        if (id == one_off_) {
            one_off_running_in_its_own_handler.store(timer_is_running(one_off_));
        } else if (id == recurring_ && !done.load()) {
            recurring_running_in_its_own_handler.store(timer_is_running(recurring_));
            stop_timer(recurring_);
            recurring_running_once_stopped.store(timer_is_running(recurring_));
            done.store(true, std::memory_order_release);
        }
    }

    void on_itc_message(const EventMessage& /*message*/) override {}

  private:
    TimerID one_off_{};
    TimerID recurring_{};
};

// The ring that waited during the slow run is taken at once: within 5 ms of the slow run's end, where the timer's next
// ring of its own would be about 10 ms after it.
TEST_F(TimerTest, ARingThatCameDuringASlowRunRunsTheHandlerAgainAsSoonAsItReturns) {
    auto t = ApplicationThread::create<RunsAgainAtOnceThread>(logger_->logger, *reactor_);
    reactor_->register_thread(t);
    start_reactor();

    ASSERT_TRUE(wait_for([&] { return t->next_run_began_ns.load(std::memory_order_acquire) != 0; })) << "the timer did not run after its slow run";
    const auto gap = std::chrono::nanoseconds(t->next_run_began_ns.load() - t->slow_run_ended_ns.load());
    EXPECT_LT(gap, std::chrono::milliseconds(5)) << "the handler ran again " << std::chrono::duration_cast<std::chrono::microseconds>(gap).count()
                                                 << " us after its slow run, at the timer's next ring: the rings during the slow run were lost";
}

// RungTwiceBeforeEitherRingIsTakenThread -- on a message, starts a one-off timer of 1 ms and waits until its ring is in
// the thread's queue, then starts it again for 1 ms and waits until that ring is in the queue too. The first ring is from
// an earlier start and is dropped; the second is the ring of the timer's current start, and must not be held back by the
// reactor because the first was still waiting. So the timer runs exactly once.

class RungTwiceBeforeEitherRingIsTakenThread : public ApplicationThread {
  public:
    RungTwiceBeforeEitherRingIsTakenThread(ConstructorToken token, QuillLogger& logger, Reactor& reactor)
        : ApplicationThread(token, logger, reactor, "RungTwiceThread", ThreadID{1}, make_queue_config(), make_allocator_config("RungTwicePool"),
                            ApplicationThreadConfiguration{}) {}

    std::atomic<int> fire_count{0};

  protected:
    void on_app_ready_event() override {
        id_ = create_timer(TimerType(TimerType::SingleShot));
    }

    void on_itc_message(const EventMessage& /*message*/) override {
        start_timer(id_, std::chrono::milliseconds(1));
        std::this_thread::sleep_for(ring_already_queued_wait);
        start_timer(id_, std::chrono::milliseconds(1));
        std::this_thread::sleep_for(ring_already_queued_wait);
    }

    void on_timer_event(TimerID id) override {
        if (id == id_) {
            fire_count.fetch_add(1, std::memory_order_acq_rel);
        }
    }

  private:
    TimerID id_{};
};

TEST_F(TimerTest, AOneOffTimerStartedAgainWhileItsEarlierRingWaitsRingsForTheNewStart) {
    auto t = ApplicationThread::create<RungTwiceBeforeEitherRingIsTakenThread>(logger_->logger, *reactor_);
    reactor_->register_thread(t);
    start_reactor();
    ASSERT_TRUE(wait_for([&] { return t->get_lifecycle_state().as_tag() == ThreadLifecycleState::Operational; })) << "the thread never became operational";
    t->post_message(ThreadID{1}, EventMessage::create_itc_message(t->get_thread_id(), nullptr, 0));

    ASSERT_TRUE(wait_for([&] { return t->fire_count.load(std::memory_order_acquire) >= 1; }))
        << "the ring of the second start was held back because the ring of the first was still waiting";
    std::this_thread::sleep_for(ring_already_queued_wait);
    EXPECT_EQ(t->fire_count.load(std::memory_order_acquire), 1) << "the ring of the first start was not dropped";
}

TEST_F(TimerTest, TimerIsRunningSaysWhetherATimerWillRing) {
    auto t = ApplicationThread::create<RunningTimersThread>(logger_->logger, *reactor_);
    reactor_->register_thread(t);
    start_reactor();

    ASSERT_TRUE(wait_for([&] { return t->done.load(std::memory_order_acquire); })) << "the recurring timer never ran";
    EXPECT_FALSE(t->one_off_running_once_created.load()) << "a timer created but not started was said to be running";
    EXPECT_TRUE(t->one_off_running_once_started.load()) << "a started timer was said not to be running";
    EXPECT_FALSE(t->one_off_running_in_its_own_handler.load()) << "a one-off timer was still said to be running when it had rung";
    EXPECT_TRUE(t->recurring_running_in_its_own_handler.load()) << "a recurring timer was said to have stopped when it rang";
    EXPECT_FALSE(t->recurring_running_once_stopped.load()) << "a stopped timer was said to be running";
}

// RefusedTimerCallsThread -- once operational, and so while it handles a message, tries to create a timer and to stop a
// timer it never created, and keeps what it was told.

class RefusedTimerCallsThread : public ApplicationThread {
  public:
    RefusedTimerCallsThread(ConstructorToken token, QuillLogger& logger, Reactor& reactor)
        : ApplicationThread(token, logger, reactor, "RefusedTimerCallsThread", ThreadID{1}, make_queue_config(), make_allocator_config("RefusedPool"),
                            ApplicationThreadConfiguration{}) {}

    std::string creation_refusal;
    std::string foreign_stop_refusal;
    std::atomic<bool> done{false};

  protected:
    void on_itc_message(const EventMessage& /*message*/) override {
        try {
            static_cast<void>(create_timer(TimerType(TimerType::SingleShot)));
        } catch (const PreconditionAssertion& refusal) {
            creation_refusal = refusal.what();
        }
        try {
            // The first timer number of thread 2's block, which this thread (thread 1) cannot have created.
            stop_timer(TimerID(2 * timers_in_a_block + 1));
        } catch (const PreconditionAssertion& refusal) {
            foreign_stop_refusal = refusal.what();
        }
        done.store(true, std::memory_order_release);
    }
};

TEST_F(TimerTest, AThreadCannotCreateATimerOnceOperationalNorUseOneItDidNotCreate) {
    auto t = ApplicationThread::create<RefusedTimerCallsThread>(logger_->logger, *reactor_);
    reactor_->register_thread(t);
    start_reactor();
    ASSERT_TRUE(wait_for([&] { return t->get_lifecycle_state().as_tag() == ThreadLifecycleState::Operational; })) << "the thread never became operational";

    t->post_message(ThreadID{1}, EventMessage::create_itc_message(t->get_thread_id(), nullptr, 0));
    ASSERT_TRUE(wait_for([&] { return t->done.load(std::memory_order_acquire); })) << "the thread never handled the message";
    // The texts are checked because every refusal throws the same exception.
    EXPECT_NE(t->creation_refusal.find("not once it is operational"), std::string::npos) << "refusal: '" << t->creation_refusal << "'";
    EXPECT_NE(t->foreign_stop_refusal.find("which this thread did not create"), std::string::npos) << "refusal: '" << t->foreign_stop_refusal << "'";
}

// DeadlineTableThread -- holds a table of deadlines whose timer is created while the thread initialises. Each message
// adds a deadline of 50 ms, and the thread records whether the table's timer is running before and after the deadline
// is added, and when it passes.

constexpr auto table_deadline = std::chrono::milliseconds(50);

class DeadlineTableThread : public ApplicationThread {
  public:
    DeadlineTableThread(ConstructorToken token, QuillLogger& logger, Reactor& reactor)
        : ApplicationThread(token, logger, reactor, "DeadlineTableThread", ThreadID{1}, make_queue_config(), make_allocator_config("DeadlinePool"),
                            ApplicationThreadConfiguration{}) {}

    std::atomic<bool> ticking_before_any_deadline{true};
    std::atomic<bool> ticking_once_a_deadline_is_held{false};
    std::atomic<int> deadlines_passed{0};
    std::atomic<int> ticks_while_empty{0};
    std::atomic<bool> ticking_once_empty{true};

  protected:
    void on_app_ready_event() override {
        table_.create_timer(*this);
        ticking_before_any_deadline.store(timer_is_running(table_.timer()));
    }

    void on_itc_message(const EventMessage& /*message*/) override {
        static_cast<void>(table_.add(table_deadline, 5));
        ticking_once_a_deadline_is_held.store(timer_is_running(table_.timer()));
    }

    void on_timer_event(TimerID id) override {
        const size_t held = table_.size();
        if (table_.on_timer(id, [this](DeadlineID /*deadline*/, int64_t /*key*/) { deadlines_passed.fetch_add(1); })) {
            if (held == 0) {
                ticks_while_empty.fetch_add(1);
            }
            ticking_once_empty.store(timer_is_running(table_.timer()));
        }
    }

  private:
    DeadlineTable table_{get_logger(), "DeadlineTableThread", 4};
};

// The table's timer runs only while it holds a deadline: it is started by the first deadline added and stopped by the
// tick that finds the table empty.
TEST_F(TimerTest, ATableOfDeadlinesTicksOnlyWhileItHoldsOne) {
    auto t = ApplicationThread::create<DeadlineTableThread>(logger_->logger, *reactor_);
    reactor_->register_thread(t);
    start_reactor();
    ASSERT_TRUE(wait_for([&] { return t->get_lifecycle_state().as_tag() == ThreadLifecycleState::Operational; })) << "the thread never became operational";
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    EXPECT_FALSE(t->ticking_before_any_deadline.load()) << "the table's timer ran before any deadline was added";
    EXPECT_EQ(t->ticks_while_empty.load(), 0);

    for (int round = 0; round < 3; ++round) {
        t->post_message(ThreadID{1}, EventMessage::create_itc_message(t->get_thread_id(), nullptr, 0));
        ASSERT_TRUE(wait_for([&] { return t->deadlines_passed.load() == round + 1; })) << "deadline " << round + 1 << " never passed";
        EXPECT_TRUE(t->ticking_once_a_deadline_is_held.load()) << "adding a deadline did not start the table's timer";
        EXPECT_FALSE(t->ticking_once_empty.load()) << "the table's timer was not stopped once the table was empty";
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    EXPECT_EQ(t->deadlines_passed.load(), 3);
    EXPECT_EQ(t->ticks_while_empty.load(), 0) << "the table's timer ran while the table held nothing";
}

// Adds one deadline at a time, a fixed delay ahead, and records how long after adding it the deadline was acted on.
class DeadlineTimingThread : public ApplicationThread {
  public:
    static constexpr auto delay = std::chrono::milliseconds(50);
    static constexpr int rounds = 5;

    DeadlineTimingThread(ConstructorToken token, QuillLogger& logger, Reactor& reactor)
        : ApplicationThread(token, logger, reactor, "DeadlineTimingThread", ThreadID{1}, make_queue_config(), make_allocator_config("DeadlineTimingPool"),
                            ApplicationThreadConfiguration{}) {}

    std::atomic<int> deadlines_passed{0};
    // Nanoseconds from adding each deadline to acting on it, written by this thread and read once all have passed.
    std::array<std::atomic<int64_t>, rounds> waited_ns{};

  protected:
    void on_app_ready_event() override {
        table_.create_timer(*this);
        add_next();
    }

    void on_itc_message(const EventMessage& /*message*/) override {}

    void on_timer_event(TimerID id) override {
        static_cast<void>(table_.on_timer(id, [this](DeadlineID /*deadline*/, int64_t round) {
            waited_ns[static_cast<size_t>(round)].store(now_ns() - added_ns_);
            deadlines_passed.fetch_add(1);
            if (round + 1 < rounds) {
                add_next();
            }
        }));
    }

  private:
    static int64_t now_ns() {
        return HighResolutionClock::now().time_since_epoch().count();
    }

    void add_next() {
        added_ns_ = now_ns();
        static_cast<void>(table_.add(delay, next_round_++));
    }

    DeadlineTable table_{get_logger(), "DeadlineTimingThread", 4};
    int64_t added_ns_{0};
    int64_t next_round_{0};
};

// Requirement R-0246: a deadline is never acted on before it falls due, and, while its thread has nothing else to do,
// no more than one tick of its table (10 milliseconds) after. The upper bound allows a further 15 milliseconds for the
// reactor thread and this thread to be scheduled.
TEST_F(TimerTest, ADeadlineIsActedOnNoEarlierThanItFallsDueAndWithinATickAfter) {
    auto t = ApplicationThread::create<DeadlineTimingThread>(logger_->logger, *reactor_);
    reactor_->register_thread(t);
    start_reactor();
    ASSERT_TRUE(wait_for([&] { return t->deadlines_passed.load() == DeadlineTimingThread::rounds; }, 5000)) << "not every deadline passed";

    const int64_t due_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(DeadlineTimingThread::delay).count();
    const int64_t latest_ns = due_ns + std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::milliseconds(10 + 15)).count();
    for (int round = 0; round < DeadlineTimingThread::rounds; ++round) {
        const int64_t waited = t->waited_ns[static_cast<size_t>(round)].load();
        EXPECT_GE(waited, due_ns) << "deadline " << round << " was acted on " << (due_ns - waited) / 1000 << " microseconds before it fell due";
        EXPECT_LE(waited, latest_ns) << "deadline " << round << " was acted on " << (waited - due_ns) / 1000 << " microseconds after it fell due";
    }
}

// TimerCreatedTwiceThread -- creates the timer of a table of deadlines while it initialises, then asks the table to
// create it again, and keeps the text of the refusal.

class TimerCreatedTwiceThread : public ApplicationThread {
  public:
    TimerCreatedTwiceThread(ConstructorToken token, QuillLogger& logger, Reactor& reactor)
        : ApplicationThread(token, logger, reactor, "TimerCreatedTwiceThread", ThreadID{1}, make_queue_config(), make_allocator_config("TwicePool"),
                            ApplicationThreadConfiguration{}) {}

    std::string second_creation_refusal;

  protected:
    void on_app_ready_event() override {
        table_.create_timer(*this);
        try {
            table_.create_timer(*this);
        } catch (const PreconditionAssertion& refusal) {
            second_creation_refusal = refusal.what();
        }
    }

    void on_itc_message(const EventMessage& /*message*/) override {}

  private:
    DeadlineTable table_{get_logger(), "TimerCreatedTwiceThread", 4};
};

// A table of deadlines has one timer. Creating it a second time would leave the first timer running with nothing to
// stop it, so the table refuses. The text is checked because every refusal throws the same exception.
TEST_F(TimerTest, ATableOfDeadlinesRefusesToCreateItsTimerTwice) {
    auto t = ApplicationThread::create<TimerCreatedTwiceThread>(logger_->logger, *reactor_);
    reactor_->register_thread(t);
    start_reactor();
    ASSERT_TRUE(wait_for([&] { return t->get_lifecycle_state().as_tag() == ThreadLifecycleState::Operational; })) << "the thread never became operational";
    EXPECT_NE(t->second_creation_refusal.find("its timer is created once"), std::string::npos) << "refusal: '" << t->second_creation_refusal << "'";
}

// Stopping a timer disarms its descriptor, so that the reactor is not woken by rings that the owning thread would only
// drop. The descriptor is read directly: once disarmed, timerfd_gettime reports no time left and no interval. The
// reactor's own timer (owner thread 0) is used so that no thread has to be registered.
TEST_F(TimerTest, DisarmingATimerLeavesItsDescriptorWithNoTimeLeft) {
    const Timer timer(ThreadID{0}, TimerID{1}, TimerType(TimerType::Recurring));
    TimerHandler handler(timer, *reactor_, nullptr);

    handler.arm(long_interval, TimerArmingNumber(1));
    itimerspec armed{};
    ASSERT_EQ(::timerfd_gettime(handler.get_fd(), &armed), 0);
    EXPECT_TRUE(armed.it_value.tv_sec != 0 || armed.it_value.tv_nsec != 0) << "arming left the descriptor with no time to run";
    EXPECT_TRUE(armed.it_interval.tv_sec != 0 || armed.it_interval.tv_nsec != 0) << "a recurring timer was armed with no interval";

    handler.disarm();
    itimerspec disarmed{};
    ASSERT_EQ(::timerfd_gettime(handler.get_fd(), &disarmed), 0);
    EXPECT_EQ(disarmed.it_value.tv_sec, 0);
    EXPECT_EQ(disarmed.it_value.tv_nsec, 0) << "the descriptor still has time to run, so it will ring";
    EXPECT_EQ(disarmed.it_interval.tv_sec, 0);
    EXPECT_EQ(disarmed.it_interval.tv_nsec, 0) << "the descriptor still has an interval, so it will ring again";
}

// CheckedAndQueuedThread -- a recurring timer of 20 ms that is also checked between messages, and a first message whose
// handler takes 45 ms. While it runs, the timer's ring is put in the queue. The second message then finds the interval
// passed and runs the timer before it, and the ring, reached straight after, comes within half an interval of that run.
// The thread records the time of every run of the timer.

constexpr auto checked_and_queued_interval = std::chrono::milliseconds(20);
constexpr auto checked_and_queued_slow_message = std::chrono::milliseconds(45);

class CheckedAndQueuedThread : public ApplicationThread {
  public:
    CheckedAndQueuedThread(ConstructorToken token, QuillLogger& logger, Reactor& reactor)
        : ApplicationThread(token, logger, reactor, "CheckedAndQueuedThread", ThreadID{1}, make_queue_config(), make_allocator_config("CheckedPool"),
                            ApplicationThreadConfiguration{}) {}

    std::atomic<int> messages_handled{0};
    mutable std::mutex runs_mutex;
    std::vector<int64_t> run_times_ns;

  protected:
    void on_app_ready_event() override {
        timer_id_ = create_recurring_timer_checked_between_messages();
        start_timer(timer_id_, checked_and_queued_interval);
    }

    void on_timer_event(TimerID /*id*/) override {
        const std::lock_guard lock(runs_mutex);
        run_times_ns.push_back(std::chrono::steady_clock::now().time_since_epoch().count());
    }

    void on_itc_message(const EventMessage& /*message*/) override {
        if (messages_handled.load(std::memory_order_acquire) == 0) {
            std::this_thread::sleep_for(checked_and_queued_slow_message);
        }
        messages_handled.fetch_add(1, std::memory_order_acq_rel);
    }

  private:
    TimerID timer_id_{};
};

// A timer checked between messages also has its rings put in the queue. A ring that is reached within half an interval
// of the timer's last run is dropped, so the handler never runs twice in quick succession. Without that, the second
// message's check and the waiting ring run the handler back to back.
TEST_F(TimerTest, ATimerCheckedBetweenMessagesDoesNotRunAgainForARingReachedJustAfterARun) {
    auto t = ApplicationThread::create<CheckedAndQueuedThread>(logger_->logger, *reactor_);
    reactor_->register_thread(t);
    start_reactor();
    ASSERT_TRUE(wait_for([&] { return t->get_lifecycle_state().as_tag() == ThreadLifecycleState::Operational; })) << "the thread never became operational";

    t->post_message(ThreadID{1}, EventMessage::create_itc_message(t->get_thread_id(), nullptr, 0));
    t->post_message(ThreadID{1}, EventMessage::create_itc_message(t->get_thread_id(), nullptr, 0));
    ASSERT_TRUE(wait_for([&] { return t->messages_handled.load(std::memory_order_acquire) == 2; })) << "the thread never handled both messages";
    // The second message's check runs the timer, and its next run is at the next ring after the dropped one, which can
    // be most of an interval later. The test waits for that run rather than for a fixed time, because on a busy machine
    // the next ring can come after any fixed wait short enough to keep the test quick. If the dropped ring were run
    // instead, the second run would come straight after the first, and the check of the gaps below would find it.
    ASSERT_TRUE(wait_for([&] {
        const std::lock_guard lock(t->runs_mutex);
        return t->run_times_ns.size() >= 2U;
    })) << "the timer did not run often enough for the test to mean anything";

    const std::lock_guard lock(t->runs_mutex);
    const int64_t half_interval_ns = std::chrono::nanoseconds(checked_and_queued_interval).count() / 2;
    for (size_t index = 1; index < t->run_times_ns.size(); ++index) {
        const int64_t gap_ns = t->run_times_ns[index] - t->run_times_ns[index - 1];
        EXPECT_GE(gap_ns, half_interval_ns) << "runs " << index << " and " << index + 1 << " were only " << gap_ns / 1000 << " microseconds apart";
    }
}

// DataFirstOrderThread -- serves its data first. Its first message starts a one-off timer of 5 ms and then takes
// 100 ms, so the timer's ring is put in the queue while it runs. A second message is posted 30 ms into the first,
// behind the ring. The thread records the order in which it dealt with the three.

constexpr auto data_first_timer = std::chrono::milliseconds(5);
constexpr auto data_first_slow_message = std::chrono::milliseconds(100);
constexpr auto data_first_second_message_after = std::chrono::milliseconds(30);

class DataFirstOrderThread : public ApplicationThread {
  public:
    DataFirstOrderThread(ConstructorToken token, QuillLogger& logger, Reactor& reactor)
        : ApplicationThread(token, logger, reactor, "DataFirstOrderThread", ThreadID{1}, make_queue_config(), make_allocator_config("DataFirstPool"),
                            ApplicationThreadConfiguration{}) {}

    std::atomic<bool> first_message_started{false};
    mutable std::mutex order_mutex;
    std::string order; // "1" and "2" for the messages, "T" for the timer

  protected:
    bool prioritise_data_over_timers() const override {
        return true;
    }

    void on_app_ready_event() override {
        timer_id_ = create_timer(TimerType(TimerType::SingleShot));
    }

    void on_timer_event(TimerID /*id*/) override {
        const std::lock_guard lock(order_mutex);
        order += 'T';
    }

    void on_itc_message(const EventMessage& /*message*/) override {
        if (!first_message_started.load(std::memory_order_acquire)) {
            start_timer(timer_id_, data_first_timer);
            first_message_started.store(true, std::memory_order_release);
            std::this_thread::sleep_for(data_first_slow_message);
            const std::lock_guard lock(order_mutex);
            order += '1';
            return;
        }
        const std::lock_guard lock(order_mutex);
        order += '2';
    }

  private:
    TimerID timer_id_{};
};

// A thread that serves its data first deals with every data message it finds waiting before any timer event, even one
// put in the queue ahead of them.
TEST_F(TimerTest, AThreadServingDataFirstHandlesAMessageQueuedBehindARingBeforeTheRing) {
    auto t = ApplicationThread::create<DataFirstOrderThread>(logger_->logger, *reactor_);
    reactor_->register_thread(t);
    start_reactor();
    ASSERT_TRUE(wait_for([&] { return t->get_lifecycle_state().as_tag() == ThreadLifecycleState::Operational; })) << "the thread never became operational";

    t->post_message(ThreadID{1}, EventMessage::create_itc_message(t->get_thread_id(), nullptr, 0));
    ASSERT_TRUE(wait_for([&] { return t->first_message_started.load(std::memory_order_acquire); })) << "the thread never began the first message";
    std::this_thread::sleep_for(data_first_second_message_after);
    t->post_message(ThreadID{1}, EventMessage::create_itc_message(t->get_thread_id(), nullptr, 0));
    ASSERT_TRUE(wait_for([&] {
        const std::lock_guard lock(t->order_mutex);
        return t->order.size() == 3;
    })) << "the thread did not deal with both messages and the timer";

    const std::lock_guard lock(t->order_mutex);
    EXPECT_EQ(t->order, "12T") << "the timer event was dealt with before a data message that was waiting";
}

// AllTheTimersThread -- creates every timer its block of timer numbers allows, timers_in_a_block - 1 of them, while it
// initialises, then asks for one more and keeps the text of the refusal.

class AllTheTimersThread : public ApplicationThread {
  public:
    AllTheTimersThread(ConstructorToken token, QuillLogger& logger, Reactor& reactor)
        : ApplicationThread(token, logger, reactor, "AllTheTimersThread", ThreadID{1}, make_queue_config(), make_allocator_config("AllTimersPool"),
                            ApplicationThreadConfiguration{}) {}

    std::atomic<int> created{0};
    std::string one_more_refusal;

  protected:
    void on_app_ready_event() override {
        for (int index = 0; index < timers_in_a_block - 1; ++index) {
            static_cast<void>(create_timer(TimerType(TimerType::SingleShot)));
            created.fetch_add(1, std::memory_order_relaxed);
        }
        try {
            static_cast<void>(create_timer(TimerType(TimerType::SingleShot)));
        } catch (const PreconditionAssertion& refusal) {
            one_more_refusal = refusal.what();
        }
    }

    void on_itc_message(const EventMessage& /*message*/) override {}
};

// A thread's timers are numbered from its own block of timers_in_a_block numbers, the first of which is not used, so it
// may create timers_in_a_block - 1 of them; one more would take a number from the next thread's block. Each timer has a
// descriptor, so the test first raises its own limit on open descriptors to make room for them all. It fails, rather
// than being skipped, on a machine whose hard limit is too low, so that the check is never silently left out. The limit
// is not put back afterwards, because the timers' descriptors stay open until the reactor is destroyed in TearDown.
TEST_F(TimerTest, AThreadCannotCreateMoreTimersThanItsBlockOfNumbersHolds) {
    constexpr rlim_t descriptors_needed = timers_in_a_block + 1024;
    rlimit limit{};
    ASSERT_EQ(::getrlimit(RLIMIT_NOFILE, &limit), 0);
    if (limit.rlim_cur < descriptors_needed) {
        ASSERT_GE(limit.rlim_max, descriptors_needed) << "this test needs " << descriptors_needed << " open descriptors and the hard limit here is "
                                                      << limit.rlim_max << "; raise it (ulimit -Hn) to run the test";
        limit.rlim_cur = descriptors_needed;
        ASSERT_EQ(::setrlimit(RLIMIT_NOFILE, &limit), 0);
    }

    make_reactor(std::chrono::milliseconds(20'000));
    auto t = ApplicationThread::create<AllTheTimersThread>(logger_->logger, *reactor_);
    reactor_->register_thread(t);
    start_reactor();
    ASSERT_TRUE(wait_for([&] { return t->get_lifecycle_state().as_tag() == ThreadLifecycleState::Operational; }, 20'000))
        << "the thread never became operational";

    EXPECT_EQ(t->created.load(), timers_in_a_block - 1);
    EXPECT_NE(t->one_more_refusal.find("the most one thread may"), std::string::npos) << "refusal: '" << t->one_more_refusal << "'";
}

} // namespaces

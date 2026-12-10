// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <fcntl.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

#include <gtest/gtest.h>

#include <pubsub_itc_fw/ApplicationThread.hpp>
#include <pubsub_itc_fw/ApplicationThreadConfiguration.hpp>
#include <pubsub_itc_fw/EventMessage.hpp>
#include <pubsub_itc_fw/QueueConfiguration.hpp>
#include <pubsub_itc_fw/QuillLogger.hpp>
#include <pubsub_itc_fw/Reactor.hpp>
#include <pubsub_itc_fw/ReactorConfiguration.hpp>
#include <pubsub_itc_fw/ServiceRegistry.hpp>
#include <pubsub_itc_fw/ThreadID.hpp>
#include <pubsub_itc_fw/TimerID.hpp>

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

// Short enough that a few hundred armings take under a second, long enough that the
// reactor drains each expiry and its reap command comfortably between firings.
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

// OneOffTimerThread -- starts a single one-off timer in on_app_ready_event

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
        one_off_id = start_one_off_timer(interval);
    }

    void on_timer_event(TimerID id) override {
        const std::lock_guard lock(ids_mutex);
        fired_ids.push_back(id);
        fire_count.fetch_add(1, std::memory_order_release);
    }

    void on_itc_message(const EventMessage& /*message*/) override {}
};

// Starts a one-off timer of no interval in on_app_ready_event: a timer that is already due, as a caller arming a timer
// for a deadline that has just arrived asks for.
class ZeroIntervalTimerThread : public ApplicationThread {
  public:
    ZeroIntervalTimerThread(ConstructorToken token, QuillLogger& logger, Reactor& reactor)
        : ApplicationThread(token, logger, reactor, "ZeroIntervalTimerThread", ThreadID{1}, make_queue_config(), make_allocator_config("ZeroPool"),
                            ApplicationThreadConfiguration{}) {}

    std::atomic<int> fire_count{0};

  protected:
    void on_app_ready_event() override {
        static_cast<void>(start_one_off_timer(std::chrono::microseconds{0}));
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
    ASSERT_EQ(t->fired_ids.size(), 1u);
    EXPECT_EQ(t->fired_ids[0], t->one_off_id);
    EXPECT_TRUE(t->one_off_id.is_valid());
}

// RecurringTimerThread -- starts a recurring timer; self-cancels at cancel_after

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
        recurring_id = start_recurring_timer(interval);
    }

    void on_timer_event(TimerID id) override {
        if (id != recurring_id) {
            return;
        }
        const int n = fire_count.fetch_add(1, std::memory_order_acq_rel) + 1;
        if (n >= cancel_after) {
            cancel_timer(recurring_id);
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

    // Allow time for the cancel command to be processed by the reactor.
    std::this_thread::sleep_for(interval * 2);
    const int stable_count = t->fire_count.load(std::memory_order_acquire);

    std::this_thread::sleep_for(interval * 3);
    EXPECT_EQ(t->fire_count.load(std::memory_order_acquire), stable_count) << "Recurring timer continued to fire after cancel";
}

// CancelBeforeExpiryThread -- starts a one-off and cancels it immediately

class CancelBeforeExpiryThread : public ApplicationThread {
  public:
    CancelBeforeExpiryThread(ConstructorToken token, QuillLogger& logger, Reactor& reactor)
        : ApplicationThread(token, logger, reactor, "CancelBeforeExpiryThread", ThreadID{1}, make_queue_config(), make_allocator_config("CancelPool"),
                            ApplicationThreadConfiguration{}) {}

    std::atomic<bool> ready{false};
    std::atomic<int> fire_count{0};

  protected:
    void on_app_ready_event() override {
        const TimerID id = start_one_off_timer(long_interval);
        cancel_timer(id);
        ready.store(true, std::memory_order_release);
    }

    void on_timer_event(TimerID /*id*/) override {
        fire_count.fetch_add(1, std::memory_order_release);
    }

    void on_itc_message(const EventMessage& /*message*/) override {}
};

// Starts and cancels many timers, one after another, so that the reactor deletes many timer descriptors while another
// thread of the process is opening and closing files.
class ManyCancelledTimersThread : public ApplicationThread {
  public:
    static constexpr int timers = 20'000;

    ManyCancelledTimersThread(ConstructorToken token, QuillLogger& logger, Reactor& reactor)
        : ApplicationThread(token, logger, reactor, "ManyCancelledTimersThread", ThreadID{1}, make_queue_config(), make_allocator_config("ManyCancelPool"),
                            ApplicationThreadConfiguration{}) {}

    std::atomic<bool> done{false};

  protected:
    void on_app_ready_event() override {
        for (int timer = 0; timer < timers; ++timer) {
            cancel_timer(start_one_off_timer(long_interval));
        }
        // A last timer to fire, so that every cancel before it has been dealt with by the time it does.
        start_one_off_timer(interval);
    }

    void on_timer_event(TimerID /*id*/) override {
        done.store(true, std::memory_order_release);
    }

    void on_itc_message(const EventMessage& /*message*/) override {}
};

// docs/bug_list.md, BUG-0295: a cancelled timer's descriptor must be closed once only. Closed twice, the second close can
// fall on a file another thread opened in between with the same number, and close it under that thread. The test's own
// thread opens, checks and closes /dev/null over and over while the reactor deletes 20,000 timers, and counts each time it
// found its own descriptor closed by someone else.
TEST_F(TimerTest, ACancelledTimersDescriptorIsClosedOnceSoNoOtherThreadsFileIsClosed) {
    // The thread starts and cancels all 20,000 timers before it reports itself ready. That takes under 2 seconds in an
    // ordinary build and more in a build instrumented for coverage, so the thread is given 30 seconds, not 2.
    make_reactor(std::chrono::seconds(30));
    auto t = ApplicationThread::create<ManyCancelledTimersThread>(logger_->logger, *reactor_);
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
    ASSERT_TRUE(t->done.load(std::memory_order_acquire)) << "the timers were not all dealt with within a minute";
    EXPECT_EQ(closed_under_this_thread, 0) << "of " << opened << " files this thread opened, " << closed_under_this_thread
                                           << " were closed by another thread: a descriptor closed twice";
}

TEST_F(TimerTest, CancelledOneOffTimerNeverFires) {
    auto t = ApplicationThread::create<CancelBeforeExpiryThread>(logger_->logger, *reactor_);
    reactor_->register_thread(t);
    start_reactor();

    ASSERT_TRUE(wait_for([&] { return t->ready.load(std::memory_order_acquire); })) << "Thread did not reach on_app_ready_event";

    std::this_thread::sleep_for(long_interval + interval);
    EXPECT_EQ(t->fire_count.load(std::memory_order_acquire), 0) << "Cancelled timer fired";
}

// CancelUnsetTimerThread -- cancels a default-constructed (never-armed) TimerID,
// then arms a real one. Cancelling id 0 must be a harmless no-op: id 0 is the
// invalid sentinel and must never collide with a real timer (e.g. the reactor
// backstop), so the reactor keeps running and the real timer still fires.

class CancelUnsetTimerThread : public ApplicationThread {
  public:
    CancelUnsetTimerThread(ConstructorToken token, QuillLogger& logger, Reactor& reactor)
        : ApplicationThread(token, logger, reactor, "CancelUnsetTimerThread", ThreadID{1}, make_queue_config(), make_allocator_config("CancelUnsetPool"),
                            ApplicationThreadConfiguration{}) {}

    std::atomic<int> fire_count{0};
    TimerID real_id{};

  protected:
    void on_app_ready_event() override {
        cancel_timer(TimerID{}); // never-armed / unset -- must be a no-op, not a crash
        real_id = start_one_off_timer(interval);
    }

    void on_timer_event(TimerID id) override {
        if (id == real_id) {
            fire_count.fetch_add(1, std::memory_order_release);
        }
    }

    void on_itc_message(const EventMessage& /*message*/) override {}
};

TEST_F(TimerTest, CancellingUnsetTimerIsHarmless) {
    auto t = ApplicationThread::create<CancelUnsetTimerThread>(logger_->logger, *reactor_);
    reactor_->register_thread(t);
    start_reactor();

    ASSERT_TRUE(wait_for([&] { return t->fire_count.load(std::memory_order_acquire) >= 1; }))
        << "Reactor did not survive cancelling an unset timer, or the real timer never fired";
    EXPECT_FALSE(reactor_->is_finished()) << "Reactor terminated after cancelling an unset timer";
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
        alpha_id = start_one_off_timer(interval);
        beta_id = start_one_off_timer(interval * 2);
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

// RescheduleTimerThread -- reschedule a one-off by starting a fresh one from the callback

class RescheduleTimerThread : public ApplicationThread {
  public:
    RescheduleTimerThread(ConstructorToken token, QuillLogger& logger, Reactor& reactor)
        : ApplicationThread(token, logger, reactor, "RescheduleTimerThread", ThreadID{1}, make_queue_config(), make_allocator_config("ReschedulePool"),
                            ApplicationThreadConfiguration{}) {}

    std::atomic<int> fire_count{0};
    TimerID current_id{};

  protected:
    void on_app_ready_event() override {
        current_id = start_one_off_timer(interval);
    }

    void on_timer_event(TimerID id) override {
        if (id != current_id) {
            return;
        }
        const int n = fire_count.fetch_add(1, std::memory_order_acq_rel) + 1;
        if (n == 1) {
            // On the first fire, reschedule: a fresh one-off with a new id.
            current_id = start_one_off_timer(interval);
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
            ids_[index] = start_one_off_timer(interval + std::chrono::milliseconds(10 * index));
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

// CancelOneOfTwoThread -- two recurring timers; cancel one, the other keeps firing.
// Exercises cancel_timer_fd removing a single timerfd while leaving the thread's
// other timer registered.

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
        keep_id = start_recurring_timer(interval);
        drop_id = start_recurring_timer(interval);
    }

    void on_timer_event(TimerID id) override {
        if (id == keep_id) {
            const int n = keep_count.fetch_add(1, std::memory_order_acq_rel) + 1;
            if (n == 2 && !dropped.load(std::memory_order_acquire)) {
                cancel_timer(drop_id);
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

// SlowHandlerThread -- a recurring timer whose handler is slower than the interval,
// so the reactor reads multiple expirations at once. Exercises the coalescing
// branch in TimerHandler (expirations > 1 delivered as a single event).

class SlowHandlerThread : public ApplicationThread {
  public:
    SlowHandlerThread(ConstructorToken token, QuillLogger& logger, Reactor& reactor)
        : ApplicationThread(token, logger, reactor, "SlowHandlerThread", ThreadID{1}, make_queue_config(), make_allocator_config("SlowHandlerPool"),
                            ApplicationThreadConfiguration{}) {}

    std::atomic<int> fire_count{0};
    std::atomic<bool> done{false};
    TimerID recurring_id{};

  protected:
    void on_app_ready_event() override {
        recurring_id = start_recurring_timer(std::chrono::milliseconds(20));
    }

    void on_timer_event(TimerID id) override {
        if (id != recurring_id || done.load(std::memory_order_acquire)) {
            return; // once cancelled, drain any queued backlog without sleeping
        }
        const int n = fire_count.fetch_add(1, std::memory_order_acq_rel) + 1;
        // Block long enough that several timerfd expirations accumulate before the
        // next read, so the reactor coalesces them into one delivered event.
        std::this_thread::sleep_for(std::chrono::milliseconds(40));
        if (n >= 3) {
            cancel_timer(recurring_id);
            done.store(true, std::memory_order_release);
        }
    }

    void on_itc_message(const EventMessage& /*message*/) override {}
};

// RearmingOneOffThread -- re-arms a one-off from its own callback a fixed number of
// times, then stops. This is the shape a gateway uses for a periodic report it wants to
// reschedule from the callback, and it is the shape that leaked: a fired single-shot
// stays armed in no sense at all, but until the reactor reaped it the descriptor, the
// epoll registration and both timer-registry entries lived for the life of the process.

class RearmingOneOffThread : public ApplicationThread {
  public:
    static constexpr int target_armings = 250;

    RearmingOneOffThread(ConstructorToken token, QuillLogger& logger, Reactor& reactor)
        : ApplicationThread(token, logger, reactor, "RearmingOneOffThread", ThreadID{1}, make_queue_config(), make_allocator_config("RearmingPool"),
                            ApplicationThreadConfiguration{}) {}

    std::atomic<int> armings{0};

  protected:
    void on_app_ready_event() override {
        current_id_ = start_one_off_timer(rearm_interval);
        armings.fetch_add(1, std::memory_order_release);
    }

    void on_timer_event(TimerID id) override {
        if (id != current_id_) {
            return;
        }
        if (armings.load(std::memory_order_acquire) >= target_armings) {
            return;
        }
        current_id_ = start_one_off_timer(rearm_interval);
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

    // Each reap is a control command, so the last few are still in flight when the final
    // arming is counted. Wait for the total to settle rather than sampling once.
    ASSERT_TRUE(wait_for([&] { return open_descriptors() <= before_reactor + reactor_descriptor_allowance; }))
        << open_descriptors() << " descriptors open after " << RearmingOneOffThread::target_armings << " armings; there were " << before_reactor
        << " before the reactor started, so a spent single-shot timer is not being released";
}

TEST_F(TimerTest, AFiredOneOffTimerReleasesItsTimerDescriptor) {
    // Counted before the one-off exists: the reactor's own backstop timer, and any timer descriptor that
    // something else in this process holds. Earlier tests may leave some open on purpose -- a reactor
    // kept alive because a test abandoned a thread keeps its backstop -- so the count is not assumed.
    const size_t timer_descriptors_before = open_timer_descriptors();
    auto t = ApplicationThread::create<OneOffTimerThread>(logger_->logger, *reactor_);
    reactor_->register_thread(t);
    start_reactor();

    ASSERT_TRUE(wait_for([&] { return t->fire_count.load(std::memory_order_acquire) >= 1; })) << "One-off timer never fired";

    // The reactor's own backstop timer is recurring and stays. Nothing else should:
    // the one-off has fired, so its descriptor is disarmed and must have been closed.
    ASSERT_TRUE(wait_for([&] { return open_timer_descriptors() <= timer_descriptors_before; }))
        << open_timer_descriptors() << " timer descriptors still open after the one-off fired, against " << timer_descriptors_before << " before it was armed";
}

// FloodedThread -- a thread that, like the sequencer, prioritises data over timers, and is sent more messages than it
// can handle at once: each takes about a millisecond. It counts how often its recurring timer runs while the messages
// are still being handled. The timer is either an ordinary one or one checked between messages.

constexpr int flood_messages = 600;
constexpr auto flood_message_cost = std::chrono::milliseconds(1);
constexpr auto flood_timer_interval = std::chrono::milliseconds(20);

class FloodedThread : public ApplicationThread {
  public:
    FloodedThread(ConstructorToken token, QuillLogger& logger, Reactor& reactor, bool checked_between_messages)
        : ApplicationThread(token, logger, reactor, "FloodedThread", ThreadID{1}, make_queue_config(), make_allocator_config("FloodedPool"),
                            ApplicationThreadConfiguration{})
        , checked_between_messages_(checked_between_messages) {}

    std::atomic<int> messages_handled{0};
    std::atomic<int> timer_runs_during_the_flood{0};
    std::atomic<int> timer_runs{0};
    std::atomic<bool> timer_started{false};

  protected:
    bool prioritise_data_over_timers() const override {
        return true;
    }

    void on_app_ready_event() override {
        timer_id_ =
            checked_between_messages_ ? start_recurring_timer_checked_between_messages(flood_timer_interval) : start_recurring_timer(flood_timer_interval);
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
    }

    void on_itc_message(const EventMessage& /*message*/) override {
        const auto until = std::chrono::steady_clock::now() + flood_message_cost;
        while (std::chrono::steady_clock::now() < until) {}
        messages_handled.fetch_add(1, std::memory_order_acq_rel);
    }

  private:
    const bool checked_between_messages_;
    TimerID timer_id_{};
};

namespace {

// Starts the thread, then sends it every message at once, faster than it handles them, and waits until it has handled
// them all.
bool flood(const std::shared_ptr<FloodedThread>& thread, const std::function<bool(std::function<bool()>, int)>& wait_for) {
    if (!wait_for([&] { return thread->timer_started.load(std::memory_order_acquire); }, wait_milliseconds)) {
        return false;
    }
    for (int index = 0; index < flood_messages; ++index) {
        thread->post_message(ThreadID{1}, EventMessage::create_itc_message(thread->get_thread_id(), nullptr, 0));
    }
    return wait_for([&] { return thread->messages_handled.load(std::memory_order_acquire) >= flood_messages; }, 10 * wait_milliseconds);
}

} // namespaces

// The flood is real: an ordinary timer does not run at all while the messages are handled, because its event waits
// until the queue is empty. Without this, the next test could pass because the thread was never kept busy.
TEST_F(TimerTest, AnOrdinaryTimerDoesNotRunWhileAThreadThatPrioritisesDataIsFlooded) {
    auto thread = ApplicationThread::create<FloodedThread>(logger_->logger, *reactor_, false);
    reactor_->register_thread(thread);
    start_reactor();
    ASSERT_TRUE(flood(thread, [this](const std::function<bool()>& pred, int timeout_ms) { return wait_for(pred, timeout_ms); }));
    EXPECT_EQ(thread->timer_runs_during_the_flood.load(), 0);
}

// About 600 ms of work and a 20 ms timer: the timer checked between messages runs throughout, about 30 times. At
// least 15 is asked for, so that a slow or loaded machine does not fail the test.
TEST_F(TimerTest, ATimerCheckedBetweenMessagesRunsWhileTheThreadIsFlooded) {
    auto thread = ApplicationThread::create<FloodedThread>(logger_->logger, *reactor_, true);
    reactor_->register_thread(thread);
    start_reactor();
    ASSERT_TRUE(flood(thread, [this](const std::function<bool()>& pred, int timeout_ms) { return wait_for(pred, timeout_ms); }));
    EXPECT_GE(thread->timer_runs_during_the_flood.load(), 15);
}

// With nothing to do, the timer checked between messages runs from its queued event alone, at its interval and not
// twice as often: over 500 ms of a 20 ms timer, about 25 runs. The bounds allow for a loaded machine.
TEST_F(TimerTest, AnIdleThreadRunsATimerCheckedBetweenMessagesAtItsInterval) {
    auto thread = ApplicationThread::create<FloodedThread>(logger_->logger, *reactor_, true);
    reactor_->register_thread(thread);
    start_reactor();
    ASSERT_TRUE(wait_for([&] { return thread->timer_started.load(std::memory_order_acquire); }));
    const int runs_before = thread->timer_runs.load();
    std::this_thread::sleep_for(std::chrono::milliseconds(500));
    const int runs = thread->timer_runs.load() - runs_before;
    EXPECT_GE(runs, 10);
    EXPECT_LE(runs, 30);
}

TEST_F(TimerTest, SlowHandlerCoalescesExpirations) {
    auto t = ApplicationThread::create<SlowHandlerThread>(logger_->logger, *reactor_);
    reactor_->register_thread(t);
    start_reactor();

    ASSERT_TRUE(wait_for([&] { return t->fire_count.load(std::memory_order_acquire) >= 3; })) << "Slow-handler recurring timer did not fire enough times";
}

} // namespaces

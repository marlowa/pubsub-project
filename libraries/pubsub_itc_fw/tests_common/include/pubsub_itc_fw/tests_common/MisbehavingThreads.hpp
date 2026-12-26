#pragma once

// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <atomic>
#include <chrono>
#include <memory>
#include <thread>
#include <vector>

#include <pubsub_itc_fw/AllocatorConfiguration.hpp>
#include <pubsub_itc_fw/ApplicationThread.hpp>
#include <pubsub_itc_fw/ApplicationThreadConfiguration.hpp>
#include <pubsub_itc_fw/EventMessage.hpp>
#include <pubsub_itc_fw/QueueConfiguration.hpp>
#include <pubsub_itc_fw/QuillLogger.hpp>
#include <pubsub_itc_fw/Reactor.hpp>
#include <pubsub_itc_fw/ThreadID.hpp>

namespace pubsub_itc_fw::tests_common {

/**
 * @brief Keeps a thread the reactor abandoned alive until the process ends.
 *
 * NeverStartingThread and RogueITCThread never stop, by design, and the reactor leaves them running
 * once its wait for them runs out. Destroying the object of a thread that is still running inside one
 * of its member functions is a data race and undefined behaviour, which ThreadSanitizer reports. Once
 * in their endless loops these threads only sleep, but they read the reactor before they got there, so
 * the reactor must outlive them as well (keep_abandoned_reactor_alive). The thread's object is held in a
 * store that is never destroyed, not even when the process exits.
 */
inline void keep_abandoned_thread_alive(std::shared_ptr<ApplicationThread> thread) {
    static auto* const kept = new std::vector<std::shared_ptr<ApplicationThread>>();
    kept->push_back(std::move(thread));
}

/**
 * @brief Keeps the reactor of a thread it abandoned alive until the process ends.
 *
 * An abandoned thread read the reactor's state in its run loop before it reached its endless loop.
 * Destroying the reactor afterwards is not ordered after that read, which ThreadSanitizer reports as a
 * data race, so a test that abandons a thread keeps the reactor as well as the thread. Held in a store
 * that is never destroyed, not even when the process exits.
 */
inline void keep_abandoned_reactor_alive(std::unique_ptr<Reactor> reactor) {
    static auto* const kept = new std::vector<std::unique_ptr<Reactor>>();
    kept->push_back(std::move(reactor));
}

// A thread that never reaches Started (blocks forever in on_initial_event).
class NeverStartingThread : public ApplicationThread {
  public:
    NeverStartingThread(ConstructorToken token, QuillLogger& logger, Reactor& reactor, const std::string& thread_name, ThreadID thread_id,
                        const QueueConfiguration& queue_config, const AllocatorConfiguration& allocator_config)
        : ApplicationThread(token, logger, reactor, thread_name, thread_id, queue_config, allocator_config, ApplicationThreadConfiguration{}) {}

  protected:
    void on_initial_event() override {
        for (;;) {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
    }

    void on_itc_message(const EventMessage& /*message*/) override {}
};

// Throws during Initial processing.
class ThrowingInitialThread : public ApplicationThread {
  public:
    ThrowingInitialThread(ConstructorToken token, QuillLogger& logger, Reactor& reactor, const std::string& thread_name, ThreadID thread_id,
                          const QueueConfiguration& queue_config, const AllocatorConfiguration& allocator_config)
        : ApplicationThread(token, logger, reactor, thread_name, thread_id, queue_config, allocator_config, ApplicationThreadConfiguration{}) {}

  protected:
    void on_initial_event() override {
        throw std::runtime_error("boom in Initial");
    }

    void on_itc_message(const EventMessage& /*message*/) override {}
};

// Throws during AppReady processing.
class ThrowingAppReadyThread : public ApplicationThread {
  public:
    ThrowingAppReadyThread(ConstructorToken token, QuillLogger& logger, Reactor& reactor, const std::string& thread_name, ThreadID thread_id,
                           const QueueConfiguration& queue_config, const AllocatorConfiguration& allocator_config)
        : ApplicationThread(token, logger, reactor, thread_name, thread_id, queue_config, allocator_config, ApplicationThreadConfiguration{}) {}

  protected:
    void on_initial_event() override {}

    void on_app_ready_event() override {
        throw std::runtime_error("boom in AppReady");
    }

    void on_itc_message(const EventMessage& /*message*/) override {}
};

// Throws during normal ITC message processing (run loop).
class ThrowingDuringRunThread : public ApplicationThread {
  public:
    ThrowingDuringRunThread(ConstructorToken token, QuillLogger& logger, Reactor& reactor, const std::string& thread_name, ThreadID thread_id,
                            const QueueConfiguration& queue_config, const AllocatorConfiguration& allocator_config)
        : ApplicationThread(token, logger, reactor, thread_name, thread_id, queue_config, allocator_config, ApplicationThreadConfiguration{}) {}

  protected:
    void on_initial_event() override {}
    void on_app_ready_event() override {}

    void on_itc_message(const EventMessage& /*message*/) override {
        throw std::runtime_error("boom during run loop");
    }
};

// Throws during Termination event.
class ThrowingTerminationThread : public ApplicationThread {
  public:
    ThrowingTerminationThread(ConstructorToken token, QuillLogger& logger, Reactor& reactor, const std::string& thread_name, ThreadID thread_id,
                              const QueueConfiguration& queue_config, const AllocatorConfiguration& allocator_config)
        : ApplicationThread(token, logger, reactor, thread_name, thread_id, queue_config, allocator_config, ApplicationThreadConfiguration{}) {}

  protected:
    void on_initial_event() override {}
    void on_app_ready_event() override {}

    void on_termination_event(const std::string& /*reason*/) override {
        throw std::runtime_error("boom in Termination");
    }

    void on_itc_message(const EventMessage& /*message*/) override {}
};

/**
 * @brief Stays in its handler for an ITC message, so that it misses the reactor's shutdown timeout and is abandoned.
 *
 * It stays there until the test calls finish_and_wait, and a test that abandons one calls that last. Otherwise the
 * thread is still running, and still able to write to its logger, when the test program exits and the exit destroys
 * the loggers. ThreadSanitizer reports that as a data race, rightly, because nothing orders the two: it is the hazard
 * Reactor::abort_if_thread_abandoned exists to stop a component running into.
 */
class RogueITCThread : public ApplicationThread {
  public:
    RogueITCThread(ConstructorToken token, QuillLogger& logger, Reactor& reactor, const std::string& thread_name, ThreadID thread_id,
                   const QueueConfiguration& queue_config, const AllocatorConfiguration& allocator_config)
        : ApplicationThread(token, logger, reactor, thread_name, thread_id, queue_config, allocator_config, ApplicationThreadConfiguration{}) {}

    /**
     * @brief Lets the handler return, and waits up to five seconds for the thread to finish.
     *
     * The reactor has shut down and told the thread to stop, so once the handler returns the thread leaves its loop.
     * has_exited is the thread's last act, so once it is true nothing the thread did can overlap what the test program
     * does next.
     *
     * @return Whether the thread finished within the five seconds.
     */
    [[nodiscard]] bool finish_and_wait() {
        may_finish_.store(true, std::memory_order_release);
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        while (!has_exited() && std::chrono::steady_clock::now() < deadline) {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        return has_exited();
    }

  protected:
    void on_initial_event() override {}
    void on_app_ready_event() override {}

    void on_itc_message(const EventMessage& /*message*/) override {
        while (!may_finish_.load(std::memory_order_acquire)) {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
    }

  private:
    std::atomic<bool> may_finish_{false};
};

} // namespaces

#pragma once

// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <pthread.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <memory>
#include <string>
#include <thread>
#include <utility>

#include <pubsub_itc_fw/FwLogLevel.hpp>
#include <pubsub_itc_fw/LastStateFile.hpp>
#include <pubsub_itc_fw/LoggingMacros.hpp>
#include <pubsub_itc_fw/PubSubItcException.hpp>
#include <pubsub_itc_fw/QuillLogger.hpp>
#include <pubsub_itc_fw/ThreadWithJoinTimeout.hpp>

namespace pubsub_itc_fw {

/**
 * @brief Writes a component's last-state file on a thread of its own, so that the thread that handles orders never waits
 *        for the disk when the trading phase changes (principle F4 in docs/design_principles.md).
 *
 * Writing the file means flushing it, and then its directory, to the disk, which can take seconds when the disk is busy.
 * The component's thread also renews its lease, so if it waited for the write it could lose the lead at the moment the
 * market opens.
 *
 * The component calls record() each time it learns of a new phase. That stores the phase and returns at once. The writer
 * thread sees it within a tenth of a second and writes the file. If another phase is recorded before the write has
 * finished, the writer thread writes the file again afterwards, with the latest phase; a phase that a later one has already
 * replaced may never be written, which is correct, because the file says only the latest.
 *
 * Only the end of the trading day has to be on the disk before the component goes on: a component started again after the
 * end of its day must find it there. So a component calls wait_until_written() just before it stops for the end of the day.
 * By then it handles no orders, and it can wait.
 *
 * A write that fails during the day is logged as an Error, and the component goes on trading: nothing reads an earlier phase
 * to decide anything, and the next phase is written afresh. A failure to write the last phase is reported by
 * wait_until_written().
 *
 * How the two threads share the phase without a lock: the component's thread stores the phase and then increases the count
 * of phases recorded. The writer thread reads the count, then the phase, writes the file, and then stores that count as the
 * count finished. If the phase changes between the writer thread's two reads, it writes the newer phase, sees afterwards
 * that the count has moved on, and writes that phase once more, which does no harm.
 *
 * Use: one thread, the component's, calls record() and wait_until_written(). The writer thread is started when this is
 * constructed and stopped when it is destroyed.
 *
 * @tparam Phase The enumeration of trading phases, with a to_string() that gives a phase's name.
 */
template <typename Phase> class LastStateRecorder {
  public:
    /**
     * @brief Stops the writer thread, waiting up to a second for it to write a phase it has not yet finished writing.
     *
     * A write stuck on a disk that has stopped answering does not keep the process from shutting down: after the wait the
     * thread is left to finish or be ended with the process. What it uses is shared with it, except the logger, which it does
     * not use once it has been told to stop.
     */
    ~LastStateRecorder() {
        shared_->stopping.store(true, std::memory_order_release);
        static_cast<void>(writer_.join_with_timeout(std::chrono::milliseconds{1000}));
    }

    /**
     * @brief Starts the writer thread.
     * @param[in] logger      Where a failed write is logged.
     * @param[in] file        The file to write.
     * @param[in] thread_name Linux name to assign to the writer thread. It must contain at most 15 bytes.
     */
    LastStateRecorder(QuillLogger& logger, const LastStateFile& file, const std::string& thread_name) : shared_(std::make_shared<Shared>(logger, file)) {
        writer_.start([shared = shared_] { write_phases(*shared); });
        const int name_result = pthread_setname_np(writer_.get_pthread_id(), thread_name.c_str());
        if (name_result != 0) {
            shared_->stopping.store(true, std::memory_order_release);
            writer_.join();
            throw PubSubItcException("LastStateRecorder: failed to set the writer thread name");
        }
    }

    LastStateRecorder(const LastStateRecorder&) = delete;
    LastStateRecorder& operator=(const LastStateRecorder&) = delete;
    LastStateRecorder(LastStateRecorder&&) = delete;
    LastStateRecorder& operator=(LastStateRecorder&&) = delete;

    /// The writer thread's handle, for registering it with the background tier.
    [[nodiscard]] pthread_t writer_pthread_id() const {
        return writer_.get_pthread_id();
    }

    /// Has the writer thread record that the component has seen @p phase. Returns at once.
    void record(Phase phase) {
        shared_->phase.store(phase, std::memory_order_relaxed);
        ++recorded_;
        shared_->recorded.store(recorded_, std::memory_order_release);
    }

    /**
     * @brief Waits until the last phase given to record() is on the disk, for as long as the disk takes.
     *
     * For the end of the trading day only: a thread that still has orders to handle must not call this. Throws
     * PubSubItcException if the phase could not be written, because the component could not later be known to have finished
     * the day.
     */
    void wait_until_written() const {
        while (shared_->finished.load(std::memory_order_acquire) != recorded_) {
            std::this_thread::sleep_for(look_at_the_write_interval);
        }
        if (!shared_->last_error.empty()) {
            throw PubSubItcException(shared_->last_error);
        }
    }

  private:
    // What the two threads share. It is held by both, so that it outlives this object while a write that is stuck on the
    // disk still needs it.
    struct Shared {
        Shared(QuillLogger& logger_to_use, LastStateFile file_to_write) : logger(logger_to_use), file(std::move(file_to_write)) {}

        QuillLogger& logger;
        const LastStateFile file;
        std::atomic<Phase> phase{};
        // How many phases the component's thread has recorded. Changed only by that thread, after it has stored the phase.
        std::atomic<uint64_t> recorded{0};
        // How many of those the writer thread has dealt with. Changed only by the writer thread, after it has set last_error.
        std::atomic<uint64_t> finished{0};
        std::atomic<bool> stopping{false};
        // Why the last write failed, or empty. The writer thread sets it only while the two counts differ, and the component's
        // thread reads it only while they are equal, so the two never use it at the same time.
        std::string last_error;
    };

    // How long the writer thread sleeps between looks for a phase to write. The phase changes a few times a day, and nothing
    // waits for the file until the day has ended.
    static constexpr std::chrono::milliseconds look_for_a_phase_interval{100};
    // How long wait_until_written() sleeps between looks at whether the write has finished.
    static constexpr std::chrono::milliseconds look_at_the_write_interval{1};

    static void write_phases(Shared& shared) {
        uint64_t finished = 0;
        while (true) {
            // Read before the count, so that a phase recorded before the stop is still written.
            const bool stopping = shared.stopping.load(std::memory_order_acquire);
            const uint64_t recorded = shared.recorded.load(std::memory_order_acquire);
            if (recorded == finished) {
                if (stopping) {
                    return;
                }
                std::this_thread::sleep_for(look_for_a_phase_interval);
                continue;
            }
            write_the_phase(shared);
            finished = recorded;
            shared.finished.store(finished, std::memory_order_release);
        }
    }

    static void write_the_phase(Shared& shared) {
        const Phase phase = shared.phase.load(std::memory_order_relaxed);
        shared.last_error.clear();
        try {
            shared.file.record(to_string(phase));
        } catch (const PubSubItcException& error) {
            shared.last_error = error.what();
            if (!shared.stopping.load(std::memory_order_acquire)) {
                PUBSUB_LOG(shared.logger, FwLogLevel::Error, "LastStateRecorder: the trading phase {} was not recorded -- {}", to_string(phase),
                           shared.last_error);
            }
        }
    }

    std::shared_ptr<Shared> shared_;

    // How many phases record() has been given.
    uint64_t recorded_{0};

    ThreadWithJoinTimeout writer_; ///< Last, so it starts after every member it uses exists and stops first.
};

} // namespaces

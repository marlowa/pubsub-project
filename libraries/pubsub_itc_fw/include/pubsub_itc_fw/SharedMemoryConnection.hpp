#pragma once

// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <cstdint>

#include <atomic>
#include <chrono>

#include <pubsub_itc_fw/SharedMemoryAgreement.hpp>
#include <pubsub_itc_fw/SharedMemoryFailure.hpp>
#include <pubsub_itc_fw/SharedRingBufferOutcome.hpp>
#include <pubsub_itc_fw/SharedRingBufferReader.hpp>
#include <pubsub_itc_fw/SharedRingBufferWriter.hpp>
#include <pubsub_itc_fw/SimpleSpan.hpp>

namespace pubsub_itc_fw {

/** @ingroup messaging_subsystem */

/**
 * @brief One program's end of a connection whose messages go through shared memory, once SharedMemoryAgreement has agreed it
 *        (docs/framework/shared_memory_between_programs.md).
 *
 * One thread at a time sends, and one thread takes. They may be the same thread or two. Each function says which of them may call
 * it. Nothing here waits. A thread that wants to sleep asks may_sleep() or may_wait_for_room() first, then waits for the descriptor
 * that goes with it to be readable, for a second at most, and then says that it has stopped.
 *
 * A std::shared_ptr holds it, with a share for each thread that uses it, so that the memory is not taken away while a thread is
 * in the middle of a copy.
 */
class SharedMemoryConnection {
  public:
    enum class Received : uint8_t {
        /// message() holds the next one.
        Message,
        Nothing,
        /// The connection must be closed, and failure() says what kind of failure to count.
        Failed
    };

    ~SharedMemoryConnection() = default;
    SharedMemoryConnection(const SharedMemoryConnection&) = delete;
    SharedMemoryConnection& operator=(const SharedMemoryConnection&) = delete;

    /**
     * @param[in] agreed What the two programs agreed.
     * @param[in] terms The terms they agreed it on.
     * @param[in] longest_message The longest message, in bytes, that either program may send. Both ring buffers must be able to hold it.
     * @param[in] completed_within A message begun and not completed for longer than this is a failure.
     */
    SharedMemoryConnection(SharedMemoryAgreement::Agreed agreed, const SharedMemoryAgreement::Terms& terms, int64_t longest_message,
                           std::chrono::nanoseconds completed_within);

    /// Sending thread. Sends a message, and wakes the other program's thread if it sleeps. If the memory is damaged the connection
    /// must be closed, and the failure to count is SharedMemoryFailure::ImpossibleValue.
    [[nodiscard]] SharedRingBufferSendOutcome send(SimpleSpan<const uint8_t> message) {
        return writer_.send(message);
    }

    /// Sending thread. Whether it may sleep until there is room for a message of this many bytes. If not, there may be room now.
    [[nodiscard]] bool may_wait_for_room(int64_t message_bytes) {
        return writer_.may_wait_for_room(message_bytes);
    }

    /// Sending thread. It is awake again, after may_wait_for_room() said that it might sleep.
    void stopped_waiting_for_room();

    /// Receiving thread. Takes the next message, if there is one.
    [[nodiscard]] Received receive();

    /// Receiving thread. The message last received. It stays as it is until the next call of receive().
    [[nodiscard]] SimpleSpan<const uint8_t> message() const {
        return reader_.message();
    }

    /// Receiving thread. What was wrong, after Received::Failed.
    [[nodiscard]] SharedMemoryFailure failure() const {
        return failure_;
    }

    /// Receiving thread. Whether it may sleep until there is a message. If not, there is one now.
    [[nodiscard]] bool may_sleep() {
        return reader_.may_sleep();
    }

    /// Receiving thread. It is awake again, after may_sleep() said that it might sleep.
    void stopped_sleeping();

    /// Receiving thread. The socket has closed. What the other program had completed can still be received, and then there is nothing more.
    void socket_closed();

    /// Readable when a thread that sleeps until there is a message has been woken.
    [[nodiscard]] int message_descriptor() const {
        return agreed_.message_arrives.get();
    }

    /// Readable when a thread that sleeps until there is room has been woken.
    [[nodiscard]] int room_descriptor() const {
        return agreed_.room_arrives.get();
    }

    /// Any thread. How many times this program has woken a thread of the other. For a metric.
    [[nodiscard]] int64_t times_other_was_woken() const {
        return times_other_was_woken_.load(std::memory_order_relaxed);
    }

  private:
    void wake_other(int descriptor);

    SharedMemoryAgreement::Agreed agreed_;
    std::chrono::nanoseconds completed_within_;
    std::atomic<int64_t> times_other_was_woken_{0};
    bool socket_closed_{false};
    SharedMemoryFailure failure_{SharedMemoryFailure::ImpossibleValue};
    SharedRingBufferWriter<> writer_;
    SharedRingBufferReader<> reader_;
};

} // namespaces

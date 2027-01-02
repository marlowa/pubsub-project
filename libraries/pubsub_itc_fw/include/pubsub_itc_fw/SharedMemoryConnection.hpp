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
 * @brief Sends messages to another program on the same machine through shared memory, and receives messages from it.
 *
 * **What it is for.** When SharedMemoryAgreement has decided that two programs will use shared memory, each of them makes one of these
 * from what was agreed. It is then that program's end of the connection, and every message in either direction goes through it. The
 * socket over which the two agreed stays open, but carries no messages. It is there because it closes when either
 * program dies, which memory cannot tell anybody.
 *
 * **What the memory holds.** There are two ring buffers, one for each direction. Each program can write only to the one it sends through,
 * and can only read the other. SharedRingBufferWriter and SharedRingBufferReader explain how a ring buffer works.
 *
 * **Which thread may call what.** Only one thread at a time may send, and only one may receive. They may be the same thread, or two
 * different ones. In the sequencer, for example, one thread can be sending old commands while another receives reports. The
 * comment on each function says whether it is for the sending thread, the receiving thread, or any thread.
 *
 * **Waiting.** No function here waits. receive() returns Nothing if there is no message, and send() returns Full if there is no room. A
 * thread with nothing else to do can go to sleep and have the other program wake it. To sleep until there is a message, the
 * receiving thread does this:
 *
 * 1. It calls may_sleep(), which tells the other program that this thread is about to sleep, and then looks once more for a message. If one has just
 *    arrived, may_sleep() returns false, and the thread must not sleep.
 * 2. It waits, with poll or epoll, until message_descriptor() is readable. It must wait no longer than a second before it
 *    looks for a message itself. If the memory has been damaged, the other program may not know that it should wake this thread.
 * 3. It calls stopped_sleeping(), and then receives as usual.
 *
 * A sending thread that needs room does the same with may_wait_for_room(), room_descriptor() and stopped_waiting_for_room(). The two have
 * descriptors of their own because both threads can be asleep at once. If they shared one, the thread that woke first could use up the signal that was meant
 * for the other.
 *
 * **When something is wrong.** receive() returns Failed if the memory has been damaged, or if the other program began to write a message and did not
 * finish it within the time allowed. send() returns ReaderPositionDamaged if the memory is damaged. In each case the connection must be closed, and
 * the failure counted with SharedMemoryFailureCount.
 *
 * **When the socket closes.** The other program has gone, or has closed the connection. Call socket_closed(). The messages that the other
 * program had finished writing can still be received, until receive() returns Nothing.
 *
 * **Keeping it alive.** Hold this object with a std::shared_ptr, and give each thread that uses it a copy of that pointer. The memory is then released
 * only when the last of the threads has finished with it. If it were released while a thread was still copying a message, the program would crash.
 *
 * The design, and the reasons for it, are in docs/framework/shared_memory_between_programs.md.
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

#pragma once

// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <cstddef>
#include <cstdint>

#include <array>
#include <memory>
#include <string>

#include <sys/types.h>

#include <pubsub_itc_fw/FileDescriptor.hpp>
#include <pubsub_itc_fw/SharedMemory.hpp>
#include <pubsub_itc_fw/SharedMemoryFailureCount.hpp>

namespace pubsub_itc_fw {

/** @ingroup messaging_subsystem */

/**
 * @brief Decides, together with another program on the same machine, whether the messages between the two will go through shared
 *        memory or through the socket that joins them.
 *
 * **What it is for.** Shared memory is faster than a socket, but it cannot always be used. The memory may not be available, the two
 * programs may have been built from different versions of the code, or shared memory may have failed between them too often. Both
 * programs must come to the same decision, because if one wrote to the memory while the other read the socket, every message would be
 * lost. This class is the conversation by which they decide. It takes place once, when the two programs connect, over a Unix domain
 * socket (UnixSocketFile makes that connection).
 *
 * **What is said.** Both programs run this class and do the same things at the same time. Neither of them is in charge.
 *
 * 1. Each asks Linux which user the other program runs as, and refuses to go on if it is the wrong one. Each then sends a number that
 *    says which run of the program it is. The number is different each time a program is started.
 * 2. Each reads the other's number. SharedMemoryFailureCount needs it, to know whether the failures it has counted were with this same
 *    run of the other program. Each then makes the memory for the messages that it will send, and offers it to the other. A program
 *    that could not make the memory, or has given up using it, says in its offer that it has none.
 * 3. Each examines what the other offered. It checks that the other program arranges the memory in the same way, that the memory has
 *    the right size and can no longer be changed in size, and that everything else that came with it is of the right kind. It then
 *    answers yes or no. It answers no if it had no memory of its own to offer, because both directions must work.
 * 4. Each reads the other's answer. If both answers are yes, both programs use the memory. Otherwise both use the socket.
 *
 * Both programs go by the same two answers, so they always reach the same decision.
 *
 * **How it is used.** Create one for each new connection, and call proceed() straight away. Call it again each time the socket is
 * readable, until it returns something other than InProgress. proceed() never waits. It does whatever can be done with what has
 * arrived so far. If it returns UseMemory, take_agreed() hands over the memory, from which a SharedMemoryConnection is made. If it
 * returns UseSocket, reason() says why the memory could not be used, so that an alarm can be raised, and the same socket is then used for the
 * messages. If it returns Failed, the socket must be closed.
 *
 * **Messages that arrive early.** One program may learn the decision before the other, and start sending messages through the socket at once.
 * This class reads the other program's answer and not one byte more, so such messages are still in the socket when the caller comes to read it.
 *
 * **The time limit.** The other program might stop part of the way through without closing the socket. This class does not
 * notice that, because it has no clock. The caller must allow a limited time for the whole conversation, and close the socket if it is not
 * finished by then.
 *
 * The design, and the reasons for it, are in docs/framework/shared_memory_between_programs.md, under "Agreeing to use the memory".
 */
class SharedMemoryAgreement {
  public:
    /// What the two programs must both know.
    struct Terms {
        /// Which run of this program it is: different each time the program is started.
        int64_t run{0};
        /// The user the other program must be running as.
        uid_t other_user{0};
        /// The slots in the ring buffer for the messages this program sends, and in the one for those it receives.
        int64_t slots_to_send{0};
        int64_t slots_to_receive{0};
    };

    enum class Outcome : uint8_t {
        /// More has to arrive from the other program.
        InProgress,
        UseMemory,
        /// The messages go through the socket. reason() says why, for an alarm.
        UseSocket,
        /// The socket must be closed. reason() says why.
        Failed
    };

    /// What both programs hold once they have agreed to use the memory.
    struct Agreed {
        /// Written by this program, and read by the other.
        std::unique_ptr<SharedMemory> ours;
        /// Written by the other program, and read by this one.
        std::unique_ptr<SharedMemory> theirs;
        /// The thread that reads theirs, and the thread that writes ours, may be different threads, and both may sleep at once. So each
        /// has a socket of its own, or one could read the byte that was sent to wake the other.
        /// A byte arrives here when there is a message in theirs.
        FileDescriptor message_arrives;
        /// A byte arrives here when there is room in ours.
        FileDescriptor room_arrives;
        /// A byte sent here tells the other program that there is a message in ours. Every send must use MSG_DONTWAIT, here and below.
        FileDescriptor tell_of_message;
        /// A byte sent here tells the other program that there is room in theirs.
        FileDescriptor tell_of_room;
    };

    ~SharedMemoryAgreement() = default;
    SharedMemoryAgreement(const SharedMemoryAgreement&) = delete;
    SharedMemoryAgreement& operator=(const SharedMemoryAgreement&) = delete;

    /**
     * @param[in] socket The connected Unix domain socket. It stays the caller's, who closes it after this is destroyed.
     * @param[in] terms What is to be agreed.
     * @param[in] failures What has been counted between the two programs. Must outlive this.
     */
    SharedMemoryAgreement(int socket, const Terms& terms, SharedMemoryFailureCount& failures);

    /// Does all that can be done now. Called first when the socket is connected, and then each time it can be read, until the outcome is not InProgress.
    [[nodiscard]] Outcome proceed();

    /// Why the outcome is UseSocket or Failed.
    [[nodiscard]] const std::string& reason() const {
        return reason_;
    }

    /// Hands over what was agreed. May be called once, when the outcome is UseMemory.
    [[nodiscard]] Agreed take_agreed();

    /// How much memory each program makes: the ring buffer for the messages it sends, and then its part of the one for those it receives.
    [[nodiscard]] static int64_t bytes_of_memory(int64_t slots_to_send);

  private:
    enum class Step : uint8_t { SayWhichRun, ReadRun, ReadOffer, ReadAnswer, Finished };

    /// What is sent on the socket. Its layout stays the same whatever becomes of that of the memory, so that two programs of different builds can
    /// still tell one another that they differ.
    struct Message {
        uint64_t what{0};
        int64_t run{0};
        int64_t layout_version{0};
        int64_t slots{0};
        uint64_t yes{0};
    };

    static constexpr size_t descriptors_in_offer = 3;

    [[nodiscard]] bool other_user_is_right();
    void make_offer(Message& offer);
    [[nodiscard]] bool send_message(const Message& message, const std::array<int, descriptors_in_offer>* descriptors);
    /// Whether a whole message of the kind expected has arrived. If not, outcome_ says whether to go on waiting.
    [[nodiscard]] bool message_arrived(uint64_t expected);
    [[nodiscard]] bool keep_descriptors_received(void* header);
    /// Maps the memory offered, if everything about the offer is right.
    [[nodiscard]] bool accept_offer();
    void let_go();
    void fail(const std::string& why);

    int socket_;
    Terms terms_;
    SharedMemoryFailureCount& failures_;
    Step step_{Step::SayWhichRun};
    Outcome outcome_{Outcome::InProgress};
    std::string reason_;
    bool agrees_{false};

    Message arriving_;
    size_t arrived_bytes_{0};
    std::array<FileDescriptor, descriptors_in_offer> received_;
    size_t received_count_{0};

    Agreed agreed_;
};

} // namespaces

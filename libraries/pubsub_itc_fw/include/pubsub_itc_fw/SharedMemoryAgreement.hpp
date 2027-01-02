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
 * @brief Agrees with another program on the same machine, over a Unix domain socket that joins the two, whether their messages go
 *        through shared memory or through that socket (docs/framework/shared_memory_between_programs.md, "Agreeing to use the memory").
 *
 * Both programs run this, and neither is in charge. Each:
 * 1. checks which user the other runs as, and says which run of the program it is;
 * 2. reads the other's run, and sends an offer: the memory for the messages it will send, and the two sockets by which
 *    its threads are woken, or that it has none;
 * 3. looks at the other's offer, and answers yes if it can use it and made memory of its own;
 * 4. reads the other's answer. If both are yes the messages go through the memory, and otherwise through the socket.
 *
 * It never waits. proceed() does all that can be done with what has arrived, and is called again when more has. It reads nothing
 * beyond the other's answer, so messages that follow the answer on the socket are left there.
 *
 * The time limit for the whole of it is the owner's to keep: the owner closes the socket if it has run out.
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

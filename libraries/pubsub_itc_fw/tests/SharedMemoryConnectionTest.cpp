// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <cstddef>
#include <cstdint>
#include <cstring>

#include <array>
#include <atomic>
#include <chrono>
#include <memory>
#include <string>
#include <thread>
#include <utility>

// NOLINTNEXTLINE(hicpp-deprecated-headers,modernize-deprecated-headers) -- for kill, which <csignal> does not declare
#include <fcntl.h>
#include <signal.h>
#include <sys/poll.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

#include <gtest/gtest.h>

#include <pubsub_itc_fw/FileDescriptor.hpp>
#include <pubsub_itc_fw/SharedMemoryAgreement.hpp>
#include <pubsub_itc_fw/SharedMemoryConnection.hpp>
#include <pubsub_itc_fw/SharedMemoryFailure.hpp>
#include <pubsub_itc_fw/SharedMemoryFailureCount.hpp>
#include <pubsub_itc_fw/SharedRingBufferOutcome.hpp>
#include <pubsub_itc_fw/SharedRingBufferSenderPart.hpp>
#include <pubsub_itc_fw/SimpleSpan.hpp>

namespace pubsub_itc_fw::tests {

namespace {

using Received = SharedMemoryConnection::Received;

constexpr int64_t slots = 64;
constexpr int64_t longest = 1000;
constexpr int a_second = 1000;

bool readable(int descriptor, int milliseconds) {
    pollfd waiting{descriptor, POLLIN, 0};
    return poll(&waiting, 1, milliseconds) == 1;
}

SharedRingBufferSendOutcome send_text(SharedMemoryConnection& connection, const std::string& text) {
    return connection.send(SimpleSpan<const uint8_t>(reinterpret_cast<const uint8_t*>(text.data()), text.size()));
}

std::string text_of(const SharedMemoryConnection& connection) {
    const SimpleSpan<const uint8_t> message = connection.message();
    return {reinterpret_cast<const char*>(message.data()), message.size()};
}

/// One end: the socket, the agreement made over it, and then the connection.
struct End {
    FileDescriptor socket;
    SharedMemoryAgreement::Terms terms{1, getuid(), slots, slots};
    SharedMemoryFailureCount failures{3, std::chrono::minutes{10}};
    std::unique_ptr<SharedMemoryAgreement> agreement;
    /// What this end wrote, as damage by its own program would find it.
    uint8_t* own_memory{nullptr};
    /// The socket this end sends to when there is a message. The other program made it, and may have kept another descriptor for it.
    int tells_of_message{-1};
    std::unique_ptr<SharedMemoryConnection> connection;

    void begin() {
        agreement = std::make_unique<SharedMemoryAgreement>(socket.get(), terms, failures);
    }

    void connect(std::chrono::nanoseconds completed_within) {
        SharedMemoryAgreement::Agreed agreed = agreement->take_agreed();
        own_memory = static_cast<uint8_t*>(agreed.ours->writable());
        tells_of_message = agreed.tell_of_message.get();
        connection = std::make_unique<SharedMemoryConnection>(std::move(agreed), terms, longest, completed_within);
    }

    [[nodiscard]] SharedRingBufferSenderPart& sender_part() const {
        return *reinterpret_cast<SharedRingBufferSenderPart*>(own_memory);
    }
};

/// A program started by a test, which is killed when the test is done with it, however the test ends.
class Child {
  public:
    ~Child() {
        if (process_ > 0) {
            (void)kill(process_, SIGKILL);
            (void)waitpid(process_, nullptr, 0);
        }
    }
    explicit Child(int process) : process_(process) {}
    Child(const Child&) = delete;
    Child& operator=(const Child&) = delete;

    [[nodiscard]] bool kill_now() const {
        return kill(process_, SIGKILL) == 0;
    }

    /// Waits for it to end, and returns its status.
    [[nodiscard]] int wait_for_end() {
        int status = 0;
        EXPECT_EQ(waitpid(process_, &status, 0), process_);
        process_ = -1;
        return status;
    }

  private:
    int process_;
};

} // namespaces

class SharedMemoryConnectionTest : public ::testing::Test {
  protected:
    void SetUp() override {
        connect_both(std::chrono::seconds{6});
    }

    void connect_both(std::chrono::nanoseconds completed_within) {
        std::array<int, 2> ends{};
        ASSERT_EQ(socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, ends.data()), 0);
        first_.socket = FileDescriptor(ends[0]);
        second_.socket = FileDescriptor(ends[1]);
        first_.begin();
        second_.begin();
        (void)first_.agreement->proceed();
        (void)second_.agreement->proceed();
        (void)first_.agreement->proceed();
        ASSERT_EQ(second_.agreement->proceed(), SharedMemoryAgreement::Outcome::UseMemory) << second_.agreement->reason();
        ASSERT_EQ(first_.agreement->proceed(), SharedMemoryAgreement::Outcome::UseMemory) << first_.agreement->reason();
        first_.connect(completed_within);
        second_.connect(completed_within);
    }

    End first_;
    End second_;
};

TEST_F(SharedMemoryConnectionTest, MessagesGoBothWaysInOrder) {
    for (int round = 0; round < 500; ++round) {
        ASSERT_EQ(send_text(*first_.connection, "command " + std::to_string(round)), SharedRingBufferSendOutcome::Sent);
        ASSERT_EQ(send_text(*second_.connection, "report " + std::to_string(round)), SharedRingBufferSendOutcome::Sent);
        ASSERT_EQ(second_.connection->receive(), Received::Message);
        ASSERT_EQ(text_of(*second_.connection), "command " + std::to_string(round));
        ASSERT_EQ(first_.connection->receive(), Received::Message);
        ASSERT_EQ(text_of(*first_.connection), "report " + std::to_string(round));
    }
    EXPECT_EQ(first_.connection->receive(), Received::Nothing);
    EXPECT_EQ(first_.connection->times_other_was_woken(), 0);
}

TEST_F(SharedMemoryConnectionTest, AThreadThatSleepsIsWokenByAMessageAndOneThatIsAwakeIsNot) {
    ASSERT_EQ(send_text(*first_.connection, "awake"), SharedRingBufferSendOutcome::Sent);
    EXPECT_FALSE(second_.connection->may_sleep());
    ASSERT_EQ(second_.connection->receive(), Received::Message);
    EXPECT_FALSE(readable(second_.connection->message_descriptor(), 0));

    ASSERT_TRUE(second_.connection->may_sleep());
    ASSERT_EQ(send_text(*first_.connection, "asleep"), SharedRingBufferSendOutcome::Sent);
    EXPECT_TRUE(readable(second_.connection->message_descriptor(), a_second));
    second_.connection->stopped_sleeping();
    EXPECT_FALSE(readable(second_.connection->message_descriptor(), 0));
    ASSERT_EQ(second_.connection->receive(), Received::Message);
    EXPECT_EQ(text_of(*second_.connection), "asleep");
    EXPECT_EQ(first_.connection->times_other_was_woken(), 1);
}

TEST_F(SharedMemoryConnectionTest, AThreadThatWaitsForRoomAndOneThatWaitsForAMessageAreWokenSeparately) {
    // The first program's sending thread finds the ring buffer full and sleeps, and so does its receiving thread, for want of a message.
    while (send_text(*first_.connection, "filling") == SharedRingBufferSendOutcome::Sent) {}
    ASSERT_TRUE(first_.connection->may_wait_for_room(7));
    ASSERT_TRUE(first_.connection->may_sleep());
    while (second_.connection->receive() == Received::Message) {}
    ASSERT_EQ(send_text(*second_.connection, "report"), SharedRingBufferSendOutcome::Sent);
    // The receiving thread wakes first. What was sent to wake the other must still be there.
    EXPECT_TRUE(readable(first_.connection->message_descriptor(), a_second));
    first_.connection->stopped_sleeping();
    EXPECT_TRUE(readable(first_.connection->room_descriptor(), a_second));
    first_.connection->stopped_waiting_for_room();
    EXPECT_FALSE(readable(first_.connection->room_descriptor(), 0));
    EXPECT_EQ(send_text(*first_.connection, "there is room"), SharedRingBufferSendOutcome::Sent);
}

TEST_F(SharedMemoryConnectionTest, WakingAProgramThatNeverReadsTheBytesDoesNotWait) {
    // Whether a write to the socket may wait is a setting of the socket, which the program that made it shares and so can change.
    ASSERT_EQ(fcntl(first_.tells_of_message, F_SETFL, 0), 0);
    // More bytes than the socket can hold, whatever the size of the machine's buffers.
    ASSERT_TRUE(second_.connection->may_sleep());
    for (int message = 0; message < 200'000; ++message) {
        ASSERT_EQ(send_text(*first_.connection, "x"), SharedRingBufferSendOutcome::Sent);
        ASSERT_EQ(second_.connection->receive(), Received::Message);
    }
    EXPECT_EQ(first_.connection->times_other_was_woken(), 200'000);
}

TEST_F(SharedMemoryConnectionTest, ADamagedMessageIsNotHandedOnAndIsCountedAsAWrongCheckValue) {
    ASSERT_EQ(send_text(*first_.connection, "an order to buy 100"), SharedRingBufferSendOutcome::Sent);
    first_.sender_part().words(slots)[SharedRingBufferSenderPart::header_words] ^= 1;
    EXPECT_EQ(second_.connection->receive(), Received::Failed);
    EXPECT_EQ(second_.connection->failure(), SharedMemoryFailure::WrongCheckValue);
    EXPECT_EQ(second_.connection->receive(), Received::Failed);
}

TEST_F(SharedMemoryConnectionTest, AnImpossibleLengthIsCountedAsAnImpossibleValue) {
    ASSERT_EQ(send_text(*first_.connection, "an order"), SharedRingBufferSendOutcome::Sent);
    first_.sender_part().words(slots)[0] = static_cast<uint64_t>(longest + 1);
    EXPECT_EQ(second_.connection->receive(), Received::Failed);
    EXPECT_EQ(second_.connection->failure(), SharedMemoryFailure::ImpossibleValue);
}

TEST_F(SharedMemoryConnectionTest, AMessageBegunAndNotCompletedFailsAfterTheTimeLimitAndNotBefore) {
    connect_both(std::chrono::milliseconds{200});
    first_.sender_part().published_reserved_position = 1;
    EXPECT_EQ(second_.connection->receive(), Received::Nothing);
    std::this_thread::sleep_for(std::chrono::milliseconds{20});
    EXPECT_EQ(second_.connection->receive(), Received::Nothing);
    std::this_thread::sleep_for(std::chrono::milliseconds{250});
    EXPECT_EQ(second_.connection->receive(), Received::Failed);
    EXPECT_EQ(second_.connection->failure(), SharedMemoryFailure::MessageNotCompleted);
}

TEST_F(SharedMemoryConnectionTest, AfterTheSocketClosesWhatWasCompletedIsReceivedAndAMessageHalfWrittenIsNoFailure) {
    connect_both(std::chrono::milliseconds{1});
    ASSERT_EQ(send_text(*first_.connection, "the last one"), SharedRingBufferSendOutcome::Sent);
    first_.sender_part().published_reserved_position = 5;
    second_.connection->socket_closed();
    EXPECT_EQ(second_.connection->receive(), Received::Message);
    EXPECT_EQ(text_of(*second_.connection), "the last one");
    EXPECT_EQ(second_.connection->receive(), Received::Nothing);
    std::this_thread::sleep_for(std::chrono::milliseconds{5});
    EXPECT_EQ(second_.connection->receive(), Received::Nothing);
}

TEST_F(SharedMemoryConnectionTest, AProgramThatGoesOnSendingAfterTheSocketClosesCannotKeepTheOtherReading) {
    ASSERT_EQ(send_text(*first_.connection, "before"), SharedRingBufferSendOutcome::Sent);
    second_.connection->socket_closed();
    int64_t received = 0;
    while (received <= 10 * slots && second_.connection->receive() == Received::Message) {
        ++received;
        ASSERT_EQ(send_text(*first_.connection, "after"), SharedRingBufferSendOutcome::Sent);
    }
    EXPECT_EQ(received, slots);
}

TEST_F(SharedMemoryConnectionTest, TwoThreadsThatSleepWheneverTheyCanLoseNothingAndNeverStop) {
    constexpr int messages = 100'000;
    // Each is a wake-up that did not come, which the sleep of no more than a second had to make good. One is enough to end the test.
    std::atomic<int> slept_a_whole_second{0};
    std::atomic<bool> stop{false};
    std::thread sender([&]() {
        for (int number = 0; number < messages && !stop;) {
            const std::string text = std::to_string(number);
            if (send_text(*first_.connection, text) == SharedRingBufferSendOutcome::Sent) {
                ++number;
                continue;
            }
            if (first_.connection->may_wait_for_room(static_cast<int64_t>(text.size()))) {
                slept_a_whole_second += readable(first_.connection->room_descriptor(), a_second) ? 0 : 1;
                first_.connection->stopped_waiting_for_room();
            }
        }
    });
    int wrong = 0;
    for (int number = 0; number < messages && slept_a_whole_second == 0;) {
        const Received received = second_.connection->receive();
        if (received == Received::Message) {
            wrong += text_of(*second_.connection) == std::to_string(number) ? 0 : 1;
            ++number;
            continue;
        }
        if (received == Received::Failed) {
            ADD_FAILURE() << "the memory was found damaged at message " << number;
            break;
        }
        if (second_.connection->may_sleep()) {
            slept_a_whole_second += readable(second_.connection->message_descriptor(), a_second) ? 0 : 1;
            second_.connection->stopped_sleeping();
        }
    }
    stop = true;
    sender.join();
    EXPECT_EQ(wrong, 0);
    EXPECT_EQ(slept_a_whole_second, 0);
}

/*
 * Two real programs. The child connects and sends numbered messages as fast as it can, and is killed at a moment nobody chose. What arrives must be
 * every message up to some number, whole and in order, and the next child must be able to connect.
 */
TEST(SharedMemoryTwoProgramsTest, ASenderKilledAtAnyMomentLeavesOnlyWholeMessagesInOrder) {
    constexpr int children = 200;
    int64_t received_in_all = 0;
    for (int child_number = 0; child_number < children; ++child_number) {
        SCOPED_TRACE(child_number);
        std::array<int, 2> ends{};
        ASSERT_EQ(socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, ends.data()), 0);
        End ours;
        ours.socket = FileDescriptor(ends[0]);
        const int process = fork();
        ASSERT_NE(process, -1);
        if (process == 0) {
            ours.socket.reset();
            End theirs;
            theirs.socket = FileDescriptor(ends[1]);
            theirs.begin();
            SharedMemoryAgreement::Outcome outcome = SharedMemoryAgreement::Outcome::InProgress;
            while (outcome == SharedMemoryAgreement::Outcome::InProgress) {
                outcome = theirs.agreement->proceed();
                (void)readable(theirs.socket.get(), 1);
            }
            if (outcome != SharedMemoryAgreement::Outcome::UseMemory) {
                _exit(1);
            }
            theirs.connect(std::chrono::seconds{6});
            for (int64_t number = 0;;) {
                const std::string text = std::to_string(number) + std::string(static_cast<size_t>(number % 700), 'x');
                number += send_text(*theirs.connection, text) == SharedRingBufferSendOutcome::Sent ? 1 : 0;
            }
        }
        Child child(process);
        close(ends[1]);
        ours.begin();
        SharedMemoryAgreement::Outcome outcome = SharedMemoryAgreement::Outcome::InProgress;
        // The first hundred are let run before they are killed, and the rest are killed while they agree or soon after.
        const auto kill_at =
            std::chrono::steady_clock::now() + std::chrono::microseconds{child_number < 100 ? 2000 + child_number * 37 : (child_number - 100) * 9};
        bool killed = false;
        int64_t next = 0;
        bool socket_closed = false;
        while (true) {
            if (!killed && std::chrono::steady_clock::now() >= kill_at) {
                ASSERT_TRUE(child.kill_now());
                killed = true;
            }
            if (outcome == SharedMemoryAgreement::Outcome::InProgress) {
                outcome = ours.agreement->proceed();
                if (outcome == SharedMemoryAgreement::Outcome::UseMemory) {
                    ours.connect(std::chrono::seconds{6});
                }
                continue;
            }
            if (outcome != SharedMemoryAgreement::Outcome::UseMemory) {
                break;
            }
            const Received received = ours.connection->receive();
            ASSERT_NE(received, Received::Failed);
            if (received == Received::Message) {
                ASSERT_EQ(text_of(*ours.connection), std::to_string(next) + std::string(static_cast<size_t>(next % 700), 'x'));
                ++next;
                continue;
            }
            if (socket_closed) {
                break;
            }
            if (readable(ours.socket.get(), 0)) {
                ours.connection->socket_closed();
                socket_closed = true;
            }
        }
        received_in_all += next;
        ASSERT_TRUE(killed) << "the connection ended before the child was killed: " << ours.agreement->reason();
        const int status = child.wait_for_end();
        // NOLINTNEXTLINE(misc-include-cleaner) -- the macro is in a header of the C library that sys/wait.h, included above, provides it from
        ASSERT_TRUE(WIFSIGNALED(status)) << "the child stopped by itself, with " << status;
    }
    // Otherwise the children were killed too early for the test to show anything.
    EXPECT_GT(received_in_all, 10'000);
}

} // namespaces

// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <cstddef>
#include <cstdint>
#include <cstring>

#include <array>
#include <chrono>
#include <filesystem>
#include <iterator>
#include <memory>
#include <string>
#include <vector>

#include <asm-generic/socket.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <unistd.h>

#include <gtest/gtest.h>

#include <pubsub_itc_fw/FileDescriptor.hpp>
#include <pubsub_itc_fw/HighResolutionClock.hpp>
#include <pubsub_itc_fw/PreconditionAssertion.hpp>
#include <pubsub_itc_fw/SharedMemory.hpp>
#include <pubsub_itc_fw/SharedMemoryAgreement.hpp>
#include <pubsub_itc_fw/SharedMemoryFailure.hpp>
#include <pubsub_itc_fw/SharedMemoryFailureCount.hpp>
#include <pubsub_itc_fw/SharedRingBufferSenderPart.hpp>

namespace pubsub_itc_fw::tests {

namespace {

using Outcome = SharedMemoryAgreement::Outcome;
using Terms = SharedMemoryAgreement::Terms;

constexpr int64_t slots_one_way = 64;
constexpr int64_t slots_other_way = 16;

// What goes over the socket, written out again here, so that a change to it that would stop two builds understanding one another fails a test.
constexpr uint64_t run_word = 0x5053'4D52'554E'0001ULL;
constexpr uint64_t offer_word = 0x5053'4D4F'4645'0002ULL;
constexpr uint64_t answer_word = 0x5053'4D41'4E53'0003ULL;
using RawMessage = std::array<uint64_t, 5>;

int64_t open_descriptors() {
    const std::filesystem::directory_iterator all("/proc/self/fd");
    return std::distance(begin(all), end(all));
}

} // namespaces

class SharedMemoryAgreementTest : public ::testing::Test {
  protected:
    // The first exception in a program has the stack trace library open the files of the program and its libraries, and keep them open. It is thrown
    // here, so that they are not counted as left open by a test.
    static void SetUpTestSuite() {
        EXPECT_THROW((SharedMemoryFailureCount{0, std::chrono::minutes{10}}), PreconditionAssertion);
    }

    void SetUp() override {
        open_before_ = open_descriptors();
        std::array<int, 2> ends{};
        ASSERT_EQ(socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, ends.data()), 0);
        first_socket_ = FileDescriptor(ends[0]);
        second_socket_ = FileDescriptor(ends[1]);
    }

    // Whatever happened, nothing may be left open.
    void TearDown() override {
        first_.reset();
        second_.reset();
        first_socket_.reset();
        second_socket_.reset();
        EXPECT_EQ(open_descriptors(), open_before_);
    }

    void make_first() {
        first_ = std::make_unique<SharedMemoryAgreement>(first_socket_.get(), first_terms_, first_failures_);
    }

    void make_both() {
        make_first();
        second_ = std::make_unique<SharedMemoryAgreement>(second_socket_.get(), second_terms_, second_failures_);
    }

    // Lets each go on in turn until neither waits.
    void run_both() {
        for (int turn = 0; turn < 10 && (first_outcome_ == Outcome::InProgress || second_outcome_ == Outcome::InProgress); ++turn) {
            if (first_outcome_ == Outcome::InProgress) {
                first_outcome_ = first_->proceed();
            }
            if (second_outcome_ == Outcome::InProgress) {
                second_outcome_ = second_->proceed();
            }
        }
    }

    void expect_both_use_the_socket(const std::string& first_reason, const std::string& second_reason) {
        make_both();
        run_both();
        EXPECT_EQ(first_outcome_, Outcome::UseSocket);
        EXPECT_EQ(second_outcome_, Outcome::UseSocket);
        EXPECT_NE(first_->reason().find(first_reason), std::string::npos) << first_->reason();
        EXPECT_NE(second_->reason().find(second_reason), std::string::npos) << second_->reason();
        // Nothing of the memory is kept, though both agreements are still there.
        EXPECT_EQ(open_descriptors(), open_before_ + 2);
    }

    // Sends bytes as a program that keeps to no rules might, with any descriptors.
    void send_raw(const void* data, size_t bytes, const std::vector<int>& descriptors = {}) const {
        std::array<uint8_t, 256> copy{};
        std::memcpy(copy.data(), data, bytes);
        iovec part{copy.data(), bytes};
        msghdr header{};
        header.msg_iov = &part;
        header.msg_iovlen = 1;
        alignas(cmsghdr) std::array<uint8_t, 256> control{};
        if (!descriptors.empty()) {
            const size_t descriptor_bytes = descriptors.size() * sizeof(int);
            header.msg_control = control.data();
            header.msg_controllen = CMSG_SPACE(descriptor_bytes);
            cmsghdr* first = CMSG_FIRSTHDR(&header);
            first->cmsg_level = SOL_SOCKET;
            first->cmsg_type = SCM_RIGHTS;
            first->cmsg_len = CMSG_LEN(descriptor_bytes);
            std::memcpy(CMSG_DATA(first), descriptors.data(), descriptor_bytes);
        }
        ASSERT_EQ(sendmsg(second_socket_.get(), &header, MSG_NOSIGNAL), static_cast<ssize_t>(bytes));
    }

    void send_raw(const RawMessage& message, const std::vector<int>& descriptors = {}) const {
        send_raw(message.data(), sizeof(message), descriptors);
    }

    [[nodiscard]] static RawMessage offer(uint64_t version, int64_t slots) {
        return {offer_word, 0, version, static_cast<uint64_t>(slots), 1};
    }

    // The first program is real, and has sent its offer to one that keeps to no rules.
    void first_has_offered() {
        make_first();
        ASSERT_EQ(first_->proceed(), Outcome::InProgress);
        send_raw(RawMessage{run_word, 2, 0, 0, 0});
        ASSERT_EQ(first_->proceed(), Outcome::InProgress);
    }

    void expect_failure(const std::string& reason) {
        EXPECT_EQ(first_->proceed(), Outcome::Failed);
        EXPECT_NE(first_->reason().find(reason), std::string::npos) << first_->reason();
        EXPECT_EQ(first_->proceed(), Outcome::Failed);
    }

    int64_t open_before_{0};
    FileDescriptor first_socket_;
    FileDescriptor second_socket_;
    Terms first_terms_{1, getuid(), slots_one_way, slots_other_way};
    Terms second_terms_{2, getuid(), slots_other_way, slots_one_way};
    SharedMemoryFailureCount first_failures_{3, std::chrono::minutes{10}};
    SharedMemoryFailureCount second_failures_{3, std::chrono::minutes{10}};
    std::unique_ptr<SharedMemoryAgreement> first_;
    std::unique_ptr<SharedMemoryAgreement> second_;
    Outcome first_outcome_{Outcome::InProgress};
    Outcome second_outcome_{Outcome::InProgress};
};

TEST_F(SharedMemoryAgreementTest, BothUseTheMemoryAndEachReadsAndWakesTheOther) {
    make_both();
    run_both();
    ASSERT_EQ(first_outcome_, Outcome::UseMemory) << first_->reason();
    ASSERT_EQ(second_outcome_, Outcome::UseMemory) << second_->reason();
    SharedMemoryAgreement::Agreed first = first_->take_agreed();
    SharedMemoryAgreement::Agreed second = second_->take_agreed();
    // The agreements are over, and what was agreed goes on.
    first_.reset();
    second_.reset();

    static_cast<uint8_t*>(first.ours->writable())[5] = 42;
    static_cast<uint8_t*>(second.ours->writable())[6] = 43;
    EXPECT_EQ(static_cast<const uint8_t*>(second.theirs->readable())[5], 42);
    EXPECT_EQ(static_cast<const uint8_t*>(first.theirs->readable())[6], 43);

    char byte = 0;
    ASSERT_EQ(send(first.tell_of_message.get(), "a", 1, MSG_DONTWAIT | MSG_NOSIGNAL), 1);
    EXPECT_EQ(recv(second.message_arrives.get(), &byte, 1, MSG_DONTWAIT), 1);
    EXPECT_EQ(byte, 'a');
    ASSERT_EQ(send(second.tell_of_room.get(), "b", 1, MSG_DONTWAIT | MSG_NOSIGNAL), 1);
    EXPECT_EQ(recv(first.room_arrives.get(), &byte, 1, MSG_DONTWAIT), 1);
    EXPECT_EQ(byte, 'b');
}

TEST_F(SharedMemoryAgreementTest, WhatIsAgreedCanBeTakenOnlyOnceAndOnlyWhenThereIsSome) {
    make_both();
    EXPECT_THROW((void)first_->take_agreed(), PreconditionAssertion);
    run_both();
    ASSERT_EQ(first_outcome_, Outcome::UseMemory);
    { const SharedMemoryAgreement::Agreed agreed = first_->take_agreed(); }
    EXPECT_THROW((void)first_->take_agreed(), PreconditionAssertion);
}

TEST_F(SharedMemoryAgreementTest, AProgramThatCannotMakeMemoryHasBothUseTheSocket) {
    // More than SharedMemory gives out. The other expects the same number, so that is not why it is refused.
    first_terms_.slots_to_send = int64_t{1} << 30;
    second_terms_.slots_to_receive = first_terms_.slots_to_send;
    expect_both_use_the_socket("the memory could not be made", "offered no shared memory");
}

TEST_F(SharedMemoryAgreementTest, ProgramsThatExpectDifferentSizesBothUseTheSocket) {
    second_terms_.slots_to_receive = slots_one_way * 2;
    expect_both_use_the_socket("cannot use shared memory for this connection", "sends through 64 slots, and this one is set to receive through 128");
}

TEST_F(SharedMemoryAgreementTest, AfterTooManyFailuresBothUseTheSocketAndTheReasonNamesThem) {
    first_failures_.other_program_is(second_terms_.run);
    first_failures_.count(SharedMemoryFailure::WrongCheckValue, HighResolutionClock::now());
    first_failures_.count(SharedMemoryFailure::MessageNotCompleted, HighResolutionClock::now());
    first_failures_.count(SharedMemoryFailure::ImpossibleValue, HighResolutionClock::now());
    expect_both_use_the_socket("failed too often between these two programs: a message with the wrong check value; a message not completed in time; a position",
                               "offered no shared memory");
}

TEST_F(SharedMemoryAgreementTest, FailuresWithAnEarlierRunAreNotHeldAgainstTheNext) {
    first_failures_.other_program_is(second_terms_.run - 1);
    for (int failure = 0; failure < 3; ++failure) {
        first_failures_.count(SharedMemoryFailure::WrongCheckValue, HighResolutionClock::now());
    }
    ASSERT_TRUE(first_failures_.given_up());
    make_both();
    run_both();
    EXPECT_EQ(first_outcome_, Outcome::UseMemory) << first_->reason();
    EXPECT_EQ(second_outcome_, Outcome::UseMemory) << second_->reason();
}

TEST_F(SharedMemoryAgreementTest, AMessageSentStraightAfterTheAnswerIsLeftOnTheSocket) {
    second_terms_.slots_to_receive = slots_one_way * 2;
    make_both();
    while (second_outcome_ == Outcome::InProgress) {
        (void)first_->proceed();
        second_outcome_ = second_->proceed();
    }
    ASSERT_EQ(second_outcome_, Outcome::UseSocket);
    ASSERT_EQ(send(second_socket_.get(), "first message", 13, MSG_NOSIGNAL), 13);
    ASSERT_EQ(first_->proceed(), Outcome::UseSocket);
    std::array<char, 64> read{};
    ASSERT_EQ(recv(first_socket_.get(), read.data(), read.size(), MSG_DONTWAIT), 13);
    EXPECT_STREQ(read.data(), "first message");
}

TEST_F(SharedMemoryAgreementTest, AProgramOfAnotherUserIsRefusedBeforeAnythingIsSent) {
    first_terms_.other_user = getuid() + 1;
    make_first();
    expect_failure("the other program runs as user");
    std::array<char, 8> read{};
    EXPECT_EQ(recv(second_socket_.get(), read.data(), read.size(), MSG_DONTWAIT), -1);
}

TEST_F(SharedMemoryAgreementTest, AProgramThatClosesTheSocketBeforeItAnswersHasTheOtherGiveUp) {
    enum class SentBefore : uint8_t { Nothing, ItsRun, ItsOffer };
    for (const SentBefore sent : {SentBefore::Nothing, SentBefore::ItsRun, SentBefore::ItsOffer}) {
        SCOPED_TRACE(static_cast<int>(sent));
        TearDown();
        SetUp();
        make_first();
        ASSERT_EQ(first_->proceed(), Outcome::InProgress);
        if (sent != SentBefore::Nothing) {
            send_raw(RawMessage{run_word, 2, 0, 0, 0});
        }
        if (sent == SentBefore::ItsOffer) {
            // Not its own end of the connection, which the first program would then keep open.
            std::array<int, 2> ends{};
            ASSERT_EQ(socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, ends.data()), 0);
            const FileDescriptor one_end(ends[0]);
            const FileDescriptor other_end(ends[1]);
            auto [memory, why] = SharedMemory::create(SharedMemoryAgreement::bytes_of_memory(slots_other_way));
            ASSERT_NE(memory, nullptr) << why;
            send_raw(offer(SharedRingBufferSenderPart::current_layout_version, slots_other_way), {memory->descriptor(), other_end.get(), other_end.get()});
            ASSERT_EQ(first_->proceed(), Outcome::InProgress);
        }
        second_socket_.reset();
        EXPECT_EQ(first_->proceed(), Outcome::Failed);
        EXPECT_EQ(open_descriptors(), open_before_ + 1);
    }
}

TEST_F(SharedMemoryAgreementTest, AProgramThatAnswersAndClosesTheSocketWithoutReadingTheAnswerToItHasTheOtherGiveUp) {
    // It had not read both answers, so it cannot have sent a message yet, and none is lost.
    make_both();
    ASSERT_EQ(second_->proceed(), Outcome::InProgress);
    ASSERT_EQ(first_->proceed(), Outcome::InProgress);
    ASSERT_EQ(second_->proceed(), Outcome::InProgress);
    second_.reset();
    second_socket_.reset();
    EXPECT_EQ(first_->proceed(), Outcome::Failed);
}

TEST_F(SharedMemoryAgreementTest, WhatAProgramSentInTheMemoryBeforeItDiedCanStillBeRead) {
    make_both();
    ASSERT_EQ(first_->proceed(), Outcome::InProgress);
    ASSERT_EQ(second_->proceed(), Outcome::InProgress);
    ASSERT_EQ(first_->proceed(), Outcome::InProgress);
    // The second program knows both answers before the first does, and sends at once.
    ASSERT_EQ(second_->proceed(), Outcome::UseMemory) << second_->reason();
    {
        SharedMemoryAgreement::Agreed agreed = second_->take_agreed();
        static_cast<uint8_t*>(agreed.ours->writable())[9] = 42;
    }
    second_.reset();
    second_socket_.reset();
    ASSERT_EQ(first_->proceed(), Outcome::UseMemory) << first_->reason();
    const SharedMemoryAgreement::Agreed agreed = first_->take_agreed();
    EXPECT_EQ(static_cast<const uint8_t*>(agreed.theirs->readable())[9], 42);
}

TEST_F(SharedMemoryAgreementTest, MessagesThatArriveAByteAtATimeAreReadAllTheSame) {
    make_first();
    ASSERT_EQ(first_->proceed(), Outcome::InProgress);
    const auto in_bytes = [&](const RawMessage& message, const std::vector<int>& descriptors) {
        const auto* bytes = reinterpret_cast<const uint8_t*>(message.data());
        for (size_t index = 0; index < sizeof(message); ++index) {
            EXPECT_EQ(first_->proceed(), Outcome::InProgress);
            send_raw(bytes + index, 1, index == 0 ? descriptors : std::vector<int>{});
        }
    };
    auto [memory, why] = SharedMemory::create(SharedMemoryAgreement::bytes_of_memory(slots_other_way));
    ASSERT_NE(memory, nullptr) << why;
    in_bytes(RawMessage{run_word, 2, 0, 0, 0}, {});
    in_bytes(offer(SharedRingBufferSenderPart::current_layout_version, slots_other_way), {memory->descriptor(), second_socket_.get(), second_socket_.get()});
    in_bytes(RawMessage{answer_word, 0, 0, 0, 1}, {});
    EXPECT_EQ(first_->proceed(), Outcome::UseMemory) << first_->reason();
}

TEST_F(SharedMemoryAgreementTest, AnotherVersionOfTheLayoutIsRefusedAndTheSocketUsed) {
    first_has_offered();
    auto [memory, why] = SharedMemory::create(SharedMemoryAgreement::bytes_of_memory(slots_other_way));
    ASSERT_NE(memory, nullptr) << why;
    send_raw(offer(SharedRingBufferSenderPart::current_layout_version + 1, slots_other_way),
             {memory->descriptor(), second_socket_.get(), second_socket_.get()});
    send_raw(RawMessage{answer_word, 0, 0, 0, 1});
    EXPECT_EQ(first_->proceed(), Outcome::UseSocket);
    EXPECT_NE(first_->reason().find("version 2 of the layout of the memory, and this one with 1"), std::string::npos) << first_->reason();
}

TEST_F(SharedMemoryAgreementTest, MemoryThatIsNotSealedOrNotTheRightSizeIsRefused) {
    for (const bool sealed : {false, true}) {
        SCOPED_TRACE(sealed);
        TearDown();
        SetUp();
        first_has_offered();
        const FileDescriptor unsealed(memfd_create("test", MFD_CLOEXEC | MFD_ALLOW_SEALING));
        ASSERT_EQ(ftruncate(unsealed.get(), SharedMemoryAgreement::bytes_of_memory(slots_other_way)), 0);
        auto [wrong_size, why] = SharedMemory::create(3 * SharedMemoryAgreement::bytes_of_memory(slots_other_way));
        ASSERT_NE(wrong_size, nullptr) << why;
        send_raw(offer(SharedRingBufferSenderPart::current_layout_version, slots_other_way),
                 {sealed ? wrong_size->descriptor() : unsealed.get(), second_socket_.get(), second_socket_.get()});
        send_raw(RawMessage{answer_word, 0, 0, 0, 1});
        EXPECT_EQ(first_->proceed(), Outcome::UseSocket);
        EXPECT_NE(first_->reason().find("the memory offered cannot be used"), std::string::npos) << first_->reason();
    }
}

TEST_F(SharedMemoryAgreementTest, ADescriptorForWakingThatIsNotAUnixSocketIsRefused) {
    first_has_offered();
    auto [memory, why] = SharedMemory::create(SharedMemoryAgreement::bytes_of_memory(slots_other_way));
    ASSERT_NE(memory, nullptr) << why;
    const FileDescriptor other_kind(socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0));
    send_raw(offer(SharedRingBufferSenderPart::current_layout_version, slots_other_way), {memory->descriptor(), second_socket_.get(), other_kind.get()});
    send_raw(RawMessage{answer_word, 0, 0, 0, 1});
    EXPECT_EQ(first_->proceed(), Outcome::UseSocket);
    EXPECT_NE(first_->reason().find("not a socket of the right kind"), std::string::npos) << first_->reason();
}

TEST_F(SharedMemoryAgreementTest, MoreDescriptorsThanAnOfferHasAreClosedAndTheConnectionFails) {
    first_has_offered();
    const int own = second_socket_.get();
    send_raw(offer(SharedRingBufferSenderPart::current_layout_version, slots_other_way), {own, own, own, own, own});
    expect_failure("more descriptors than it may");
}

TEST_F(SharedMemoryAgreementTest, DescriptorsSpreadOverTheBytesOfAnOfferAreCountedTogether) {
    first_has_offered();
    const RawMessage message = offer(SharedRingBufferSenderPart::current_layout_version, slots_other_way);
    const auto* bytes = reinterpret_cast<const uint8_t*>(message.data());
    const int own = second_socket_.get();
    send_raw(bytes, 1, {own, own});
    send_raw(bytes + 1, 1, {own, own});
    expect_failure("more descriptors than it may");
}

TEST_F(SharedMemoryAgreementTest, AnOfferWithoutItsDescriptorsFails) {
    first_has_offered();
    send_raw(offer(SharedRingBufferSenderPart::current_layout_version, slots_other_way), {second_socket_.get()});
    expect_failure("passed 1 descriptors and not 3");
}

TEST_F(SharedMemoryAgreementTest, ADescriptorWithAMessageThatHasNoneFails) {
    make_first();
    send_raw(RawMessage{run_word, 2, 0, 0, 0}, {second_socket_.get()});
    expect_failure("passed 1 descriptors and not 0");
}

TEST_F(SharedMemoryAgreementTest, AMessageOutOfTurnFails) {
    make_first();
    send_raw(RawMessage{answer_word, 0, 0, 0, 1});
    expect_failure("something other than what comes next");
}

} // namespaces

// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstring>

#include <array>
#include <memory>
#include <string>
#include <utility>

#include <asm-generic/socket.h>
#include <sys/socket.h>
#include <sys/types.h>

#include <fmt/format.h>

#include <pubsub_itc_fw/FileDescriptor.hpp>
#include <pubsub_itc_fw/PreconditionAssertion.hpp>
#include <pubsub_itc_fw/SharedMemory.hpp>
#include <pubsub_itc_fw/SharedMemoryAgreement.hpp>
#include <pubsub_itc_fw/SharedMemoryFailureCount.hpp>
#include <pubsub_itc_fw/SharedRingBufferReaderPart.hpp>
#include <pubsub_itc_fw/SharedRingBufferSenderPart.hpp>
#include <pubsub_itc_fw/StringUtils.hpp>

namespace pubsub_itc_fw {

namespace {

// The first word of each message. Values that nothing else is likely to send.
constexpr uint64_t this_is_my_run = 0x5053'4D52'554E'0001ULL;
constexpr uint64_t this_is_my_offer = 0x5053'4D4F'4645'0002ULL;
constexpr uint64_t this_is_my_answer = 0x5053'4D41'4E53'0003ULL;

// Whether a descriptor is a Unix domain socket that carries a stream of bytes, and is not one that listens.
bool can_wake(int descriptor) {
    const auto option_is = [&](int option, int wanted) {
        int value = 0;
        socklen_t length = sizeof(value);
        return getsockopt(descriptor, SOL_SOCKET, option, &value, &length) == 0 && value == wanted;
    };
    return option_is(SO_DOMAIN, AF_UNIX) && option_is(SO_TYPE, SOCK_STREAM) && option_is(SO_ACCEPTCONN, 0);
}

} // namespaces

SharedMemoryAgreement::SharedMemoryAgreement(int socket, const Terms& terms, SharedMemoryFailureCount& failures)
    : socket_(socket), terms_(terms), failures_(failures) {
    if (socket < 0) {
        throw PreconditionAssertion("SharedMemoryAgreement: there is no socket", __FILE__, __LINE__);
    }
    SharedRingBufferSenderPart::check_slot_count(terms.slots_to_send);
    SharedRingBufferSenderPart::check_slot_count(terms.slots_to_receive);
}

int64_t SharedMemoryAgreement::bytes_of_memory(int64_t slots_to_send) {
    return SharedRingBufferSenderPart::bytes_needed(slots_to_send) + static_cast<int64_t>(sizeof(SharedRingBufferReaderPart));
}

SharedMemoryAgreement::Outcome SharedMemoryAgreement::proceed() {
    if (step_ == Step::SayWhichRun) {
        Message run;
        run.what = this_is_my_run;
        run.run = terms_.run;
        if (!other_user_is_right() || !send_message(run, nullptr)) {
            return outcome_;
        }
        step_ = Step::ReadRun;
    }
    if (step_ == Step::ReadRun) {
        if (!message_arrived(this_is_my_run)) {
            return outcome_;
        }
        failures_.other_program_is(arriving_.run);
        Message offer;
        make_offer(offer);
        const std::array<int, descriptors_in_offer> descriptors{offer.yes == 1 ? agreed_.ours->descriptor() : -1, agreed_.tell_of_message.get(),
                                                                agreed_.tell_of_room.get()};
        const bool sent = send_message(offer, offer.yes == 1 ? &descriptors : nullptr);
        // The two ends that were sent are the other program's now. The ones that arrive with its offer take their places here.
        agreed_.tell_of_message.reset();
        agreed_.tell_of_room.reset();
        if (!sent) {
            return outcome_;
        }
        step_ = Step::ReadOffer;
    }
    if (step_ == Step::ReadOffer) {
        if (!message_arrived(this_is_my_offer)) {
            return outcome_;
        }
        agrees_ = accept_offer();
        if (!agrees_) {
            let_go();
        }
        Message answer;
        answer.what = this_is_my_answer;
        answer.yes = agrees_ ? 1 : 0;
        if (!send_message(answer, nullptr)) {
            return outcome_;
        }
        step_ = Step::ReadAnswer;
    }
    if (step_ == Step::ReadAnswer) {
        if (!message_arrived(this_is_my_answer)) {
            return outcome_;
        }
        step_ = Step::Finished;
        if (agrees_ && arriving_.yes == 1) {
            outcome_ = Outcome::UseMemory;
        } else {
            if (agrees_) {
                reason_ = "the other program cannot use shared memory for this connection, and says why itself";
            }
            let_go();
            outcome_ = Outcome::UseSocket;
        }
    }
    return outcome_;
}

SharedMemoryAgreement::Agreed SharedMemoryAgreement::take_agreed() {
    if (outcome_ != Outcome::UseMemory || agreed_.ours == nullptr) {
        throw PreconditionAssertion("SharedMemoryAgreement: there is no memory to hand over", __FILE__, __LINE__);
    }
    return std::move(agreed_);
}

bool SharedMemoryAgreement::other_user_is_right() {
    ucred other{};
    socklen_t length = sizeof(other);
    if (getsockopt(socket_, SOL_SOCKET, SO_PEERCRED, &other, &length) == -1) {
        fail(fmt::format("it cannot be found out which user the other program runs as: {}", StringUtils::get_errno_string()));
        return false;
    }
    if (other.uid != terms_.other_user) {
        fail(fmt::format("the other program runs as user {} and not {}", other.uid, terms_.other_user));
        return false;
    }
    return true;
}

void SharedMemoryAgreement::make_offer(Message& offer) {
    offer.what = this_is_my_offer;
    offer.layout_version = SharedRingBufferSenderPart::current_layout_version;
    offer.slots = terms_.slots_to_send;
    if (failures_.given_up()) {
        reason_ = fmt::format("shared memory has failed too often between these two programs: {}", failures_.description());
        return;
    }
    auto [memory, why] = SharedMemory::create(bytes_of_memory(terms_.slots_to_send));
    if (memory == nullptr) {
        reason_ = fmt::format("the memory could not be made: {}", why);
        return;
    }
    std::array<int, 2> for_messages{-1, -1};
    std::array<int, 2> for_room{-1, -1};
    const bool made = socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0, for_messages.data()) == 0 &&
                      socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0, for_room.data()) == 0;
    const std::string error = made ? "" : StringUtils::get_errno_string();
    agreed_.message_arrives = FileDescriptor(for_messages[0]);
    agreed_.tell_of_message = FileDescriptor(for_messages[1]);
    agreed_.room_arrives = FileDescriptor(for_room[0]);
    agreed_.tell_of_room = FileDescriptor(for_room[1]);
    if (!made) {
        reason_ = fmt::format("the sockets for waking could not be made: {}", error);
        let_go();
        return;
    }
    // Everything is in place before the other program can see it.
    auto* start = static_cast<uint8_t*>(memory->writable());
    (void)SharedRingBufferSenderPart::create(start, terms_.slots_to_send);
    new (start + SharedRingBufferSenderPart::bytes_needed(terms_.slots_to_send)) SharedRingBufferReaderPart();
    agreed_.ours = std::move(memory);
    offer.yes = 1;
}

bool SharedMemoryAgreement::send_message(const Message& message, const std::array<int, descriptors_in_offer>* descriptors) {
    Message copy = message;
    iovec bytes{&copy, sizeof(copy)};
    msghdr header{};
    header.msg_iov = &bytes;
    header.msg_iovlen = 1;
    alignas(cmsghdr) std::array<uint8_t, CMSG_SPACE(descriptors_in_offer * sizeof(int))> control{};
    if (descriptors != nullptr) {
        header.msg_control = control.data();
        header.msg_controllen = control.size();
        cmsghdr* first = CMSG_FIRSTHDR(&header);
        first->cmsg_level = SOL_SOCKET;
        first->cmsg_type = SCM_RIGHTS;
        first->cmsg_len = CMSG_LEN(descriptors_in_offer * sizeof(int));
        std::memcpy(CMSG_DATA(first), descriptors->data(), sizeof(*descriptors));
    }
    ssize_t sent = -1;
    do {
        sent = sendmsg(socket_, &header, MSG_DONTWAIT | MSG_NOSIGNAL);
    } while (sent == -1 && errno == EINTR);
    // The three messages are far smaller than the room a new socket has, so one that does not go whole means that something is wrong.
    if (sent != static_cast<ssize_t>(sizeof(copy))) {
        fail(fmt::format("what has to be agreed could not be sent: {}", sent == -1 ? StringUtils::get_errno_string() : "only part of it went"));
        return false;
    }
    return true;
}

bool SharedMemoryAgreement::message_arrived(uint64_t expected) {
    if (arrived_bytes_ == sizeof(Message)) {
        arrived_bytes_ = 0;
    }
    while (arrived_bytes_ < sizeof(Message)) {
        iovec bytes{reinterpret_cast<uint8_t*>(&arriving_) + arrived_bytes_, sizeof(Message) - arrived_bytes_};
        alignas(cmsghdr) std::array<uint8_t, CMSG_SPACE(descriptors_in_offer * sizeof(int))> control{};
        msghdr header{};
        header.msg_iov = &bytes;
        header.msg_iovlen = 1;
        header.msg_control = control.data();
        header.msg_controllen = control.size();
        const ssize_t received = recvmsg(socket_, &header, MSG_DONTWAIT | MSG_CMSG_CLOEXEC);
        if (received == -1 && errno == EINTR) {
            continue;
        }
        if (received == -1 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            return false;
        }
        if (received == -1) {
            fail(fmt::format("the socket could not be read: {}", StringUtils::get_errno_string()));
            return false;
        }
        if (!keep_descriptors_received(&header)) {
            return false;
        }
        if (received == 0) {
            fail("the other program closed the socket before the two had agreed");
            return false;
        }
        arrived_bytes_ += static_cast<size_t>(received);
    }
    if (arriving_.what != expected) {
        fail("the other program sent something other than what comes next");
        return false;
    }
    const size_t wanted = expected == this_is_my_offer && arriving_.yes == 1 ? descriptors_in_offer : 0;
    if (received_count_ != wanted) {
        fail(fmt::format("the other program passed {} descriptors and not {}", received_count_, wanted));
        return false;
    }
    return true;
}

bool SharedMemoryAgreement::keep_descriptors_received(void* header) {
    auto* received = static_cast<msghdr*>(header);
    // Every descriptor is taken over before anything is decided, so that each is closed whatever happens.
    bool too_many = (static_cast<unsigned int>(received->msg_flags) & static_cast<unsigned int>(MSG_CTRUNC)) != 0;
    for (cmsghdr* part = CMSG_FIRSTHDR(received); part != nullptr; part = CMSG_NXTHDR(received, part)) {
        if (part->cmsg_level != SOL_SOCKET || part->cmsg_type != SCM_RIGHTS) {
            continue;
        }
        const size_t count = (part->cmsg_len - CMSG_LEN(0)) / sizeof(int);
        for (size_t index = 0; index < count; ++index) {
            int descriptor = -1;
            std::memcpy(&descriptor, CMSG_DATA(part) + index * sizeof(int), sizeof(int));
            FileDescriptor taken(descriptor);
            if (received_count_ == received_.size()) {
                too_many = true;
                continue;
            }
            received_[received_count_] = std::move(taken);
            ++received_count_;
        }
    }
    if (too_many) {
        fail("the other program passed more descriptors than it may");
    }
    return !too_many;
}

bool SharedMemoryAgreement::accept_offer() {
    if (agreed_.ours == nullptr) {
        // reason_ says why since the offer was made.
        return false;
    }
    if (arriving_.yes != 1) {
        reason_ = "the other program offered no shared memory, and says why itself";
        return false;
    }
    if (arriving_.layout_version != SharedRingBufferSenderPart::current_layout_version) {
        reason_ = fmt::format("the other program was built with version {} of the layout of the memory, and this one with {}", arriving_.layout_version,
                              SharedRingBufferSenderPart::current_layout_version);
        return false;
    }
    if (arriving_.slots != terms_.slots_to_receive) {
        reason_ = fmt::format("the other program sends through {} slots, and this one is set to receive through {}", arriving_.slots, terms_.slots_to_receive);
        return false;
    }
    if (!can_wake(received_[1].get()) || !can_wake(received_[2].get())) {
        reason_ = "a descriptor for waking the other program is not a socket of the right kind";
        return false;
    }
    auto [memory, why] = SharedMemory::accept(received_[0].release(), bytes_of_memory(terms_.slots_to_receive));
    if (memory == nullptr) {
        reason_ = fmt::format("the memory offered cannot be used: {}", why);
        return false;
    }
    agreed_.theirs = std::move(memory);
    agreed_.tell_of_message = std::move(received_[1]);
    agreed_.tell_of_room = std::move(received_[2]);
    received_count_ = 0;
    return true;
}

void SharedMemoryAgreement::let_go() {
    agreed_ = Agreed{};
    for (FileDescriptor& descriptor : received_) {
        descriptor.reset();
    }
    received_count_ = 0;
}

void SharedMemoryAgreement::fail(const std::string& why) {
    reason_ = why;
    let_go();
    step_ = Step::Finished;
    outcome_ = Outcome::Failed;
}

} // namespaces

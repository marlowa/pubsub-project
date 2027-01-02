// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <cerrno>
#include <cstdint>

#include <array>
#include <atomic>
#include <chrono>
#include <utility>

#include <sys/socket.h>

#include <pubsub_itc_fw/SharedMemory.hpp>
#include <pubsub_itc_fw/SharedMemoryAgreement.hpp>
#include <pubsub_itc_fw/SharedMemoryConnection.hpp>
#include <pubsub_itc_fw/SharedMemoryFailure.hpp>
#include <pubsub_itc_fw/SharedRingBufferOutcome.hpp>
#include <pubsub_itc_fw/SharedRingBufferReaderPart.hpp>
#include <pubsub_itc_fw/SharedRingBufferSenderPart.hpp>

namespace pubsub_itc_fw {

namespace {

// In each program's memory the part for the messages it sends comes first, and after it the part that says how far it has read the other's.
SharedRingBufferSenderPart& sender_part_of_ours(SharedMemory& ours) {
    return *static_cast<SharedRingBufferSenderPart*>(ours.writable());
}

SharedRingBufferReaderPart& reader_part_of_ours(SharedMemory& ours, int64_t slots_to_send) {
    return *reinterpret_cast<SharedRingBufferReaderPart*>(static_cast<uint8_t*>(ours.writable()) + SharedRingBufferSenderPart::bytes_needed(slots_to_send));
}

const SharedRingBufferSenderPart& sender_part_of_theirs(const SharedMemory& theirs) {
    return *static_cast<const SharedRingBufferSenderPart*>(theirs.readable());
}

const SharedRingBufferReaderPart& reader_part_of_theirs(const SharedMemory& theirs, int64_t slots_to_receive) {
    return *reinterpret_cast<const SharedRingBufferReaderPart*>(static_cast<const uint8_t*>(theirs.readable()) +
                                                                SharedRingBufferSenderPart::bytes_needed(slots_to_receive));
}

// Takes the bytes that woke this thread, so that they do not wake it again. No more than one array of them: the other program could send them faster
// than they are read, and must not be able to keep this thread here. Any that are left wake it once more, which does no harm.
void take_wake_bytes(int descriptor) {
    std::array<uint8_t, 4096> bytes{};
    (void)recv(descriptor, bytes.data(), bytes.size(), MSG_DONTWAIT);
}

} // namespaces

SharedMemoryConnection::SharedMemoryConnection(SharedMemoryAgreement::Agreed agreed, const SharedMemoryAgreement::Terms& terms, int64_t longest_message,
                                               std::chrono::nanoseconds completed_within)
    : agreed_(std::move(agreed))
    , completed_within_(completed_within)
    , writer_(sender_part_of_ours(*agreed_.ours), reader_part_of_theirs(*agreed_.theirs, terms.slots_to_receive), terms.slots_to_send,
              [this]() { wake_other(agreed_.tell_of_message.get()); })
    , reader_(sender_part_of_theirs(*agreed_.theirs), reader_part_of_ours(*agreed_.ours, terms.slots_to_send), terms.slots_to_receive, longest_message,
              [this]() { wake_other(agreed_.tell_of_room.get()); }) {}

void SharedMemoryConnection::stopped_waiting_for_room() {
    writer_.stopped_waiting_for_room();
    take_wake_bytes(agreed_.room_arrives.get());
}

void SharedMemoryConnection::stopped_sleeping() {
    reader_.stopped_sleeping();
    take_wake_bytes(agreed_.message_arrives.get());
}

void SharedMemoryConnection::socket_closed() {
    reader_.connection_closed();
    socket_closed_ = true;
}

SharedMemoryConnection::Received SharedMemoryConnection::receive() {
    switch (reader_.take()) {
        case SharedRingBufferTakeOutcome::Message:
            return Received::Message;
        case SharedRingBufferTakeOutcome::Nothing:
            break;
        case SharedRingBufferTakeOutcome::Damaged:
            failure_ =
                reader_.damage() == SharedRingBufferDamage::WrongCheckValue ? SharedMemoryFailure::WrongCheckValue : SharedMemoryFailure::ImpossibleValue;
            return Received::Failed;
    }
    // Once the socket has closed, a message that the other program had begun when it died is never completed, and that is no failure of the memory.
    if (!socket_closed_ && reader_.time_waiting_for_reserved_message(std::chrono::steady_clock::now()) > completed_within_) {
        failure_ = SharedMemoryFailure::MessageNotCompleted;
        return Received::Failed;
    }
    return Received::Nothing;
}

void SharedMemoryConnection::wake_other(int descriptor) {
    times_other_was_woken_.fetch_add(1, std::memory_order_relaxed);
    const uint8_t byte = 1;
    // If there is no room for the byte, there are more than enough there already to wake it. If the other program has gone, there is nobody to wake, and
    // the socket of the connection says so.
    while (::send(descriptor, &byte, sizeof(byte), MSG_DONTWAIT | MSG_NOSIGNAL) == -1 && errno == EINTR) {}
}

} // namespaces

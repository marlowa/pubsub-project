// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <cstdint> // IWYU pragma: keep
#include <memory>
#include <utility>

#include <string>

#include <pubsub_itc_fw/SlabHandle.hpp>
#include <pubsub_itc_fw/TimerArmingNumber.hpp>

#include <pubsub_itc_fw/ConnectionID.hpp>
#include <pubsub_itc_fw/EventMessage.hpp>
#include <pubsub_itc_fw/EventType.hpp>
#include <pubsub_itc_fw/MirroredBuffer.hpp>
#include <pubsub_itc_fw/ThreadID.hpp>
#include <pubsub_itc_fw/TimerID.hpp>

namespace pubsub_itc_fw {

// Factory method implementations
EventMessage EventMessage::create_reactor_event(EventType type) {
    EventMessage message(type, nullptr, 0);
    return message;
}

EventMessage EventMessage::create_timer_event(TimerID timer_id, TimerArmingNumber arming_number) {
    EventMessage message(EventType(EventType::Timer), nullptr, 0);
    message.header_.timer_id = timer_id;
    message.header_.timer_arming_number = arming_number;
    return message;
}

EventMessage EventMessage::create_termination_event(const std::string& reason) {
    EventMessage message(EventType(EventType::Termination), nullptr, 0);
    message.header_.reason = reason;
    return message;
}

EventMessage EventMessage::create_pubsub_message(const uint8_t* data, int size, int16_t pdu_id, int64_t seq_no) {
    EventMessage message(EventType(EventType::PubSubCommunication), data, size);
    message.pdu_id_ = pdu_id;
    message.seq_no_ = seq_no;
    return message;
}

EventMessage EventMessage::create_itc_message(ThreadID originating_thread_id, const uint8_t* data, int size) {
    EventMessage message(EventType(EventType::InterthreadCommunication), data, size);
    message.header_.originating_thread_id = originating_thread_id;
    return message;
}

EventMessage EventMessage::create_carrying_message(ThreadID originating_thread_id, const uint8_t* object, int size, void (*destroyer)(const uint8_t* object)) {
    EventMessage message = create_itc_message(originating_thread_id, object, size);
    message.carried_object_destroyer_ = destroyer;
    return message;
}

void EventMessage::free_carried_object() {
    if (carried_object_destroyer_ == nullptr || payload_ == nullptr) {
        return;
    }
    void (*const destroyer)(const uint8_t* object) = carried_object_destroyer_;
    carried_object_destroyer_ = nullptr;
    destroyer(payload_);
    payload_ = nullptr;
}

void discarded_by_queue(EventMessage& message) {
    message.free_carried_object();
}

EventMessage EventMessage::create_raw_socket_message(const ConnectionID& connection_id, const uint8_t* data, int size, int64_t tail_position,
                                                     std::shared_ptr<MirroredBuffer> buffer_owner) {
    EventMessage message(EventType(EventType::RawSocketCommunication), data, size);
    message.header_.connection_id = connection_id;
    message.header_.tail_position = tail_position;
    message.raw_buffer_owner_ = std::move(buffer_owner);
    return message;
}

EventMessage EventMessage::create_framework_pdu_message(const uint8_t* data, int size, SlabHandle slab_id, const ConnectionID& connection_id, int16_t pdu_id,
                                                        int64_t seq_no) {
    EventMessage message(EventType(EventType::FrameworkPdu), data, size);
    message.slab_id_ = slab_id;
    message.header_.connection_id = connection_id;
    message.pdu_id_ = pdu_id;
    message.seq_no_ = seq_no;
    return message;
}

EventMessage EventMessage::create_connection_established_event(const ConnectionID& connection_id) {
    EventMessage message(EventType(EventType::ConnectionEstablished), nullptr, 0);
    message.header_.connection_id = connection_id;
    return message;
}

EventMessage EventMessage::create_connection_writable_event(const ConnectionID& connection_id) {
    EventMessage message(EventType(EventType::ConnectionWritable), nullptr, 0);
    message.header_.connection_id = connection_id;
    return message;
}

EventMessage EventMessage::create_connection_failed_event(const std::string& reason) {
    EventMessage message(EventType(EventType::ConnectionFailed), nullptr, 0);
    message.header_.reason = reason;
    return message;
}

EventMessage EventMessage::create_connection_lost_event(const ConnectionID& connection_id, const std::string& reason) {
    EventMessage message(EventType(EventType::ConnectionLost), nullptr, 0);
    message.header_.connection_id = connection_id;
    message.header_.reason = reason;
    return message;
}

// Getter method implementations
EventType EventMessage::type() const {
    return header_.type;
}

int EventMessage::payload_size() const {
    return header_.payload_size;
}

TimerID EventMessage::timer_id() const {
    return header_.timer_id;
}

TimerArmingNumber EventMessage::timer_arming_number() const {
    return header_.timer_arming_number;
}

const std::string& EventMessage::reason() const {
    return header_.reason;
}

ThreadID EventMessage::originating_thread_id() const {
    return header_.originating_thread_id;
}

const ConnectionID& EventMessage::connection_id() const {
    return header_.connection_id;
}

SlabHandle EventMessage::slab_id() const {
    return slab_id_;
}

int64_t EventMessage::tail_position() const {
    return header_.tail_position;
}

const uint8_t* EventMessage::payload() const {
    return payload_;
}

} // namespaces

// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <array>
#include <cstdint>
#include <memory>
#include <utility>

#include <gtest/gtest.h>

#include <pubsub_itc_fw/EventMessage.hpp>
#include <pubsub_itc_fw/EventType.hpp>
#include <pubsub_itc_fw/ThreadID.hpp>
#include <pubsub_itc_fw/TimerArmingNumber.hpp>
#include <pubsub_itc_fw/TimerID.hpp>
#include <pubsub_itc_fw/WalFollowing.hpp>

#include <pubsub_itc_fw/tests_common/CountedCarriedObject.hpp>

using namespace pubsub_itc_fw;
using pubsub_itc_fw::tests_common::CountedCarriedObject;
using pubsub_itc_fw::tests_common::message_carrying_a_counted_object;

namespace {

class EventMessageTest : public ::testing::Test {
  public:
    ~EventMessageTest() override = default;

    EventMessageTest() = default;
};

} // un-named namespace

// TEST 1: Reactor event creation
TEST_F(EventMessageTest, ReactorEventCreation) {
    const EventMessage m = EventMessage::create_reactor_event(EventType(EventType::Initial));

    EXPECT_EQ(m.type().as_tag(), EventType::Initial);
    EXPECT_EQ(m.originating_thread_id().get_value(), system_thread_id_value);

    // Reactor events have no payload
    EXPECT_EQ(m.payload_size(), 0U);
    EXPECT_EQ(m.payload(), nullptr);
}

// TEST 2: ITC message creation with payload
TEST_F(EventMessageTest, ItcMessageWithPayload) {
    const ThreadID origin(42);
    const uint8_t payload[4] = {10, 20, 30, 40};

    const EventMessage message = EventMessage::create_itc_message(origin, payload, 4);

    EXPECT_EQ(message.type().as_tag(), EventType::InterthreadCommunication);
    EXPECT_EQ(message.originating_thread_id().get_value(), 42);

    ASSERT_EQ(message.payload_size(), 4U);

    const auto* p = message.payload();
    EXPECT_EQ(p[0], 10);
    EXPECT_EQ(p[1], 20);
    EXPECT_EQ(p[2], 30);
    EXPECT_EQ(p[3], 40);
}

// TEST 3: ITC message with zero-length payload
TEST_F(EventMessageTest, ItcMessageZeroLengthPayload) {
    const ThreadID origin(7);

    const EventMessage message = EventMessage::create_itc_message(origin, nullptr, 0);

    EXPECT_EQ(message.type().as_tag(), EventType::InterthreadCommunication);
    EXPECT_EQ(message.originating_thread_id().get_value(), 7);

    EXPECT_EQ(message.payload_size(), 0U);
    EXPECT_EQ(message.payload(), nullptr);
}

// TEST 4: Timer event creation
TEST_F(EventMessageTest, TimerEventCreation) {
    const TimerID tid(12'345);

    const EventMessage message = EventMessage::create_timer_event(tid, TimerArmingNumber(9));

    EXPECT_EQ(message.type().as_tag(), EventType::Timer);
    EXPECT_EQ(message.timer_id().get_value(), 12'345);
    EXPECT_EQ(message.timer_arming_number(), TimerArmingNumber(9));

    EXPECT_EQ(message.payload_size(), 0U);
    EXPECT_EQ(message.payload(), nullptr);
}

// TEST 5: Termination event creation + reason()
TEST_F(EventMessageTest, TerminationEventReason) {
    const EventMessage message = EventMessage::create_termination_event("catastrophic failure");

    EXPECT_EQ(message.type().as_tag(), EventType::Termination);
    EXPECT_EQ(message.reason(), "catastrophic failure");
    EXPECT_EQ(message.originating_thread_id().get_value(), system_thread_id_value);

    EXPECT_EQ(message.payload_size(), 0U);
    EXPECT_EQ(message.payload(), nullptr);
}

// TEST 6: Move semantics
TEST_F(EventMessageTest, MoveSemantics) {
    const ThreadID origin(11);
    const uint8_t payload[2] = {9, 8};

    EventMessage original = EventMessage::create_itc_message(origin, payload, 2);
    const EventMessage moved = std::move(original);

    EXPECT_EQ(moved.type().as_tag(), EventType::InterthreadCommunication);
    EXPECT_EQ(moved.originating_thread_id().get_value(), 11);
    EXPECT_EQ(moved.payload_size(), 2U);

    const auto* p = moved.payload();
    EXPECT_EQ(p[0], 9);
    EXPECT_EQ(p[1], 8);
}

// TEST 8: EventType stringification
TEST_F(EventMessageTest, EventTypeToString) {
    EXPECT_EQ(EventType(EventType::Initial).as_string(), "Initial");
    EXPECT_EQ(EventType(EventType::AppReady).as_string(), "AppReady");
    EXPECT_EQ(EventType(EventType::Timer).as_string(), "Timer");
    EXPECT_EQ(EventType(EventType::InterthreadCommunication).as_string(), "InterthreadCommunication");
    EXPECT_EQ(EventType(EventType::Termination).as_string(), "Termination");
}

// A message made by carry() that is dropped without being delivered frees the object it carries, and only once
// (BUG-0390).
TEST_F(EventMessageTest, ACarriedObjectIsFreedOnceWhenItsMessageIsDropped) {
    CountedCarriedObject::destroyed = 0;
    EventMessage message = message_carrying_a_counted_object(ThreadID(1));
    EXPECT_EQ(CountedCarriedObject::destroyed, 0) << "making the message destroyed the object";

    message.free_carried_object();
    EXPECT_EQ(CountedCarriedObject::destroyed, 1) << "the dropped message did not free what it carried";
    EXPECT_EQ(message.payload(), nullptr) << "the message still points at the object it freed";

    message.free_carried_object();
    EXPECT_EQ(CountedCarriedObject::destroyed, 1) << "the object was freed twice";
}

// A message that carries no object, whose payload belongs to whoever made it, frees nothing and keeps its payload.
TEST_F(EventMessageTest, AMessageThatCarriesNoObjectFreesNothing) {
    const std::array<uint8_t, 4> payload{1, 2, 3, 4};
    EventMessage message = EventMessage::create_itc_message(ThreadID(1), payload.data(), static_cast<int>(payload.size()));
    message.free_carried_object();
    EXPECT_EQ(message.payload(), payload.data());
}

// The object of a delivered message belongs to the receiver once it takes it, and the message does nothing more with it.
TEST_F(EventMessageTest, ACarriedObjectTakenByItsReceiverIsFreedByTheReceiver) {
    CountedCarriedObject::destroyed = 0;
    {
        const EventMessage message = message_carrying_a_counted_object(ThreadID(1));
        const std::unique_ptr<CountedCarriedObject> taken = take_carried<CountedCarriedObject>(message);
        ASSERT_NE(taken, nullptr) << "the receiver could not take the object";
        EXPECT_EQ(CountedCarriedObject::destroyed, 0);
    }
    EXPECT_EQ(CountedCarriedObject::destroyed, 1) << "the receiver's pointer should destroy the object, once, and the message never";
}

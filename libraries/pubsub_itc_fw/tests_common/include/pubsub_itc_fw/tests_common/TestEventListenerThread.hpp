#pragma once

// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <pubsub_itc_fw/ApplicationThread.hpp>
#include <pubsub_itc_fw/ApplicationThreadConfiguration.hpp>
#include <pubsub_itc_fw/BumpAllocator.hpp>
#include <pubsub_itc_fw/ConnectionID.hpp>
#include <pubsub_itc_fw/EventMessage.hpp>
#include <pubsub_itc_fw/QuillLogger.hpp>
#include <pubsub_itc_fw/Reactor.hpp>
#include <pubsub_itc_fw/ThreadID.hpp>
#include <pubsub_itc_fw/tests_common/TestConfigurations.hpp>

#include <test_events.hpp>

namespace pubsub_itc_fw::tests_common {

/// One test event as it arrived, with the component and instance that sent it, as the sender's TestEventsHello named them.
struct ReceivedTestEvent {
    std::string component;
    int64_t instance{0};
    int16_t pdu_id{0};
    std::vector<uint8_t> payload;
};

/**
 * @brief The test's end of the connection a component's TestEventChannel makes, for a test written in C++.
 *
 * A component sends its test events to the service named TestEventChannel::service_name (docs/availability/test_events.md). A test
 * runs this thread in a reactor of its own, with an inbound listener, and registers that listener's port under the service's name in
 * each component's ServiceRegistry. The thread keeps every event that arrives, in the order it arrived, with the component and
 * instance that sent it, so that a test decides what happened from the events the components sent, not from the wording of their
 * Quill logs.
 *
 * **Threading.** The reactor's thread writes each event into a slot reserved when the listener is made, and only then counts it, with
 * release ordering. The test's thread reads the count with acquire ordering and reads only the slots counted, which are never written
 * again. So no lock is needed. Events beyond the slots reserved are not kept, and overflowed() says so.
 */
class TestEventListenerThread : public ApplicationThread {
  public:
    /// How many events are kept. A test of a component sends a few hundred at most: none is sent for each order.
    static constexpr size_t capacity = 10'000;

    TestEventListenerThread(ConstructorToken token, QuillLogger& logger, Reactor& reactor)
        : ApplicationThread(token, logger, reactor, "TestEventListener", ThreadID{2}, make_queue_config(), make_allocator_config("TestEventListenerPool"),
                            ApplicationThreadConfiguration{}) {
        events_.resize(capacity);
    }

    /// How many events have arrived and are kept.
    [[nodiscard]] size_t count() const {
        return count_.load(std::memory_order_acquire);
    }

    /// Whether an event arrived after every slot was used, and was not kept.
    [[nodiscard]] bool overflowed() const {
        return overflowed_.load(std::memory_order_acquire);
    }

    /// The event that arrived @p index-th, counting from 0. @p index must be less than count().
    [[nodiscard]] const ReceivedTestEvent& at(size_t index) const {
        return events_.at(index);
    }

    /**
     * @brief Every event of type @p Message that has arrived from @p component's instance @p instance, decoded, in the order they
     *        arrived. An instance of 0 means any instance.
     *
     * @tparam Message The message's type, as its DSL file's generated code gives it; @tparam View is its view, which decode() fills.
     *         The view's strings point into the event kept here, which lasts as long as the listener. The recorder's and the library's
     *         events hold no lists, so decoding needs no scratch space.
     */
    template <typename Message, typename View> [[nodiscard]] std::vector<View> events(std::string_view component, int64_t instance = 0) const {
        std::vector<View> found;
        const size_t arrived = count();
        for (size_t index = 0; index < arrived; ++index) {
            const ReceivedTestEvent& event = events_[index];
            if (event.pdu_id != Message::message_pdu_id || event.component != component || (instance != 0 && event.instance != instance)) {
                continue;
            }
            View view{};
            BumpAllocator arena(nullptr, 0);
            size_t consumed = 0;
            size_t arena_needed = 0;
            if (decode(view, event.payload.data(), event.payload.size(), consumed, arena, arena_needed)) {
                found.push_back(view);
            }
        }
        return found;
    }

  protected:
    void on_framework_pdu_message(const EventMessage& message) override {
        const ConnectionID& connection = message.connection_id();
        const auto* bytes = message.payload();
        const auto size = static_cast<size_t>(message.payload_size());
        if (message.pdu_id() == TestEventsHello::message_pdu_id) {
            note_sender(connection, bytes, size);
        } else {
            keep(connection, message.pdu_id(), bytes, size);
        }
        release_pdu_payload(message);
    }

    void on_itc_message([[maybe_unused]] const EventMessage& message) override {}

  private:
    struct Sender {
        ConnectionID connection;
        std::string component;
        int64_t instance{0};
    };

    void note_sender(const ConnectionID& connection, const uint8_t* bytes, size_t size) {
        TestEventsHelloView hello{};
        BumpAllocator arena(nullptr, 0);
        size_t consumed = 0;
        size_t arena_needed = 0;
        if (decode(hello, bytes, size, consumed, arena, arena_needed)) {
            senders_.push_back(Sender{connection, std::string(hello.component), hello.instance});
        }
    }

    void keep(const ConnectionID& connection, int16_t pdu_id, const uint8_t* bytes, size_t size) {
        const size_t index = count_.load(std::memory_order_relaxed);
        if (index == capacity) {
            overflowed_.store(true, std::memory_order_release);
            return;
        }
        ReceivedTestEvent& event = events_[index];
        // The newest hello on a connection names its sender: the framework may give a later connection the number of one that closed.
        for (auto sender = senders_.rbegin(); sender != senders_.rend(); ++sender) {
            if (sender->connection == connection) {
                event.component = sender->component;
                event.instance = sender->instance;
                break;
            }
        }
        event.pdu_id = pdu_id;
        event.payload.assign(bytes, bytes + size);
        count_.store(index + 1, std::memory_order_release);
    }

    // Written only by the reactor's thread. Each slot is written once, before it is counted.
    std::vector<ReceivedTestEvent> events_;
    std::atomic<size_t> count_{0};
    std::atomic<bool> overflowed_{false};
    // Which component and instance each connection speaks for. Used only by the reactor's thread.
    std::vector<Sender> senders_;
};

} // namespaces

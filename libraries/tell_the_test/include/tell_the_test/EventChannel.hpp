#pragma once

// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <utility>

#include <unistd.h>

#include <tell_the_test/Messages.hpp>

namespace tell_the_test {

/// How an EventChannel sends a message. Implemented by whatever owns the connection to the test.
class EventSenderInterface {
  public:
    virtual ~EventSenderInterface() = default;

    /// Send the @p size bytes at @p bytes, a message of kind @p message_id, to the test.
    virtual void send_to_test(int16_t message_id, const uint8_t* bytes, size_t size) = 0;
};

/**
 * @brief What a program says to the test that started it, whatever carries the bytes.
 *
 * When the connection to the test is made, the channel says who is speaking. After that it sends each event the program
 * reports, and answers the test's question "have you told me everything?".
 *
 * The answer means something because of two facts. A connection delivers its messages in order, and the program answers
 * only once it has dealt with everything that came before the question. So when the test has the answer, it has every
 * event the program sent before it. A test can then say that something did not happen, without waiting to see.
 *
 * With no connection an event costs one test of a flag, so the calls can stay in the program when no test is running.
 *
 * A program that has its own way of sending and receiving implements EventSenderInterface and uses this class. One that
 * has none uses SocketEventChannel.
 *
 * **Threading.** One thread, the one that owns the connection, calls every function here.
 */
class EventChannel {
  public:
    ~EventChannel() = default;

    /**
     * @param[in] sender    How messages are sent. It must last as long as the channel.
     * @param[in] component The name the test knows the program by.
     * @param[in] instance  Which of several copies of the program it is.
     * @param[in] thread    The name of the thread that owns the channel.
     */
    EventChannel(EventSenderInterface& sender, std::string component, int64_t instance, std::string thread)
        : sender_(sender), component_(std::move(component)), instance_(instance), thread_(std::move(thread)) {}

    EventChannel(const EventChannel&) = delete;
    EventChannel& operator=(const EventChannel&) = delete;

    /// The connection to the test has been made: says who is speaking.
    void connected() {
        connected_ = true;
        std::array<uint8_t, 512> buffer{};
        FieldWriter writer(buffer.data(), buffer.size());
        write_hello(writer, Hello{component_, instance_, thread_, static_cast<int64_t>(getpid())});
        // With names too long for the buffer nothing is sent, and the test fails for want of an introduction.
        if (writer.fits()) {
            sender_.send_to_test(message_ids::hello, buffer.data(), writer.size());
        }
    }

    /// The connection to the test has gone: nothing more is sent.
    void disconnected() {
        connected_ = false;
    }

    /// Whether there is a connection to the test.
    [[nodiscard]] bool is_connected() const {
        return connected_;
    }

    /// Sends the event of kind @p message_id whose fields are the @p size bytes at @p bytes, if there is a connection.
    void send(int16_t message_id, const uint8_t* bytes, size_t size) {
        if (connected_) {
            sender_.send_to_test(message_id, bytes, size);
        }
    }

    /**
     * @brief Answers a message that came from the test, once everything before it has been dealt with.
     *
     * A question that is malformed gets no answer, and the test fails for want of one. No other message comes from a test.
     */
    void received(int16_t message_id, const uint8_t* bytes, size_t size) {
        if (!connected_ || message_id != message_ids::checkpoint_request) {
            return;
        }
        const std::optional<int64_t> number = FieldReader(bytes, size).read_integer();
        if (!number.has_value()) {
            return;
        }
        std::array<uint8_t, sizeof(int64_t)> buffer{};
        FieldWriter writer(buffer.data(), buffer.size());
        writer.write_integer(*number);
        sender_.send_to_test(message_ids::checkpoint_reached, buffer.data(), writer.size());
    }

  private:
    EventSenderInterface& sender_;
    std::string component_;
    int64_t instance_;
    std::string thread_;
    bool connected_{false};
};

} // namespaces

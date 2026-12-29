#pragma once

// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <array>
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

#include <tell_the_test/EventChannel.hpp>
#include <tell_the_test/Messages.hpp>

namespace tell_the_test {

/**
 * @brief An EventChannel with an ordinary TCP connection of its own, for a program with no messaging of its own.
 *
 * The program makes one, tells it to connect if it was started by a test, and calls answer_questions() each time round
 * its main loop, after it has dealt with whatever arrived. That is what makes the answer to "have you told me everything?"
 * true.
 *
 * The program never waits for the test. If the test stops reading and the connection fills up, or the test goes away, the
 * connection is closed and the program carries on without it. The test then sees a connection that closed while its
 * program ran on, and fails.
 *
 * **Threading.** One thread calls every function here.
 */
class SocketEventChannel : public EventSenderInterface {
  public:
    ~SocketEventChannel() override;

    /// The parameters are those of EventChannel.
    SocketEventChannel(std::string component, int64_t instance, std::string thread);

    SocketEventChannel(const SocketEventChannel&) = delete;
    SocketEventChannel& operator=(const SocketEventChannel&) = delete;

    /**
     * @brief Connects to the test listening on @p port of @p host, a numeric IPv4 address, and says who is speaking.
     * @return Whether the connection was made.
     */
    bool connect_to_test(const std::string& host, uint16_t port);

    /// Whether there is a connection to the test.
    [[nodiscard]] bool is_connected() const {
        return channel_.is_connected();
    }

    /// The connection's file descriptor, to wait on with poll() beside the program's own, or -1 when there is none.
    [[nodiscard]] int file_descriptor() const {
        return socket_;
    }

    /// Reads whatever the test has sent, without waiting, and answers it. Call it when all earlier work is done.
    void answer_questions();

    /**
     * @brief Sends an event, if there is a connection to the test.
     *
     * @tparam Event The program's own type for the event, with a static `message_id` and a member function
     *         `void write_fields(tell_the_test::FieldWriter&) const` that writes its fields in the order the test's Python
     *         class for it lists them.
     */
    template <typename Event> void send(const Event& event) {
        if (!is_connected()) {
            return;
        }
        FieldWriter writer(event_buffer_.data(), event_buffer_.size());
        event.write_fields(writer);
        // An event too large for the buffer is not sent, and the test that waits for it fails.
        if (writer.fits()) {
            channel_.send(Event::message_id, event_buffer_.data(), writer.size());
        }
    }

    void send_to_test(int16_t message_id, const uint8_t* bytes, size_t size) override;

  private:
    void close_connection();

    EventChannel channel_;
    int socket_{-1};
    std::vector<uint8_t> received_;
    std::array<uint8_t, 1024> event_buffer_{};
};

} // namespaces

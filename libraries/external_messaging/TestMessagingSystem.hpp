#pragma once

// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

#include <external_messaging/PublishOutcome.hpp>
#include <external_messaging/StoredTestMessage.hpp>

namespace external_messaging {

class TestProducer;

/**
 * @brief Stands in for the external messaging system in tests. It keeps the messages it is given, and a test decides what it
 *        does with them and when (docs/pubsub/oar_external_stream.md, section 3.5).
 *
 * It outlives the producers that publish to it, as Kafka does, so a test can stop a program, start another and check what is
 * stored in the end. Every function can be called from any thread. It uses a mutex, and so is for tests only.
 */
class TestMessagingSystem {
  public:
    /// What is done with the messages that producers give.
    enum class Handling : uint8_t {
        StoreAndConfirm,        ///< Each is stored, and its producer told.
        StoreWithoutConfirming, ///< Each is stored, and its producer is told nothing until the handling changes.
        StoreNothing            ///< Each is kept waiting until the handling changes.
    };

    TestMessagingSystem() = default;
    TestMessagingSystem(const TestMessagingSystem&) = delete;
    TestMessagingSystem& operator=(const TestMessagingSystem&) = delete;

    /**
     * @param[in] handling What to do from now on, including with the messages that are waiting.
     */
    void set_handling(Handling handling);

    /**
     * @brief Makes the next message with this sequence number fail. It is not stored, nor is any its producer holds after it.
     *
     * @param[in] seq_no The sequence number.
     */
    void fail_message(int64_t seq_no);

    /**
     * @brief Makes the next call to publish be refused.
     *
     * @param[in] outcome Any outcome but Accepted.
     */
    void refuse_next_publish(PublishOutcome outcome);

    /// Cuts every producer off: nothing is stored, confirmed or answered until connect().
    void disconnect();
    void connect();

    /**
     * @brief Adds a message as if it had been stored before the test began.
     *
     * @param[in] message The message.
     */
    void add_stored(StoredTestMessage message);

    /// Every message that a producer gave and that was accepted, in order, whether or not it was stored.
    [[nodiscard]] std::vector<StoredTestMessage> given() const;

    /// Every message stored, in order.
    [[nodiscard]] std::vector<StoredTestMessage> stored() const;

    /// How many producers there are now, not counting programs that only read.
    [[nodiscard]] int producers() const;

    /// The most producers there have been at one time.
    [[nodiscard]] int most_producers_at_once() const;

    /**
     * @param[in] count   How many messages to wait for.
     * @param[in] timeout How long to wait.
     * @return Whether at least @p count messages had been stored in time.
     */
    [[nodiscard]] bool wait_until_stored(size_t count, std::chrono::milliseconds timeout) const;

  private:
    friend class TestProducer;

    mutable std::mutex mutex_;
    // Signalled whenever anything below changes, or what a producer holds does.
    mutable std::condition_variable changed_;
    Handling handling_{Handling::StoreAndConfirm};
    bool connected_{true};
    std::optional<int64_t> message_to_fail_;
    std::optional<PublishOutcome> refusal_;
    int producers_{0};
    int most_producers_at_once_{0};
    std::vector<StoredTestMessage> given_;
    std::vector<StoredTestMessage> stored_;
};

} // namespaces

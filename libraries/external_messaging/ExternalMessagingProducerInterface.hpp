#pragma once

// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <cstdint>
#include <string>
#include <tuple>

#include <external_messaging/DeclaredTopic.hpp>
#include <external_messaging/ExternalMessage.hpp>
#include <external_messaging/PublishOutcome.hpp>

namespace external_messaging {

/**
 * @brief Publishes messages to a messaging system outside the venue, whichever system that is.
 *
 * Every function is called on the thread that owns the producer, and none of them waits for the external messaging system.
 * What happens afterwards reaches that thread as a ProducerReport on its queue. Messages are stored in the order they were
 * given, and none is stored after one that failed (docs/pubsub/oar_external_stream.md, sections 3 and 13.5).
 *
 * It connects to nothing until start_producer() or only_read() is called. A program of which two instances run, and only one
 * may publish, calls only_read() in the other, which then learns whether it could publish if it had to (section 12).
 *
 * The owning thread destroys this object before it stops, after which no more reports are sent.
 */
class ExternalMessagingProducerInterface {
  public:
    virtual ~ExternalMessagingProducerInterface() = default;

    /**
     * @brief Gives the producer a message to store. Only after start_producer(), and not after only_read().
     *
     * @param[in] message The message. What it points to need last only for this call.
     * @return The outcome, and for any but Accepted what went wrong, for a person to read.
     */
    [[nodiscard]] virtual std::tuple<PublishOutcome, std::string> publish(const ExternalMessage& message) = 0;

    /**
     * @brief Asks what the last event stored on a topic is. The answer is a report of LastStoredEvent, NoEventStored or
     *        LastStoredEventUnknown.
     *
     * @param[in] topic The topic.
     */
    virtual void request_last_stored_event(DeclaredTopic topic) = 0;

    /**
     * @brief Starts a producer. If there was one already, or a connection that only reads, this replaces it: every message not
     *        yet confirmed is discarded, and so is any request not yet answered.
     *
     * Some of the messages discarded may have been stored already. Reports sent before this call may still be in the
     * owning thread's queue, so the thread ignores every report that does not have the number returned here.
     *
     * @return The number that the reports sent from now on carry.
     */
    [[nodiscard]] virtual int64_t start_producer() = 0;

    /**
     * @brief Closes the producer, if there is one, as start_producer() does, and keeps a connection that only reads, whose one
     *        use is that Connected and Disconnected go on being reported. Nothing can be published until start_producer().
     *
     * @param[in] topic The topic the program would publish to.
     * @return The number that the reports sent from now on carry.
     */
    [[nodiscard]] virtual int64_t only_read(DeclaredTopic topic) = 0;
};

} // namespaces

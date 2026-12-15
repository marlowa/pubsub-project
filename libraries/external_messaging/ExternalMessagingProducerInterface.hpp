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
 * The owning thread destroys the producer before it stops, after which no more reports are sent.
 */
class ExternalMessagingProducerInterface {
  public:
    virtual ~ExternalMessagingProducerInterface() = default;

    /**
     * @brief Gives the producer a message to store.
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
     * @brief Discards every message not yet confirmed, and any request not yet answered, and replaces the producer with a
     *        new one.
     *
     * Some of the messages discarded may have been stored already. Reports from the old producer may still be in the
     * owning thread's queue, so the thread ignores every report that does not have the number returned here.
     *
     * @return The number of the new producer.
     */
    [[nodiscard]] virtual int64_t start_again() = 0;

    /// The number of the present producer, which every report it sends carries. The first is 1.
    [[nodiscard]] virtual int64_t producer_number() const = 0;
};

} // namespaces

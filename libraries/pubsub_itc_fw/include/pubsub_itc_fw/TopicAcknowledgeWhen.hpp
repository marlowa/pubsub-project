#pragma once

// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <cstdint>

namespace pubsub_itc_fw {

/**
 * @brief When a subscriber to a topic tells the publisher that it has had a record.
 *
 * A subscriber whose work on a record is over when the record's callback returns acknowledges what has been delivered. One
 * whose work goes on afterwards, such as a program that waits for another system to confirm that it has stored what the record
 * became, acknowledges only what it says it has finished with.
 */
enum class TopicAcknowledgeWhen : uint8_t {
    Delivered, ///< Once the record has been delivered to the subscriber.
    Finished   ///< Once the subscriber has said that it has finished with the record, and every record before it.
};

} // namespaces

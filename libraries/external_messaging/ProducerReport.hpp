#pragma once

// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <cstdint>
#include <string>

namespace external_messaging {

/**
 * @brief What a producer tells the thread that publishes through it. It arrives on that thread's queue, as an inter-thread
 *        message (ProducerReportSender).
 */
struct ProducerReport {
    /// Identifies an inter-thread message as carrying a ProducerReport (pubsub_itc_fw::take_carried()).
    static constexpr uint32_t marker = 0x584D'5052;

    enum class Kind : uint8_t {
        ConfirmedThrough,       ///< The message named, and every one given to the producer before it, is stored.
        Failed,                 ///< The message named will not be stored, and nor will any given after it.
        LastStoredEvent,        ///< The answer to a request: the event named is the last on the topic.
        NoEventStored,          ///< The answer to a request: the topic holds no event.
        LastStoredEventUnknown, ///< The answer to a request: the external messaging system could not say. Ask again.
        Connected,              ///< The external messaging system can be reached, for the first time or again.
        Disconnected            ///< The external messaging system cannot be reached.
    };

    uint32_t identity{marker};
    Kind kind{Kind::ConfirmedThrough};
    /// The number returned by the call to start_producer() or only_read() that the report belongs to. A report that does not
    /// belong to the latest of those calls must be ignored.
    int64_t producer_number{0};
    /// ConfirmedThrough, Failed and LastStoredEvent: the message the report is about.
    int32_t trading_day{0};
    int64_t seq_no{0};
    /// ConfirmedThrough: how many messages this producer has had confirmed, in the order they were given to it.
    int64_t messages_confirmed{0};
    /// Failed, LastStoredEventUnknown and Disconnected: what went wrong, for a person to read.
    std::string reason;
};

} // namespaces

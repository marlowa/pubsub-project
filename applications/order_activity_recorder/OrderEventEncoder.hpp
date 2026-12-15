#pragma once

// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <cstdint>
#include <string>
#include <vector>

#include <pubsub_itc_fw/QuillLogger.hpp>

#include <fix_orders.hpp>
#include <order_events.hpp>
#include <topics.hpp>

#include "EncodedRecord.hpp"

namespace order_activity_recorder {

/**
 * @brief Makes the event that is published for an execution report (docs/pubsub/oar_external_stream.md, sections 4.4 and 4.5).
 *
 * Everything in an event comes from the record, the trading day and the producer's identity, so the same record always gives the
 * same bytes.
 */
class OrderEventEncoder {
  public:
    /**
     * @param[in] logger            Where a record that should not have been written is reported. It must outlive this object.
     * @param[in] producer_identity The identity every event carries.
     */
    OrderEventEncoder(pubsub_itc_fw::QuillLogger& logger, std::string producer_identity);

    /**
     * @param[in]  record      A record of the execution_reports topic.
     * @param[in]  trading_day The venue's trading day, as the number yyyymmdd.
     * @param[out] encoded     What the record gave. Its storage is used again, so that one object can be passed every time.
     */
    void encode(const pubsub_itc_fw::TopicRecordView& record, int32_t trading_day, EncodedRecord& encoded);

    /// The event's enum entry for a value of the venue's, or Unknown for a value it has no entry for.
    [[nodiscard]] static order_events::Side side_from(pubsub_itc_fw_app::Side side);
    [[nodiscard]] static order_events::OrderType order_type_from(pubsub_itc_fw_app::OrdType order_type);
    [[nodiscard]] static order_events::TimeInForce time_in_force_from(pubsub_itc_fw_app::TimeInForce time_in_force);

  private:
    pubsub_itc_fw::QuillLogger& logger_;
    const std::string producer_identity_;
    // Scratch space for decoding a report. It grows to what the largest report seen has needed.
    std::vector<uint8_t> arena_;
};

} // namespaces

#pragma once

// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <pubsub_itc_fw/BumpAllocator.hpp>
#include <pubsub_itc_fw/WalEntryContents.hpp>
#include <pubsub_itc_fw/WalFollowing.hpp>

#include <fix_orders.hpp>
#include <replication_messages.hpp>
#include <venue_messages.hpp>

namespace sequencer {

/**
 * @brief Says whether a WAL record is the new order with the ClOrdID @p cl_ord_id.
 *
 * @param[in] entry     The record's contents, as read from the WAL.
 * @param[in] cl_ord_id The ClOrdID looked for.
 * @param[in] arena     Scratch space for decoding.
 */
[[nodiscard]] inline bool is_new_order_named(const pubsub_itc_fw::WalEntryContents& entry, std::string_view cl_ord_id, std::vector<uint8_t>& arena) {
    if (entry.pdu_id != pubsub_itc_fw_app::WalRecord::message_pdu_id) {
        return false;
    }
    pubsub_itc_fw::BumpAllocator allocator(arena.data(), arena.size());
    size_t arena_bytes_needed = 0;
    size_t bytes_consumed = 0;
    pubsub_itc_fw_app::WalRecordView envelope{};
    if (!pubsub_itc_fw_app::decode(envelope, entry.bytes, entry.size, bytes_consumed, allocator, arena_bytes_needed) ||
        envelope.pdu_id != static_cast<int16_t>(pubsub_itc_fw_app::PduId::PduIdTag::NewOrderSingle)) {
        return false;
    }
    pubsub_itc_fw_app::NewOrderSingleView order{};
    return pubsub_itc_fw_app::decode(order, envelope.payload.data, envelope.payload.size, bytes_consumed, allocator, arena_bytes_needed) &&
           order.cl_ord_id == cl_ord_id;
}

/**
 * @brief For a test: wraps the converters of a WalReadingThread so that one new order is lost on its way to a matching engine.
 *
 * The first time any of the converters converts the new order named, the message is sent under a message id no matching engine
 * takes a record from, so that the engine drops it. The reading thread still counts it among the records it sent, as it counts a
 * record that is truly lost on the way. Every later time the record is sent as it should be. Used only when the configuration has
 * `[test_events] withhold_from_catch_up_cl_ord_id`, which only a test writes, so a deployed sequencer's converters are never
 * wrapped (requirement R-0101; ha_test.py, scenario 189).
 */
class WithholdFromCatchUp {
  public:
    explicit WithholdFromCatchUp(std::string cl_ord_id) : cl_ord_id_(std::move(cl_ord_id)) {}

    /// The converter @p converter, wrapped. Every converter wrapped by one object shares the one loss.
    [[nodiscard]] pubsub_itc_fw::WalRecordConverter wrap(pubsub_itc_fw::WalRecordConverter converter) const {
        auto state = state_;
        return [state, cl_ord_id = cl_ord_id_, converter = std::move(converter)](int64_t seq_no, const pubsub_itc_fw::WalEntryContents& entry,
                                                                                 std::vector<uint8_t>& out) {
            pubsub_itc_fw::ConvertedRecord converted = converter(seq_no, entry, out);
            if (!state->withheld && converted.outcome == pubsub_itc_fw::ConvertedRecord::Outcome::Send && is_new_order_named(entry, cl_ord_id, state->arena)) {
                state->withheld = true;
                converted.pdu_id = pubsub_itc_fw::ReplicatedRecord::message_pdu_id;
            }
            return converted;
        };
    }

  private:
    /// Used only by the reading thread, which is the only one that runs the converters.
    struct State {
        bool withheld{false};
        std::vector<uint8_t> arena = std::vector<uint8_t>(64 * 1024);
    };

    std::string cl_ord_id_;
    std::shared_ptr<State> state_ = std::make_shared<State>();
};

} // namespaces

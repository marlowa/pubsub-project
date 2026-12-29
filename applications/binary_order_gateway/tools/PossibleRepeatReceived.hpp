#pragma once

// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <array>
#include <cstddef>
#include <cstdint>
#include <vector>

#include <pubsub_itc_fw/BumpAllocator.hpp>

#include <binary_session.hpp>

namespace binary_order_gateway {

/**
 * @brief Takes the report out of a PossibleRepeat message, in which the gateway sends a report the member may have been sent
 *        before.
 *
 * After it returns true, @p pdu_id and @p payload are those of the report inside, so that a client can go on to read it as it
 * reads any other. Any other message, and a PossibleRepeat that cannot be decoded, is left as it is.
 *
 * @param[in,out] pdu_id  The type of the message received; that of the report inside on return.
 * @param[in,out] payload The message received; the report inside on return.
 * @return Whether the message was a PossibleRepeat, so that the report may be one the member already has.
 */
[[nodiscard]] inline bool take_out_of_possible_repeat(int16_t& pdu_id, std::vector<uint8_t>& payload) {
    if (pdu_id != pubsub_itc_fw_app::PossibleRepeat::message_pdu_id) {
        return false;
    }
    std::array<uint8_t, 256> arena_buffer{};
    pubsub_itc_fw::BumpAllocator arena(arena_buffer.data(), arena_buffer.size());
    size_t bytes_consumed = 0;
    size_t arena_bytes_needed = 0;
    pubsub_itc_fw_app::PossibleRepeatView repeat{};
    if (!pubsub_itc_fw_app::decode(repeat, payload.data(), payload.size(), bytes_consumed, arena, arena_bytes_needed)) {
        return false;
    }
    pdu_id = static_cast<int16_t>(repeat.report_pdu_id);
    // The report's bytes are part of the payload, so they are copied before the payload is replaced.
    const std::vector<uint8_t> report(repeat.report.data, repeat.report.data + repeat.report.size);
    payload = report;
    return true;
}

} // namespaces

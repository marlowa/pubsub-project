#pragma once

// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <cstddef>
#include <cstdint>
#include <string_view>

#include <fix_orders.hpp>
#include <leader_follower.hpp>

#include "FixOrderLimits.hpp"

namespace matching_engine {

/*
 * A member's command reaches the matching engine as a WAL record: an envelope, which the gateway and the sequencer
 * write, holding the order or cancel as the member sent it. The gateways refuse an order that is too large for the
 * venue to carry (fix_common::OrderFieldLimits.hpp), so a command the engine cannot decode means a gateway or a
 * sequencer is at fault, or the record has been damaged. The engine still answers it, with a refusal, so that the
 * member is told and both engines go on applying the commands after it (docs/bug_list.md, BUG-0326).
 *
 * The refusal carries only what the engine can trust. The ClOrdID and OrigClOrdID come from the envelope, which the
 * gateway fills in separately from the order. The Symbol, Side and OrderQty come from the order itself only when the
 * decoder failed for lack of space to hold the order's repeating groups: the decoder reads every other field of an
 * order before its groups, so those fields were read in full. In any other case the order's bytes cannot be trusted,
 * and the refusal says Symbol "[N/A]", which is FIX's convention for a symbol that does not apply, and Side
 * Undisclosed, because a FIX report must carry a Side.
 */

/**
 * @brief What the matching engine can trust of a member's command whose WAL record it could not decode, for the
 * refusal that answers the command.
 */
struct UnreadableCommand {
    /// Which of a member's commands it is.
    enum class Kind : uint8_t { new_order, cancel };

    /// Why it could not be decoded.
    enum class Cause : uint8_t {
        too_many_group_entries, ///< its repeating groups need more space than the engine decodes them into
        damaged                 ///< its bytes do not make a command of its kind
    };

    Kind kind{Kind::new_order};
    Cause cause{Cause::damaged};
    std::string_view cl_ord_id{};      ///< empty when the envelope carries none, or one longer than the venue holds
    std::string_view orig_cl_ord_id{}; ///< for a cancel; empty as for cl_ord_id
    std::string_view symbol{"[N/A]"};
    pubsub_itc_fw_app::Side side{pubsub_itc_fw_app::Side::Undisclosed};
    std::string_view order_qty{}; ///< empty when not known
};

/**
 * @brief Says why a command could not be decoded, from the space the decoder needed for its repeating groups and the
 * space it had.
 *
 * @param[in] arena_bytes_needed    What the decoder reported it needed to hold the command's repeating groups.
 * @param[in] arena_bytes_available The space it had, measured before the decode began.
 * @return too_many_group_entries if it needed more than it had, and damaged otherwise.
 */
[[nodiscard]] inline UnreadableCommand::Cause cause_of_failure(size_t arena_bytes_needed, size_t arena_bytes_available) {
    return arena_bytes_needed > arena_bytes_available ? UnreadableCommand::Cause::too_many_group_entries : UnreadableCommand::Cause::damaged;
}

namespace unreadable_command_detail {

// The identifier, or nothing when it is longer than the venue holds, so that a refusal can never carry more than the
// gateways allow into the venue.
inline std::string_view identifier_within_limit(bool present, std::string_view identifier) {
    return present && identifier.size() <= fix_order_limits::max_cl_ord_id_length ? identifier : std::string_view{};
}

} // namespaces

/**
 * @brief Describes a new order the engine could not decode.
 *
 * @param[in] envelope       The order's WAL record, which decoded.
 * @param[in] partly_decoded The order as far as the decoder filled it in.
 * @param[in] cause          Why it could not be decoded.
 * @return What the refusal may carry.
 */
[[nodiscard]] inline UnreadableCommand unreadable_new_order(const pubsub_itc_fw_app::WalRecordView& envelope,
                                                            const pubsub_itc_fw_app::NewOrderSingleView& partly_decoded, UnreadableCommand::Cause cause) {
    UnreadableCommand command{};
    command.kind = UnreadableCommand::Kind::new_order;
    command.cause = cause;
    command.cl_ord_id = unreadable_command_detail::identifier_within_limit(envelope.has_cl_ord_id, envelope.cl_ord_id);
    if (cause != UnreadableCommand::Cause::too_many_group_entries) {
        return command;
    }
    if (!partly_decoded.symbol.empty() && partly_decoded.symbol.size() <= fix_order_limits::max_symbol_length) {
        command.symbol = partly_decoded.symbol;
    }
    if (pubsub_itc_fw_app::validate(partly_decoded.side)) {
        command.side = partly_decoded.side;
    }
    if (partly_decoded.order_qty.size() <= fix_order_limits::max_order_qty_length) {
        command.order_qty = partly_decoded.order_qty;
    }
    return command;
}

/**
 * @brief Describes a request to cancel that the engine could not decode. A cancel has no repeating groups, so it fails
 * to decode only when it is damaged, and nothing is taken from its own bytes.
 *
 * @param[in] envelope The request's WAL record, which decoded.
 * @return What the refusal may carry.
 */
[[nodiscard]] inline UnreadableCommand unreadable_cancel(const pubsub_itc_fw_app::WalRecordView& envelope) {
    UnreadableCommand command{};
    command.kind = UnreadableCommand::Kind::cancel;
    command.cause = UnreadableCommand::Cause::damaged;
    command.cl_ord_id = unreadable_command_detail::identifier_within_limit(envelope.has_cl_ord_id, envelope.cl_ord_id);
    command.orig_cl_ord_id = unreadable_command_detail::identifier_within_limit(envelope.has_orig_cl_ord_id, envelope.orig_cl_ord_id);
    return command;
}

} // namespaces

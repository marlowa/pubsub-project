#pragma once

// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <cstdint>
#include <string_view>

#include <fix_orders.hpp>
#include <leader_follower.hpp>

#include "RequestRefusal.hpp"

namespace fix_common {

/**
 * @brief Whether a gateway must refuse a member's command instead of sending it to the sequencers, and why.
 *
 * Both gateways keep a copy of every command they send until it is answered (`pubsub_itc_fw::UnansweredCommands`). Keeping the
 * copy can fail in two ways, and each is answered to the member with a rejection rather than by sending the command.
 */
enum class GatewayRefusal : uint8_t {
    /// The command was sent, or the caller has nothing to refuse.
    None,
    /// The store of unanswered commands is full: so many commands wait for an answer that the venue is not answering
    /// them. The member is told the venue is busy.
    StoreFull,
    /// A command with the same comp id and ClOrdID is already waiting for its answer. Sending this one would make the
    /// two indistinguishable when their answers arrive, because a gateway matches an answer to its copy by comp id and
    /// ClOrdID (docs/availability/one_check_against_sequencing_twice.md, section 4.3).
    IdentifierHeldUnanswered
};

/// The text both gateways give a member whose command reuses a ClOrdID, whether the gateway or the sequencer refused it.
inline constexpr std::string_view identifier_already_used_text = "ClOrdID already used today";

/// The text both gateways give a member whose command the sequencer refused because the trading day has not started.
inline constexpr std::string_view trading_day_not_started_text = "the trading day has not started";

/// The text both gateways give a member whose command the sequencer refused because the venue is in the start of day,
/// and has not yet entered pre-open.
inline constexpr std::string_view market_not_open_text = "the market is not open";

/// The text both gateways give a member whose command the sequencer refused because the venue has closed for the day.
inline constexpr std::string_view market_closed_text = "the market is closed";

/// The text both gateways give a member whose command the sequencer refused because the venue is in the end of day.
inline constexpr std::string_view trading_day_ended_text = "the trading day has ended";

/// The text both gateways give a member whose command the sequencer refused because its record of command identifiers is
/// full (docs/availability/the_record_of_commands_never_stops_trading.md, section 7).
inline constexpr std::string_view command_record_full_text = "the venue can take no more commands today";

/// The text both gateways give a member whose new order the sequencer refused because the member's firm has placed its
/// share of new orders today (docs/availability/the_record_of_commands_never_stops_trading.md, section 5).
inline constexpr std::string_view firm_share_reached_text = "the firm's limit on new orders for the day is reached";

/// The text both gateways give a member whose cancel the sequencer refused because a cancel for the same order was
/// already received (docs/availability/the_record_of_commands_never_stops_trading.md, section 3.2).
inline constexpr std::string_view cancel_already_received_text = "a cancel for this order was already received";

/**
 * @brief How both gateways answer a member whose command the leading sequencer refused (CommandRefused): the text, the
 *        reason on a rejected new order, and the reason on a refused cancel.
 */
struct SequencerRefusalAnswer {
    std::string_view text;
    pubsub_itc_fw_app::OrdRejReason order_reason;
    RefusalReason cancel_reason;
};

/// The answer to give for a refusal with @p reason, so that the two gateways give the same one.
inline SequencerRefusalAnswer answer_to_sequencer_refusal(pubsub_itc_fw_app::CommandRefusedReason reason) {
    switch (reason) {
        case pubsub_itc_fw_app::CommandRefusedReason::TradingDayNotStarted:
            return SequencerRefusalAnswer{trading_day_not_started_text, pubsub_itc_fw_app::OrdRejReason::ExchangeClosed, RefusalReason::VenueUnavailable};
        case pubsub_itc_fw_app::CommandRefusedReason::MarketNotOpen:
            return SequencerRefusalAnswer{market_not_open_text, pubsub_itc_fw_app::OrdRejReason::ExchangeClosed, RefusalReason::VenueUnavailable};
        case pubsub_itc_fw_app::CommandRefusedReason::MarketClosed:
            return SequencerRefusalAnswer{market_closed_text, pubsub_itc_fw_app::OrdRejReason::ExchangeClosed, RefusalReason::VenueUnavailable};
        case pubsub_itc_fw_app::CommandRefusedReason::TradingDayEnded:
            return SequencerRefusalAnswer{trading_day_ended_text, pubsub_itc_fw_app::OrdRejReason::ExchangeClosed, RefusalReason::VenueUnavailable};
        case pubsub_itc_fw_app::CommandRefusedReason::CancelAlreadyReceived:
            // Only ever a cancel's refusal. Answered as every refusal by the sequencer is, with the reason in the text: the
            // sequencer does not hold the order's status, which an OrderCancelReject would have to state
            // (docs/venue/gateway_refusals.md).
            return SequencerRefusalAnswer{cancel_already_received_text, pubsub_itc_fw_app::OrdRejReason::Other, RefusalReason::Other};
        case pubsub_itc_fw_app::CommandRefusedReason::CommandRecordFull:
            return SequencerRefusalAnswer{command_record_full_text, pubsub_itc_fw_app::OrdRejReason::Other, RefusalReason::VenueUnavailable};
        case pubsub_itc_fw_app::CommandRefusedReason::FirmShareReached:
            // Only ever a new order's refusal: a firm at its share may still cancel.
            return SequencerRefusalAnswer{firm_share_reached_text, pubsub_itc_fw_app::OrdRejReason::OrderExceedsLimit, RefusalReason::Other};
        case pubsub_itc_fw_app::CommandRefusedReason::IdentifierAlreadyUsed:
            break;
    }
    return SequencerRefusalAnswer{identifier_already_used_text, pubsub_itc_fw_app::OrdRejReason::DuplicateOrder, RefusalReason::Other};
}

} // namespaces

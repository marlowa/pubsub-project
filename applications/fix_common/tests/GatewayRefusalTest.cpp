// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <gtest/gtest.h>

#include <fix_orders.hpp>
#include <leader_follower.hpp>

#include "GatewayRefusal.hpp"
#include "RequestRefusal.hpp"

using fix_common::RefusalReason;
using Reason = pubsub_itc_fw_app::CommandRefusedReason;

// docs/availability/the_record_of_commands_never_stops_trading.md, section 3.2: a second cancel for one order is refused
// by the sequencer and answered as every refusal by the sequencer is, with the reason in the text, because the
// sequencer does not hold the order's status that an OrderCancelReject would have to state (docs/venue/gateway_refusals.md).
TEST(GatewayRefusalTest, ACancelRefusedAsASecondCancelIsAnsweredWithItsOwnText) {
    const fix_common::SequencerRefusalAnswer answer = fix_common::answer_to_sequencer_refusal(Reason::CancelAlreadyReceived);
    EXPECT_EQ(answer.text, fix_common::cancel_already_received_text);
    EXPECT_EQ(answer.cancel_reason, RefusalReason::Other);
}

// docs/availability/the_record_of_commands_never_stops_trading.md, section 7: a command a full record cannot settle is
// refused, and the member is told the venue can take no more today.
TEST(GatewayRefusalTest, ACommandRefusedBecauseTheRecordIsFullIsAnsweredWithItsOwnText) {
    const fix_common::SequencerRefusalAnswer answer = fix_common::answer_to_sequencer_refusal(Reason::CommandRecordFull);
    EXPECT_EQ(answer.text, fix_common::command_record_full_text);
    EXPECT_EQ(answer.cancel_reason, RefusalReason::VenueUnavailable);
}

// docs/availability/the_record_of_commands_never_stops_trading.md, section 5: a new order from a firm at its share is
// rejected as exceeding a limit, with the reason in the text.
TEST(GatewayRefusalTest, ANewOrderRefusedBecauseItsFirmIsAtItsShareIsRejectedAsExceedingALimit) {
    const fix_common::SequencerRefusalAnswer answer = fix_common::answer_to_sequencer_refusal(Reason::FirmShareReached);
    EXPECT_EQ(answer.text, fix_common::firm_share_reached_text);
    EXPECT_EQ(answer.order_reason, pubsub_itc_fw_app::OrdRejReason::OrderExceedsLimit);
}

TEST(GatewayRefusalTest, EachReasonTheSequencerGivesHasAnAnswerOfItsOwn) {
    EXPECT_EQ(fix_common::answer_to_sequencer_refusal(Reason::IdentifierAlreadyUsed).text, fix_common::identifier_already_used_text);
    EXPECT_EQ(fix_common::answer_to_sequencer_refusal(Reason::TradingDayNotStarted).text, fix_common::trading_day_not_started_text);
    EXPECT_EQ(fix_common::answer_to_sequencer_refusal(Reason::MarketNotOpen).text, fix_common::market_not_open_text);
    EXPECT_EQ(fix_common::answer_to_sequencer_refusal(Reason::MarketClosed).text, fix_common::market_closed_text);
    EXPECT_EQ(fix_common::answer_to_sequencer_refusal(Reason::TradingDayEnded).text, fix_common::trading_day_ended_text);
    EXPECT_NE(fix_common::cancel_already_received_text, fix_common::identifier_already_used_text);
}

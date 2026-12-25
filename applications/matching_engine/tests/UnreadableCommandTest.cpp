// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

/**
 * @file UnreadableCommandTest.cpp
 * @brief Unit tests for what the matching engine takes from a command it could not decode (UnreadableCommand.hpp).
 *
 * The refusal of such a command carries an order's Symbol, Side and OrderQty only when the decoder failed for lack of
 * space for the order's repeating groups. That rests on the generated decoder reading every other field of an order
 * before its groups, and going on reading when its space runs out, which the first test checks with the real encoder
 * and decoder.
 */

#include <UnreadableCommand.hpp>

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include <gtest/gtest.h>

#include <fix_orders.hpp>
#include <leader_follower.hpp>
#include <pubsub_itc_fw/BumpAllocator.hpp>

#include <FixOrderLimits.hpp>

namespace matching_engine::tests {

namespace {

pubsub_itc_fw_app::WalRecordView envelope_naming(std::string_view cl_ord_id, std::string_view orig_cl_ord_id) {
    pubsub_itc_fw_app::WalRecordView envelope{};
    envelope.has_cl_ord_id = !cl_ord_id.empty();
    envelope.cl_ord_id = cl_ord_id;
    envelope.has_orig_cl_ord_id = !orig_cl_ord_id.empty();
    envelope.orig_cl_ord_id = orig_cl_ord_id;
    return envelope;
}

pubsub_itc_fw_app::NewOrderSingleView partly_decoded_order() {
    pubsub_itc_fw_app::NewOrderSingleView view{};
    view.cl_ord_id = "ORD-1";
    view.side = pubsub_itc_fw_app::Side::Sell;
    view.symbol = "VOD.L";
    view.order_qty = "250";
    return view;
}

TEST(UnreadableCommandTest, TheDecoderFillsInAnOrdersOtherFieldsWhenItsGroupsDoNotFit) {
    const size_t party_count = 1500;
    std::vector<pubsub_itc_fw_app::PartyIDs> parties(party_count);
    for (auto& party : parties) {
        party.has_party_id = true;
        party.party_id = "PARTY";
    }
    pubsub_itc_fw_app::NewOrderSingle order{};
    order.cl_ord_id = "ORD-1";
    order.side = pubsub_itc_fw_app::Side::Sell;
    order.symbol = "VOD.L";
    order.ord_type = pubsub_itc_fw_app::OrdType::Limit;
    order.order_qty = "250";
    order.no_party_i_ds = pubsub_itc_fw_app::ListView<pubsub_itc_fw_app::PartyIDs>{parties.data(), parties.size()};

    std::vector<uint8_t> encoded(pubsub_itc_fw_app::encoded_size(order));
    size_t bytes_written = 0;
    size_t bytes_needed = 0;
    ASSERT_TRUE(pubsub_itc_fw_app::encode(order, encoded.data(), encoded.size(), bytes_written, bytes_needed));

    // The engine's own size, so that the test fails if the order would fit after all.
    std::vector<uint8_t> arena_storage(65'536);
    pubsub_itc_fw::BumpAllocator arena(arena_storage.data(), arena_storage.size());
    const size_t arena_bytes_available = arena.bytes_remaining();
    pubsub_itc_fw_app::NewOrderSingleView view{};
    size_t bytes_consumed = 0;
    size_t arena_bytes_needed = 0;
    ASSERT_FALSE(pubsub_itc_fw_app::decode(view, encoded.data(), bytes_written, bytes_consumed, arena, arena_bytes_needed));

    EXPECT_EQ(cause_of_failure(arena_bytes_needed, arena_bytes_available), UnreadableCommand::Cause::too_many_group_entries);
    EXPECT_EQ(view.cl_ord_id, "ORD-1");
    EXPECT_EQ(view.side, pubsub_itc_fw_app::Side::Sell);
    EXPECT_EQ(view.symbol, "VOD.L");
    EXPECT_EQ(view.order_qty, "250");
}

TEST(UnreadableCommandTest, AFailureWithSpaceToSpareIsDamage) {
    EXPECT_EQ(cause_of_failure(0, 65'536), UnreadableCommand::Cause::damaged);
    EXPECT_EQ(cause_of_failure(65'536, 65'536), UnreadableCommand::Cause::damaged);
    EXPECT_EQ(cause_of_failure(65'537, 65'536), UnreadableCommand::Cause::too_many_group_entries);
}

TEST(UnreadableCommandTest, AnOrderTooLargeToDecodeKeepsItsFieldsAndTheClOrdIdOfItsEnvelope) {
    const UnreadableCommand command =
        unreadable_new_order(envelope_naming("ORD-ENV", ""), partly_decoded_order(), UnreadableCommand::Cause::too_many_group_entries);

    EXPECT_EQ(command.kind, UnreadableCommand::Kind::new_order);
    EXPECT_EQ(command.cl_ord_id, "ORD-ENV") << "the envelope is written by the gateway, apart from the order";
    EXPECT_EQ(command.symbol, "VOD.L");
    EXPECT_EQ(command.side, pubsub_itc_fw_app::Side::Sell);
    EXPECT_EQ(command.order_qty, "250");
}

TEST(UnreadableCommandTest, ADamagedOrderKeepsOnlyTheClOrdIdOfItsEnvelope) {
    const UnreadableCommand command = unreadable_new_order(envelope_naming("ORD-ENV", ""), partly_decoded_order(), UnreadableCommand::Cause::damaged);

    EXPECT_EQ(command.cl_ord_id, "ORD-ENV");
    EXPECT_EQ(command.symbol, "[N/A]");
    EXPECT_EQ(command.side, pubsub_itc_fw_app::Side::Undisclosed);
    EXPECT_TRUE(command.order_qty.empty());
}

TEST(UnreadableCommandTest, FieldsLongerThanTheVenueHoldsOrNotValidAreLeftOut) {
    const std::string long_identifier(fix_order_limits::max_cl_ord_id_length + 1, 'C');
    const std::string long_symbol(fix_order_limits::max_symbol_length + 1, 'S');
    const std::string long_quantity(fix_order_limits::max_order_qty_length + 1, '9');
    pubsub_itc_fw_app::NewOrderSingleView view = partly_decoded_order();
    view.symbol = long_symbol;
    view.order_qty = long_quantity;
    view.side = static_cast<pubsub_itc_fw_app::Side>('0'); // NOLINT(clang-analyzer-optin.core.EnumCastOutOfRange) -- a value the enum does not have, on purpose

    const UnreadableCommand command = unreadable_new_order(envelope_naming(long_identifier, ""), view, UnreadableCommand::Cause::too_many_group_entries);

    EXPECT_TRUE(command.cl_ord_id.empty());
    EXPECT_EQ(command.symbol, "[N/A]");
    EXPECT_EQ(command.side, pubsub_itc_fw_app::Side::Undisclosed);
    EXPECT_TRUE(command.order_qty.empty());
}

TEST(UnreadableCommandTest, AnOrderWhoseEnvelopeNamesNoClOrdIdHasNone) {
    const UnreadableCommand command = unreadable_new_order(envelope_naming("", ""), partly_decoded_order(), UnreadableCommand::Cause::damaged);

    EXPECT_TRUE(command.cl_ord_id.empty());
}

TEST(UnreadableCommandTest, ACancelIsAlwaysDamageAndKeepsBothIdentifiersOfItsEnvelope) {
    const UnreadableCommand command = unreadable_cancel(envelope_naming("CXL-1", "ORD-1"));

    EXPECT_EQ(command.kind, UnreadableCommand::Kind::cancel);
    EXPECT_EQ(command.cause, UnreadableCommand::Cause::damaged);
    EXPECT_EQ(command.cl_ord_id, "CXL-1");
    EXPECT_EQ(command.orig_cl_ord_id, "ORD-1");
    EXPECT_EQ(command.symbol, "[N/A]");
}

} // un-named namespace

} // namespaces

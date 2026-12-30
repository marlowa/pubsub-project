// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

#include <gtest/gtest.h>

#include "PublisherRecordFromWal.hpp"
#include "WithholdFromCatchUp.hpp"

#include <fix_orders.hpp>
#include <pubsub_itc_fw/WalEntryContents.hpp>
#include <pubsub_itc_fw/WalFollowing.hpp>
#include <replication_messages.hpp>
#include <venue_messages.hpp>

namespace {

template <typename Message> std::vector<uint8_t> encoded(const Message& message) {
    size_t bytes_written = 0;
    size_t bytes_needed = 0;
    static_cast<void>(pubsub_itc_fw_app::encode(message, nullptr, 0, bytes_written, bytes_needed));
    std::vector<uint8_t> buffer(bytes_needed);
    EXPECT_TRUE(pubsub_itc_fw_app::encode(message, buffer.data(), buffer.size(), bytes_written, bytes_needed));
    buffer.resize(bytes_written);
    return buffer;
}

// The WalRecord envelope of a new order with the ClOrdID given.
std::vector<uint8_t> new_order(const std::string& cl_ord_id) {
    pubsub_itc_fw_app::NewOrderSingle order{};
    order.cl_ord_id = cl_ord_id;
    const std::vector<uint8_t> payload = encoded(order);
    pubsub_itc_fw_app::WalRecord record{};
    record.pdu_id = static_cast<int16_t>(pubsub_itc_fw_app::PduId::PduIdTag::NewOrderSingle);
    record.payload = pubsub_itc_fw_app::BytesView{payload.data(), payload.size()};
    return encoded(record);
}

// The message id the record is sent to an engine under, by a converter.
int16_t sent_under(const pubsub_itc_fw::WalRecordConverter& converter, const std::vector<uint8_t>& record) {
    pubsub_itc_fw::WalEntryContents entry{};
    entry.pdu_id = pubsub_itc_fw_app::WalRecord::message_pdu_id;
    entry.bytes = record.data();
    entry.size = record.size();
    std::vector<uint8_t> out;
    const pubsub_itc_fw::ConvertedRecord converted = converter(1, entry, out);
    EXPECT_EQ(converted.outcome, pubsub_itc_fw::ConvertedRecord::Outcome::Send) << "a withheld record is still counted as sent";
    return converted.pdu_id;
}

} // un-named namespace

TEST(WithholdFromCatchUpTest, OnlyTheOrderNamedIsWithheldAndOnlyOnceWhicheverConverterMeetsIt) {
    const sequencer::WithholdFromCatchUp withholding("lost");
    const pubsub_itc_fw::WalRecordConverter first = withholding.wrap(sequencer::make_publisher_converter(64 * 1024));
    const pubsub_itc_fw::WalRecordConverter second = withholding.wrap(sequencer::make_publisher_converter(64 * 1024));
    EXPECT_EQ(sent_under(first, new_order("another")), pubsub_itc_fw_app::WalRecord::message_pdu_id);
    EXPECT_EQ(sent_under(first, new_order("lost")), pubsub_itc_fw::ReplicatedRecord::message_pdu_id);
    EXPECT_EQ(sent_under(first, new_order("lost")), pubsub_itc_fw_app::WalRecord::message_pdu_id);
    EXPECT_EQ(sent_under(second, new_order("lost")), pubsub_itc_fw_app::WalRecord::message_pdu_id);
}

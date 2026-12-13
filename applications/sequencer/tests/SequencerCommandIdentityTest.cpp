// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <array>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include <gtest/gtest.h>

#include "GatewayIds.hpp"
#include "SequencerCommandIdentity.hpp"

#include <fix_orders.hpp>
#include <leader_follower.hpp>
#include <pubsub_itc_fw/CommandIdentityInterface.hpp>
#include <pubsub_itc_fw/WalEntryContents.hpp>

namespace {

constexpr int16_t new_order = static_cast<int16_t>(pubsub_itc_fw_app::PduId::PduIdTag::NewOrderSingle);
constexpr int16_t cancel = static_cast<int16_t>(pubsub_itc_fw_app::PduId::PduIdTag::OrderCancelRequest);
constexpr int16_t report = static_cast<int16_t>(pubsub_itc_fw_app::PduId::PduIdTag::ExecutionReport);

using Buffer = std::array<char, pubsub_itc_fw::CommandIdentityInterface::max_identity_size>;

std::string identity(std::string_view comp_id, int16_t protocol, std::string_view cl_ord_id) {
    Buffer buffer{};
    const size_t size = sequencer::write_command_identity(comp_id, protocol, cl_ord_id, buffer.data(), buffer.size());
    return {buffer.data(), size};
}

// A WAL record's bytes as the leader writes a member's command: a WalRecord envelope.
std::vector<uint8_t> envelope(std::string_view comp_id, int16_t protocol, std::string_view cl_ord_id, int16_t inner_pdu_id,
                              std::string_view orig_cl_ord_id = {}) {
    const std::vector<uint8_t> payload(40, 0x55);
    pubsub_itc_fw_app::WalRecord record{};
    record.seq_no = 1;
    record.pdu_id = inner_pdu_id;
    record.payload = pubsub_itc_fw_app::BytesView{payload.data(), payload.size()};
    record.wall_time_ns = 1;
    record.has_sender_comp_id = !comp_id.empty();
    record.sender_comp_id = comp_id;
    record.has_origin_gateway_id = true;
    record.origin_gateway_id = protocol;
    record.has_cl_ord_id = !cl_ord_id.empty();
    record.cl_ord_id = cl_ord_id;
    record.has_orig_cl_ord_id = !orig_cl_ord_id.empty();
    record.orig_cl_ord_id = orig_cl_ord_id;
    size_t bytes_written = 0;
    size_t bytes_needed = 0;
    static_cast<void>(pubsub_itc_fw_app::encode(record, nullptr, 0, bytes_written, bytes_needed));
    std::vector<uint8_t> buffer(bytes_needed);
    EXPECT_TRUE(pubsub_itc_fw_app::encode(record, buffer.data(), buffer.size(), bytes_written, bytes_needed));
    buffer.resize(bytes_written);
    return buffer;
}

std::string identity_of_record(const std::vector<uint8_t>& bytes, int16_t pdu_id = pubsub_itc_fw_app::WalRecord::message_pdu_id) {
    const sequencer::SequencerCommandIdentity reader;
    std::vector<uint8_t> scratch(pubsub_itc_fw::CommandIdentityInterface::scratch_size);
    Buffer buffer{};
    const size_t size = reader.identity_of(pubsub_itc_fw::WalEntryContents{1, 0, pdu_id, bytes.data(), bytes.size()}, scratch.data(), buffer.data()).size;
    return {buffer.data(), size};
}

// What identity_of() finds in a record: the command's identity, and for a cancel the identity of the order it names.
struct FoundIdentities {
    std::string command;
    std::string order;
    bool is_cancel{false};
};

FoundIdentities identities_of_record(const std::vector<uint8_t>& bytes) {
    const sequencer::SequencerCommandIdentity reader;
    std::vector<uint8_t> scratch(pubsub_itc_fw::CommandIdentityInterface::scratch_size);
    Buffer buffer{};
    const pubsub_itc_fw::CommandIdentityInterface::RecordIdentity found = reader.identity_of(
        pubsub_itc_fw::WalEntryContents{1, 0, pubsub_itc_fw_app::WalRecord::message_pdu_id, bytes.data(), bytes.size()}, scratch.data(), buffer.data());
    return FoundIdentities{std::string(buffer.data(), found.size), std::string(buffer.data() + found.size, found.order_size), found.is_cancel};
}

} // namespaces

// docs/availability/the_record_of_commands_never_stops_trading.md, section 3.2: the record checks a cancel against the
// order it names, which is the same member's order on the same protocol.
TEST(SequencerCommandIdentityTest, ACancelInTheWalAlsoGivesTheIdentityOfTheOrderItNames) {
    const FoundIdentities found = identities_of_record(envelope("MEMBER", gateway_ids::binary_order_gateway, "cancel-1", cancel, "order-1"));
    EXPECT_TRUE(found.is_cancel);
    EXPECT_EQ(found.command, identity("MEMBER", gateway_ids::binary_order_gateway, "cancel-1"));
    EXPECT_EQ(found.order, identity("MEMBER", gateway_ids::binary_order_gateway, "order-1"));
}

TEST(SequencerCommandIdentityTest, ACancelThatNamesNoOrderAndANewOrderGiveNoOrderIdentity) {
    const FoundIdentities without_order = identities_of_record(envelope("MEMBER", gateway_ids::fix_order_gateway, "cancel-1", cancel));
    EXPECT_TRUE(without_order.is_cancel);
    EXPECT_TRUE(without_order.order.empty());
    const FoundIdentities order = identities_of_record(envelope("MEMBER", gateway_ids::fix_order_gateway, "order-1", new_order, "ignored"));
    EXPECT_FALSE(order.is_cancel);
    EXPECT_TRUE(order.order.empty()) << "only a cancel names an order";
}

// docs/availability/another_cancel_after_a_refusal.md: the report names the refused cancel and its order, and is not itself
// taken for the cancel.
TEST(SequencerCommandIdentityTest, AReportThatFreesAnOrderGivesTheIdentitiesOfTheRefusedCancelAndTheOrder) {
    pubsub_itc_fw_app::WalRecord record{};
    record.pdu_id = report;
    record.has_sender_comp_id = true;
    record.sender_comp_id = "MEMBER";
    record.has_cl_ord_id = true;
    record.cl_ord_id = "cancel-1";
    record.has_orig_cl_ord_id = true;
    record.orig_cl_ord_id = "order-1";
    record.has_session_protocol = true;
    record.session_protocol = gateway_ids::binary_order_gateway;
    record.has_answers_seq_no = true;
    record.answers_seq_no = 7;
    const sequencer::SequencerCommandIdentity reader;
    std::vector<uint8_t> scratch(pubsub_itc_fw::CommandIdentityInterface::scratch_size);
    for (const bool frees : {false, true}) {
        record.order_takes_another_cancel = frees;
        std::vector<uint8_t> bytes(1024);
        size_t written = 0;
        size_t needed = 0;
        ASSERT_TRUE(pubsub_itc_fw_app::encode(record, bytes.data(), bytes.size(), written, needed));
        Buffer buffer{};
        const pubsub_itc_fw::CommandIdentityInterface::RecordIdentity found = reader.identity_of(
            pubsub_itc_fw::WalEntryContents{1, 0, pubsub_itc_fw_app::WalRecord::message_pdu_id, bytes.data(), written}, scratch.data(), buffer.data());
        EXPECT_EQ(found.answers, 7);
        EXPECT_EQ(found.size, 0U) << "the report is not the cancel";
        const std::string refused(buffer.data(), found.refused_cancel_size);
        const std::string order(buffer.data() + found.refused_cancel_size, found.order_size);
        EXPECT_EQ(refused, frees ? identity("MEMBER", gateway_ids::binary_order_gateway, "cancel-1") : std::string());
        EXPECT_EQ(order, frees ? identity("MEMBER", gateway_ids::binary_order_gateway, "order-1") : std::string());
    }
}

TEST(SequencerCommandIdentityTest, EachOfTheThreeValuesChangesTheIdentity) {
    const std::string base = identity("MEMBER1", gateway_ids::fix_order_gateway, "order-1");
    EXPECT_FALSE(base.empty());
    EXPECT_NE(base, identity("MEMBER2", gateway_ids::fix_order_gateway, "order-1"));
    EXPECT_NE(base, identity("MEMBER1", gateway_ids::binary_order_gateway, "order-1"));
    EXPECT_NE(base, identity("MEMBER1", gateway_ids::fix_order_gateway, "order-2"));
    EXPECT_EQ(base, identity("MEMBER1", gateway_ids::fix_order_gateway, "order-1"));
}

// The comp id is written with its length, so moving characters between it and the ClOrdID gives a different
// identity, whatever the characters.
TEST(SequencerCommandIdentityTest, MovingCharactersBetweenTheCompIdAndTheClOrdIdChangesTheIdentity) {
    EXPECT_NE(identity("AB", 1, "C"), identity("A", 1, "BC"));
    EXPECT_NE(identity(std::string_view("A\0B", 3), 1, "C"), identity("A", 1, std::string_view("\0BC", 3)));
}

TEST(SequencerCommandIdentityTest, ACommandThatDoesNotSayWhoseItIsHasNoIdentity) {
    EXPECT_TRUE(identity("", gateway_ids::fix_order_gateway, "order-1").empty());
    EXPECT_TRUE(identity("MEMBER", gateway_ids::fix_order_gateway, "").empty());
}

TEST(SequencerCommandIdentityTest, AnIdentityTooLargeForTheBufferIsNone) {
    EXPECT_TRUE(identity("MEMBER", 1, std::string(2000, 'x')).empty());
}

TEST(SequencerCommandIdentityTest, NewOrdersAndCancelsInTheWalHaveTheIdentityOfTheirEnvelope) {
    EXPECT_EQ(identity_of_record(envelope("MEMBER", gateway_ids::fix_order_gateway, "order-1", new_order)),
              identity("MEMBER", gateway_ids::fix_order_gateway, "order-1"));
    EXPECT_EQ(identity_of_record(envelope("MEMBER", gateway_ids::binary_order_gateway, "cancel-1", cancel)),
              identity("MEMBER", gateway_ids::binary_order_gateway, "cancel-1"));
}

TEST(SequencerCommandIdentityTest, OtherRecordsHaveNoIdentity) {
    EXPECT_TRUE(identity_of_record(envelope("MEMBER", gateway_ids::fix_order_gateway, "order-1", report)).empty());
    EXPECT_TRUE(identity_of_record(envelope("MEMBER", gateway_ids::fix_order_gateway, "order-1", new_order), 999).empty());
    EXPECT_TRUE(identity_of_record(envelope("", gateway_ids::fix_order_gateway, "order-1", new_order)).empty());
}

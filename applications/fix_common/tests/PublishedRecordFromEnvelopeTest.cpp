// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <cstddef>
#include <cstdint>
#include <string_view>
#include <vector>

#include <gtest/gtest.h>

#include <pubsub_itc_fw/TopicPublisher.hpp>
#include <pubsub_itc_fw/WalEntryContents.hpp>

#include <PublishedRecordFromEnvelope.hpp>
#include <fix_orders.hpp>
#include <leader_follower.hpp>

namespace fix_common {

namespace {

// Encodes @p envelope as the sequencer sends it to a matching engine publisher.
std::vector<uint8_t> encoded(const pubsub_itc_fw_app::WalRecord& envelope) {
    size_t written = 0;
    size_t needed = 0;
    static_cast<void>(pubsub_itc_fw_app::encode(envelope, nullptr, 0, written, needed));
    std::vector<uint8_t> bytes(needed);
    EXPECT_TRUE(pubsub_itc_fw_app::encode(envelope, bytes.data(), bytes.size(), written, needed));
    bytes.resize(written);
    return bytes;
}

// A WAL entry whose bytes are @p bytes, as read_wal_entry_contents gives it.
pubsub_itc_fw::WalEntryContents entry_of(const std::vector<uint8_t>& bytes, int16_t pdu_id) {
    pubsub_itc_fw::WalEntryContents entry{};
    entry.pdu_id = pdu_id;
    entry.bytes = bytes.data();
    entry.size = bytes.size();
    return entry;
}

const std::vector<uint8_t> message_bytes{0x11, 0x22, 0x33, 0x44, 0x55};

} // namespaces

// An execution report's envelope gives the message inside it, the comp id of the member's session, its gateway
// protocol and the mark saying it may repeat a report already sent.
TEST(PublishedRecordFromEnvelopeTest, AnExecutionReportGivesItsMessageCompIdGatewayAndRepeatMark) {
    pubsub_itc_fw_app::WalRecord envelope{};
    envelope.seq_no = 42;
    envelope.pdu_id = static_cast<int16_t>(pubsub_itc_fw_app::ExecutionReport::message_pdu_id);
    envelope.payload = pubsub_itc_fw_app::BytesView{message_bytes.data(), message_bytes.size()};
    envelope.has_sender_comp_id = true;
    envelope.sender_comp_id = "FIRMA-1";
    envelope.has_origin_gateway_id = true;
    envelope.origin_gateway_id = 2;
    envelope.has_gateway_instance_id = true;
    envelope.gateway_instance_id = 1;
    envelope.poss_resend = true;
    const std::vector<uint8_t> bytes = encoded(envelope);

    std::vector<uint8_t> arena(64 * 1024);
    pubsub_itc_fw::PublishedRecordContents contents{};
    ASSERT_TRUE(published_record_from_envelope(entry_of(bytes, envelope.pdu_id), arena, contents));

    ASSERT_EQ(contents.payload_size, message_bytes.size());
    EXPECT_EQ(std::vector<uint8_t>(contents.payload, contents.payload + contents.payload_size), message_bytes);
    EXPECT_EQ(contents.sender_comp_id, "FIRMA-1");
    EXPECT_TRUE(contents.has_origin_gateway_id);
    EXPECT_EQ(contents.origin_gateway_id, 2);
    EXPECT_TRUE(contents.poss_resend);
}

// A record that concerns no member's session, such as a technical event, gives its message and no comp id.
TEST(PublishedRecordFromEnvelopeTest, ARecordWithNoMembersSessionGivesNoCompId) {
    pubsub_itc_fw_app::WalRecord envelope{};
    envelope.seq_no = 1;
    envelope.pdu_id = static_cast<int16_t>(pubsub_itc_fw_app::TechnicalEvent::message_pdu_id);
    envelope.payload = pubsub_itc_fw_app::BytesView{message_bytes.data(), message_bytes.size()};
    const std::vector<uint8_t> bytes = encoded(envelope);

    std::vector<uint8_t> arena(64 * 1024);
    pubsub_itc_fw::PublishedRecordContents contents{};
    ASSERT_TRUE(published_record_from_envelope(entry_of(bytes, envelope.pdu_id), arena, contents));

    EXPECT_EQ(std::vector<uint8_t>(contents.payload, contents.payload + contents.payload_size), message_bytes);
    EXPECT_TRUE(contents.sender_comp_id.empty());
    EXPECT_FALSE(contents.has_origin_gateway_id);
    EXPECT_FALSE(contents.poss_resend);
}

// Bytes that are not an envelope are refused, so that the record is not sent with a message made of the wrong bytes.
TEST(PublishedRecordFromEnvelopeTest, BytesThatAreNotAnEnvelopeAreRefused) {
    const std::vector<uint8_t> bytes{0x01, 0x02};
    std::vector<uint8_t> arena(64 * 1024);
    pubsub_itc_fw::PublishedRecordContents contents{};
    EXPECT_FALSE(published_record_from_envelope(entry_of(bytes, 0), arena, contents));
}

// The reader a topic publisher is given reads the same as published_record_from_envelope.
TEST(PublishedRecordFromEnvelopeTest, TheTopicPublishersReaderReadsTheEnvelope) {
    pubsub_itc_fw_app::WalRecord envelope{};
    envelope.seq_no = 7;
    envelope.pdu_id = static_cast<int16_t>(pubsub_itc_fw_app::ExecutionReport::message_pdu_id);
    envelope.payload = pubsub_itc_fw_app::BytesView{message_bytes.data(), message_bytes.size()};
    envelope.has_sender_comp_id = true;
    envelope.sender_comp_id = "FIRMB-3";
    envelope.has_origin_gateway_id = true;
    envelope.origin_gateway_id = 1;
    const std::vector<uint8_t> bytes = encoded(envelope);

    const pubsub_itc_fw::TopicPublisher::RecordReader read_record = make_envelope_record_reader(64 * 1024);
    pubsub_itc_fw::PublishedRecordContents contents{};
    ASSERT_TRUE(read_record(entry_of(bytes, envelope.pdu_id), contents));
    EXPECT_EQ(contents.sender_comp_id, "FIRMB-3");
    EXPECT_EQ(contents.origin_gateway_id, 1);
    EXPECT_FALSE(contents.poss_resend);
}

} // namespaces

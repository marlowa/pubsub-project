// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <cstddef>
#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <avro/GenericDatum.hh>
#include <avro/Types.hh>
#include <gtest/gtest.h>

#include <external_messaging/AvroBinaryWriter.hpp>
#include <external_messaging/tests_common/AvroLibraryDecoder.hpp>

#include <order_events.hpp>

namespace {

using external_messaging::AvroLibraryDecoder;

std::vector<uint8_t> encoded(const order_events::OrderEvent& event) {
    std::vector<uint8_t> bytes;
    external_messaging::AvroBinaryWriter writer(bytes);
    append_avro(writer, event);
    return bytes;
}

// An event with every required field set, each to a value no other field has, so that two fields written in the wrong
// order are noticed.
order_events::OrderEvent event_with_required_fields(order_events::EventKind kind) {
    order_events::OrderEvent event;
    event.producer_id = "venue-oar";
    event.trading_day = 20'261'214;
    event.seq_no = 5'000'000'001;
    event.event_kind = kind;
    event.order_id = "ORD-1";
    event.exec_id = "EXEC-2";
    event.symbol = "VOD";
    event.side = order_events::Side::SellShort;
    event.leaves_qty = "1500";
    event.cum_qty = "0";
    event.transact_time_ns = 1'797'235'200'123'456'789;
    event.venue_time_ns = 1'797'235'200'123'456'999;
    return event;
}

order_events::OrderEvent event_with_every_field(order_events::EventKind kind) {
    order_events::OrderEvent event = event_with_required_fields(kind);
    event.comp_id = "MEMBER1";
    event.cl_ord_id = "client-3";
    event.orig_cl_ord_id = "client-2";
    event.ord_type = order_events::OrderType::StopLimit;
    // More digits than a 64-bit integer or a double can hold.
    event.price = "12345678901234567890.1234567890";
    event.stop_px = "101.250";
    event.order_qty = "2000";
    event.time_in_force = order_events::TimeInForce::GoodTillDate;
    event.expire_time_ns = 1'797'300'000'000'000'000;
    event.account = "ACCOUNT";
    event.min_qty = "10";
    event.max_floor = "20";
    event.text = "some text";
    event.security_id = "GB00BH4HKS39";
    event.security_id_source = "4";
    event.exec_inst = "1 G";
    event.ex_destination = "XLON";

    order_events::PartySubId sub_id;
    sub_id.party_sub_id = "sub";
    sub_id.party_sub_id_type = 4;
    order_events::Party full_party;
    full_party.party_id = "FIRM";
    full_party.party_id_source = "D";
    full_party.party_role = 1;
    full_party.party_sub_ids = {sub_id, order_events::PartySubId{}};
    event.parties = {full_party, order_events::Party{}};

    order_events::Underlying full_underlying;
    full_underlying.underlying_symbol = "LEG";
    full_underlying.underlying_security_id = "LEG-ID";
    full_underlying.underlying_qty = "7";
    event.underlyings = {full_underlying, order_events::Underlying{}};
    return event;
}

// Every optional text field of the event and what event_with_every_field() gives it.
const std::map<std::string, std::string>& optional_texts() {
    static const std::map<std::string, std::string> texts{
        {"comp_id", "MEMBER1"}, {"cl_ord_id", "client-3"}, {"orig_cl_ord_id", "client-2"},  {"price", "12345678901234567890.1234567890"},
        {"stop_px", "101.250"}, {"order_qty", "2000"},     {"account", "ACCOUNT"},          {"min_qty", "10"},
        {"max_floor", "20"},    {"text", "some text"},     {"security_id", "GB00BH4HKS39"}, {"security_id_source", "4"},
        {"exec_inst", "1 G"},   {"ex_destination", "XLON"}};
    return texts;
}

void expect_required_fields(const avro::GenericRecord& record, const std::string& expected_kind) {
    EXPECT_EQ(record.field("producer_id").value<std::string>(), "venue-oar");
    EXPECT_EQ(record.field("trading_day").value<int32_t>(), 20'261'214);
    EXPECT_EQ(record.field("seq_no").value<int64_t>(), 5'000'000'001);
    EXPECT_EQ(record.field("event_kind").value<avro::GenericEnum>().symbol(), expected_kind);
    EXPECT_EQ(record.field("order_id").value<std::string>(), "ORD-1");
    EXPECT_EQ(record.field("exec_id").value<std::string>(), "EXEC-2");
    EXPECT_EQ(record.field("symbol").value<std::string>(), "VOD");
    EXPECT_EQ(record.field("side").value<avro::GenericEnum>().symbol(), "SellShort");
    EXPECT_EQ(record.field("leaves_qty").value<std::string>(), "1500");
    EXPECT_EQ(record.field("cum_qty").value<std::string>(), "0");
    EXPECT_EQ(record.field("transact_time_ns").value<int64_t>(), 1'797'235'200'123'456'789);
    EXPECT_EQ(record.field("venue_time_ns").value<int64_t>(), 1'797'235'200'123'456'999);
}

const std::map<order_events::EventKind, std::string>& every_kind() {
    static const std::map<order_events::EventKind, std::string> kinds{
        {order_events::EventKind::Added, "Added"}, {order_events::EventKind::Amended, "Amended"}, {order_events::EventKind::Cancelled, "Cancelled"}};
    return kinds;
}

class OrderEventTest : public ::testing::Test {
  protected:
    AvroLibraryDecoder decoder_{ORDER_EVENT_SCHEMA};
};

TEST_F(OrderEventTest, AnEventOfEachKindWithOnlyRequiredFieldsIsDecodedAsWritten) {
    for (const auto& [kind, name] : every_kind()) {
        SCOPED_TRACE(name);
        const std::vector<uint8_t> bytes = encoded(event_with_required_fields(kind));
        const avro::GenericRecord record = decoder_.decode(bytes);
        expect_required_fields(record, name);
        for (const auto& [field_name, unused_text] : optional_texts()) {
            EXPECT_EQ(record.field(field_name).type(), avro::AVRO_NULL) << field_name;
        }
        EXPECT_EQ(record.field("ord_type").type(), avro::AVRO_NULL);
        EXPECT_EQ(record.field("time_in_force").type(), avro::AVRO_NULL);
        EXPECT_EQ(record.field("expire_time_ns").type(), avro::AVRO_NULL);
        EXPECT_TRUE(record.field("parties").value<avro::GenericArray>().value().empty());
        EXPECT_TRUE(record.field("underlyings").value<avro::GenericArray>().value().empty());
        EXPECT_EQ(decoder_.encode_again(bytes), bytes);
    }
}

TEST_F(OrderEventTest, AnEventOfEachKindWithEveryFieldIsDecodedAsWritten) {
    for (const auto& [kind, name] : every_kind()) {
        SCOPED_TRACE(name);
        const std::vector<uint8_t> bytes = encoded(event_with_every_field(kind));
        const avro::GenericRecord record = decoder_.decode(bytes);
        expect_required_fields(record, name);
        for (const auto& [field_name, text] : optional_texts()) {
            EXPECT_EQ(AvroLibraryDecoder::optional_value<std::string>(record, field_name), text) << field_name;
        }
        EXPECT_EQ(record.field("ord_type").value<avro::GenericEnum>().symbol(), "StopLimit");
        EXPECT_EQ(record.field("time_in_force").value<avro::GenericEnum>().symbol(), "GoodTillDate");
        EXPECT_EQ(record.field("expire_time_ns").value<int64_t>(), 1'797'300'000'000'000'000);

        const std::vector<avro::GenericDatum> parties = record.field("parties").value<avro::GenericArray>().value();
        ASSERT_EQ(parties.size(), 2U);
        const avro::GenericRecord full_party = parties[0].value<avro::GenericRecord>();
        EXPECT_EQ(AvroLibraryDecoder::optional_value<std::string>(full_party, "party_id"), "FIRM");
        EXPECT_EQ(AvroLibraryDecoder::optional_value<std::string>(full_party, "party_id_source"), "D");
        EXPECT_EQ(AvroLibraryDecoder::optional_value<int32_t>(full_party, "party_role"), 1);
        const std::vector<avro::GenericDatum> sub_ids = full_party.field("party_sub_ids").value<avro::GenericArray>().value();
        ASSERT_EQ(sub_ids.size(), 2U);
        const avro::GenericRecord full_sub_id = sub_ids[0].value<avro::GenericRecord>();
        EXPECT_EQ(AvroLibraryDecoder::optional_value<std::string>(full_sub_id, "party_sub_id"), "sub");
        EXPECT_EQ(AvroLibraryDecoder::optional_value<int32_t>(full_sub_id, "party_sub_id_type"), 4);
        EXPECT_EQ(AvroLibraryDecoder::optional_value<std::string>(sub_ids[1].value<avro::GenericRecord>(), "party_sub_id"), std::nullopt);
        const avro::GenericRecord empty_party = parties[1].value<avro::GenericRecord>();
        EXPECT_EQ(AvroLibraryDecoder::optional_value<std::string>(empty_party, "party_id"), std::nullopt);
        EXPECT_TRUE(empty_party.field("party_sub_ids").value<avro::GenericArray>().value().empty());

        const std::vector<avro::GenericDatum> underlyings = record.field("underlyings").value<avro::GenericArray>().value();
        ASSERT_EQ(underlyings.size(), 2U);
        const avro::GenericRecord full_underlying = underlyings[0].value<avro::GenericRecord>();
        EXPECT_EQ(AvroLibraryDecoder::optional_value<std::string>(full_underlying, "underlying_symbol"), "LEG");
        EXPECT_EQ(AvroLibraryDecoder::optional_value<std::string>(full_underlying, "underlying_security_id"), "LEG-ID");
        EXPECT_EQ(AvroLibraryDecoder::optional_value<std::string>(full_underlying, "underlying_qty"), "7");
        EXPECT_EQ(AvroLibraryDecoder::optional_value<std::string>(underlyings[1].value<avro::GenericRecord>(), "underlying_symbol"), std::nullopt);
        EXPECT_EQ(decoder_.encode_again(bytes), bytes);
    }
}

// Each test above names the fields it checks, so a field added to the schema has to be added to them too. Required fields
// are the 12 that expect_required_fields() checks. The others are those of optional_texts(), three more that are not
// text, the parties and the underlyings.
TEST_F(OrderEventTest, TheTestsCheckEveryFieldOfTheSchema) {
    const avro::GenericRecord record = decoder_.decode(encoded(event_with_required_fields(order_events::EventKind::Added)));
    const size_t required_fields = 12;
    const size_t other_fields = 5;
    EXPECT_EQ(record.fieldCount(), required_fields + optional_texts().size() + other_fields);
}

// Consumers discard a repeated event by its identity alone, so a repeat has to be the same in every byte (R-0233).
TEST_F(OrderEventTest, EncodingAnEventAgainGivesTheSameBytes) {
    const order_events::OrderEvent event = event_with_every_field(order_events::EventKind::Added);
    EXPECT_EQ(encoded(event), encoded(event));
}

TEST(ExternalTopicTest, HasTheNameTheDslGivesIt) {
    EXPECT_EQ(to_string(order_events::ExternalTopic::order_events), "order_events");
}

} // namespaces

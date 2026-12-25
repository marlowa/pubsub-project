// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include <gtest/gtest.h>

#include <external_messaging/AvroBinaryWriter.hpp>
#include <pubsub_itc_fw/FwLogLevel.hpp>
#include <pubsub_itc_fw/tests_common/LoggerWithSink.hpp>

#include <fix_orders.hpp>
#include <order_events.hpp>
#include <topics.hpp>

#include "EncodedRecord.hpp"
#include "OrderEventEncoder.hpp"

namespace order_activity_recorder {

namespace {

namespace venue = pubsub_itc_fw_app;

constexpr int32_t today = 20'261'215;
constexpr int64_t record_number = 5'000'000'001;

std::vector<uint8_t> encoded_report(const venue::ExecutionReport& report) {
    std::vector<uint8_t> bytes(venue::encoded_size(report));
    size_t written = 0;
    size_t needed = 0;
    EXPECT_TRUE(venue::encode(report, bytes.data(), bytes.size(), written, needed));
    return bytes;
}

std::vector<uint8_t> encoded_event(const order_events::OrderEvent& event) {
    std::vector<uint8_t> bytes;
    external_messaging::AvroBinaryWriter writer(bytes);
    append_avro(writer, event);
    return bytes;
}

pubsub_itc_fw::TopicRecordView record_of(const std::vector<uint8_t>& payload) {
    pubsub_itc_fw::TopicRecordView record{};
    record.seq_no = record_number;
    record.pdu_id = venue::ExecutionReport::message_pdu_id;
    record.wall_time_ns = 1'797'235'200'123'456'999;
    record.payload.data = payload.data();
    record.payload.size = payload.size();
    record.has_sender_comp_id = true;
    record.sender_comp_id = "MEMBER1";
    return record;
}

// A report and the event expected of it, with the required fields only, each with a value that no other field has.
venue::ExecutionReport smallest_report(venue::ExecType exec_type) {
    venue::ExecutionReport report{};
    report.order_id = "ORD-1";
    report.exec_id = "EXEC-2";
    report.exec_type = exec_type;
    report.ord_status = venue::OrdStatus::New;
    report.symbol = "VOD";
    report.side = venue::Side::SellShort;
    report.leaves_qty = "1500";
    report.cum_qty = "3";
    report.avg_px = "0";
    report.transact_time = 1'797'235'200'123'456'789;
    return report;
}

order_events::OrderEvent smallest_event(order_events::EventKind kind) {
    order_events::OrderEvent event;
    event.producer_id = "venue-oar";
    event.trading_day = today;
    event.seq_no = record_number;
    event.event_kind = kind;
    event.order_id = "ORD-1";
    event.exec_id = "EXEC-2";
    event.symbol = "VOD";
    event.side = order_events::Side::SellShort;
    event.leaves_qty = "1500";
    event.cum_qty = "3";
    event.transact_time_ns = 1'797'235'200'123'456'789;
    event.venue_time_ns = 1'797'235'200'123'456'999;
    event.comp_id = "MEMBER1";
    return event;
}

// Checks an enum conversion against every value the venue's enum can have: the two entries have the same name, and a value the
// venue's enum does not have gives Unknown. The event's names are those of its schema, in order.
template <typename VenueEnum, typename Convert> void expect_same_names(Convert convert, const std::vector<std::string_view>& event_names) {
    size_t known = 0;
    for (int code = 0; code < 128; ++code) {
        const auto value = static_cast<VenueEnum>(code); // NOLINT(clang-analyzer-optin.core.EnumCastOutOfRange) -- a value the enum does not have, on purpose
        const auto converted = static_cast<size_t>(convert(value));
        if (!venue::validate(value)) {
            EXPECT_EQ(converted, 0U) << "code " << code;
            continue;
        }
        ++known;
        ASSERT_LT(converted, event_names.size());
        EXPECT_EQ(event_names[converted], to_string(value));
    }
    EXPECT_EQ(known + 1, event_names.size()) << "the event has an entry that no value of the venue's gives";
}

} // un-named namespace

class OrderEventEncoderTest : public ::testing::Test {
  protected:
    EncodedRecord encode(const pubsub_itc_fw::TopicRecordView& record) {
        EncodedRecord encoded;
        encoder_.encode(record, today, encoded);
        return encoded;
    }

    EncodedRecord encode(const venue::ExecutionReport& report) {
        const std::vector<uint8_t> payload = encoded_report(report);
        return encode(record_of(payload));
    }

    pubsub_itc_fw::tests_common::LoggerWithSink logger_{pubsub_itc_fw::FwLogLevel::Info};
    OrderEventEncoder encoder_{logger_.logger, "venue-oar"};
};

TEST_F(OrderEventEncoderTest, EachExecTypeGivesItsKindOfEvent) {
    const EncodedRecord added = encode(smallest_report(venue::ExecType::New));
    EXPECT_EQ(added.contents, EncodedRecord::Contents::Event);
    EXPECT_EQ(added.seq_no, record_number);
    EXPECT_EQ(added.symbol, "VOD");
    EXPECT_EQ(added.payload, encoded_event(smallest_event(order_events::EventKind::Added)));
    EXPECT_EQ(encode(smallest_report(venue::ExecType::Replaced)).payload, encoded_event(smallest_event(order_events::EventKind::Amended)));
    EXPECT_EQ(encode(smallest_report(venue::ExecType::Canceled)).payload, encoded_event(smallest_event(order_events::EventKind::Cancelled)));
    EXPECT_FALSE(logger_.contains_message("ERROR")) << "an ordinary report was reported as a problem";
}

TEST_F(OrderEventEncoderTest, ARejectionOfAnOrderOrOfACancelGivesNoEvent) {
    venue::ExecutionReport report = smallest_report(venue::ExecType::Rejected);
    EXPECT_EQ(encode(report).contents, EncodedRecord::Contents::NothingToSay);
    report.has_orig_cl_ord_id = true;
    report.orig_cl_ord_id = "client-2";
    const EncodedRecord rejected_cancel = encode(report);
    EXPECT_EQ(rejected_cancel.contents, EncodedRecord::Contents::NothingToSay);
    EXPECT_EQ(rejected_cancel.seq_no, record_number);
    EXPECT_TRUE(rejected_cancel.payload.empty());
}

TEST_F(OrderEventEncoderTest, EveryFieldOfTheReportIsInTheEvent) {
    venue::PartySubIDs sub_ids[2]{};
    sub_ids[0].has_party_sub_id = true;
    sub_ids[0].party_sub_id = "sub";
    sub_ids[0].has_party_sub_id_type = true;
    sub_ids[0].party_sub_id_type = static_cast<venue::PartySubIDType>(4);
    venue::PartyIDs parties[2]{};
    parties[0].has_party_id = true;
    parties[0].party_id = "FIRM";
    parties[0].has_party_id_source = true;
    parties[0].party_id_source = static_cast<venue::PartyIDSource>('D');
    parties[0].has_party_role = true;
    parties[0].party_role = static_cast<venue::PartyRole>(1);
    parties[0].no_party_sub_i_ds = {sub_ids, 2};
    venue::Underlyings underlyings[2]{};
    underlyings[0].has_underlying_symbol = true;
    underlyings[0].underlying_symbol = "LEG";
    underlyings[0].has_underlying_security_id = true;
    underlyings[0].underlying_security_id = "LEG-ID";
    underlyings[0].has_underlying_qty = true;
    underlyings[0].underlying_qty = "7";

    venue::ExecutionReport report = smallest_report(venue::ExecType::New);
    report.has_cl_ord_id = report.has_orig_cl_ord_id = report.has_security_id = report.has_security_id_source = true;
    report.has_ord_type = report.has_price = report.has_stop_px = report.has_order_qty = report.has_time_in_force = true;
    report.has_expire_time = report.has_account = report.has_min_qty = report.has_max_floor = report.has_exec_inst = true;
    report.has_ex_destination = report.has_text = true;
    report.cl_ord_id = "client-3";
    report.orig_cl_ord_id = "client-2";
    report.security_id = "GB00BH4HKS39";
    report.security_id_source = "4";
    report.ord_type = venue::OrdType::StopLimit;
    report.price = "12345678901234567890.1234567890";
    report.stop_px = "101.250";
    report.order_qty = "2000";
    report.time_in_force = venue::TimeInForce::GoodTillDate;
    report.expire_time = 1'797'300'000'000'000'000;
    report.account = "ACCOUNT";
    report.min_qty = "10";
    report.max_floor = "20";
    report.exec_inst = "1 G";
    report.ex_destination = "XLON";
    report.text = "some text";
    report.no_party_i_ds = {parties, 2};
    report.no_underlyings = {underlyings, 2};

    order_events::OrderEvent event = smallest_event(order_events::EventKind::Added);
    event.cl_ord_id = "client-3";
    event.orig_cl_ord_id = "client-2";
    event.security_id = "GB00BH4HKS39";
    event.security_id_source = "4";
    event.ord_type = order_events::OrderType::StopLimit;
    event.price = "12345678901234567890.1234567890";
    event.stop_px = "101.250";
    event.order_qty = "2000";
    event.time_in_force = order_events::TimeInForce::GoodTillDate;
    event.expire_time_ns = 1'797'300'000'000'000'000;
    event.account = "ACCOUNT";
    event.min_qty = "10";
    event.max_floor = "20";
    event.exec_inst = "1 G";
    event.ex_destination = "XLON";
    event.text = "some text";
    order_events::PartySubId sub_id;
    sub_id.party_sub_id = "sub";
    sub_id.party_sub_id_type = 4;
    order_events::Party party;
    party.party_id = "FIRM";
    party.party_id_source = "D";
    party.party_role = 1;
    party.party_sub_ids = {sub_id, order_events::PartySubId{}};
    event.parties = {party, order_events::Party{}};
    order_events::Underlying underlying;
    underlying.underlying_symbol = "LEG";
    underlying.underlying_security_id = "LEG-ID";
    underlying.underlying_qty = "7";
    event.underlyings = {underlying, order_events::Underlying{}};

    EXPECT_EQ(encode(report).payload, encoded_event(event));
}

TEST_F(OrderEventEncoderTest, TheEnumsHaveTheSameEntriesAsTheVenues) {
    expect_same_names<venue::Side>(OrderEventEncoder::side_from,
                                   {"Unknown", "Buy", "Sell", "BuyMinus", "SellPlus", "SellShort", "SellShortExempt", "Undisclosed", "Cross", "CrossShort",
                                    "CrossShortExempt", "AsDefined", "Opposite", "Subscribe", "Redeem", "Lend", "Borrow", "SellUndisclosed"});
    expect_same_names<venue::OrdType>(OrderEventEncoder::order_type_from, {"Unknown",
                                                                           "Market",
                                                                           "Limit",
                                                                           "Stop",
                                                                           "StopLimit",
                                                                           "MarketOnClose",
                                                                           "WithOrWithout",
                                                                           "LimitOrBetter",
                                                                           "LimitWithOrWithout",
                                                                           "OnBasis",
                                                                           "OnClose",
                                                                           "LimitOnClose",
                                                                           "ForexMarket",
                                                                           "PreviouslyQuoted",
                                                                           "PreviouslyIndicated",
                                                                           "ForexLimit",
                                                                           "ForexSwap",
                                                                           "ForexPreviouslyQuoted",
                                                                           "Funari",
                                                                           "MarketIfTouched",
                                                                           "MarketWithLeftOverAsLimit",
                                                                           "PreviousFundValuationPoint",
                                                                           "NextFundValuationPoint",
                                                                           "Pegged",
                                                                           "CounterOrderSelection",
                                                                           "StopOnBidOrOffer",
                                                                           "StopLimitOnBidOrOffer"});
    expect_same_names<venue::TimeInForce>(OrderEventEncoder::time_in_force_from,
                                          {"Unknown", "Day", "GoodTillCancel", "AtTheOpening", "ImmediateOrCancel", "FillOrKill", "GoodTillCrossing",
                                           "GoodTillDate", "AtTheClose", "GoodThroughCrossing", "AtCrossing", "GoodForTime", "GoodForAuction", "GoodForMonth"});
}

// A report can have more parties than the scratch space first set aside for decoding has room for.
TEST_F(OrderEventEncoderTest, AReportWithVeryManyPartiesAndUnderlyingsIsEncoded) {
    std::vector<venue::PartyIDs> parties(5000);
    std::vector<venue::Underlyings> underlyings(5000);
    order_events::OrderEvent event = smallest_event(order_events::EventKind::Added);
    for (venue::PartyIDs& party : parties) {
        party.has_party_id = true;
        party.party_id = "FIRM";
        order_events::Party expected;
        expected.party_id = "FIRM";
        event.parties.push_back(expected);
    }
    for (venue::Underlyings& underlying : underlyings) {
        underlying.has_underlying_symbol = true;
        underlying.underlying_symbol = "LEG";
        order_events::Underlying expected;
        expected.underlying_symbol = "LEG";
        event.underlyings.push_back(expected);
    }
    venue::ExecutionReport report = smallest_report(venue::ExecType::New);
    report.no_party_i_ds = {parties.data(), parties.size()};
    report.no_underlyings = {underlyings.data(), underlyings.size()};
    const EncodedRecord encoded = encode(report);
    EXPECT_EQ(encoded.contents, EncodedRecord::Contents::Event);
    EXPECT_EQ(encoded.payload, encoded_event(event));
}

TEST_F(OrderEventEncoderTest, ARecordThatIsNotAnExecutionReportIsUnreadable) {
    const std::vector<uint8_t> payload = encoded_report(smallest_report(venue::ExecType::New));
    pubsub_itc_fw::TopicRecordView cut_short = record_of(payload);
    cut_short.payload.size = payload.size() / 2;
    EXPECT_EQ(encode(cut_short).contents, EncodedRecord::Contents::Unreadable);
    pubsub_itc_fw::TopicRecordView another_type = record_of(payload);
    another_type.pdu_id = venue::NewOrderSingle::message_pdu_id;
    EXPECT_EQ(encode(another_type).contents, EncodedRecord::Contents::Unreadable);
}

TEST_F(OrderEventEncoderTest, AReportWithNoCompIdIsPublishedWithoutOneAndReported) {
    const std::vector<uint8_t> payload = encoded_report(smallest_report(venue::ExecType::New));
    pubsub_itc_fw::TopicRecordView record = record_of(payload);
    record.has_sender_comp_id = false;
    record.sender_comp_id = {};
    order_events::OrderEvent event = smallest_event(order_events::EventKind::Added);
    event.comp_id.reset();
    EXPECT_EQ(encode(record).payload, encoded_event(event));
    EXPECT_TRUE(logger_.contains_message("execution report 5000000001 does not say whose order it is about"));
}

TEST_F(OrderEventEncoderTest, AnExecTypeWithNoKindOfEventIsPublishedAsUnknownAndReported) {
    EXPECT_EQ(encode(smallest_report(venue::ExecType::Trade)).payload, encoded_event(smallest_event(order_events::EventKind::Unknown)));
    EXPECT_TRUE(logger_.contains_message("execution report 5000000001 has the ExecType Trade"));
}

} // namespaces

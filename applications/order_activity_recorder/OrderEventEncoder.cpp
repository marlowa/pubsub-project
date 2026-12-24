// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include "OrderEventEncoder.hpp"
#include "EncodedRecord.hpp"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

#include <external_messaging/AvroBinaryWriter.hpp>
#include <fix_orders.hpp>
#include <order_events.hpp>
#include <pubsub_itc_fw/BumpAllocator.hpp>
#include <pubsub_itc_fw/FwLogLevel.hpp>
#include <pubsub_itc_fw/LoggingMacros.hpp>
#include <pubsub_itc_fw/QuillLogger.hpp>
#include <topics.hpp>

namespace order_activity_recorder {

namespace {

constexpr size_t initial_arena_size = 64 * 1024;

std::optional<std::string_view> present(bool has_value, std::string_view value) {
    return has_value ? std::optional<std::string_view>(value) : std::nullopt;
}

// Nothing if the report changed no order. A rejected order was never added, and a rejected request to cancel changed nothing.
std::optional<order_events::EventKind> kind_of(const pubsub_itc_fw_app::ExecutionReportView& report) {
    switch (report.exec_type) {
        case pubsub_itc_fw_app::ExecType::New:
            return order_events::EventKind::Added;
        case pubsub_itc_fw_app::ExecType::Replaced:
            return order_events::EventKind::Amended;
        case pubsub_itc_fw_app::ExecType::Canceled:
            return order_events::EventKind::Cancelled;
        case pubsub_itc_fw_app::ExecType::Rejected:
            return std::nullopt;
        default:
            return order_events::EventKind::Unknown;
    }
}

// What it returns points into the report.
order_events::Party party_from(const pubsub_itc_fw_app::PartyIDsView& from) {
    order_events::Party party;
    party.party_id = present(from.has_party_id, from.party_id);
    if (from.has_party_id_source) {
        // The source is one of FIX's one-character codes, and the enum's value is the character.
        party.party_id_source = std::string_view(reinterpret_cast<const char*>(&from.party_id_source), 1);
    }
    if (from.has_party_role) {
        party.party_role = static_cast<int32_t>(from.party_role);
    }
    party.party_sub_ids.reserve(from.no_party_sub_i_ds.size);
    for (const pubsub_itc_fw_app::PartySubIDsView& sub_id_from : from.no_party_sub_i_ds) {
        order_events::PartySubId sub_id;
        sub_id.party_sub_id = present(sub_id_from.has_party_sub_id, sub_id_from.party_sub_id);
        if (sub_id_from.has_party_sub_id_type) {
            sub_id.party_sub_id_type = static_cast<int32_t>(sub_id_from.party_sub_id_type);
        }
        party.party_sub_ids.push_back(sub_id);
    }
    return party;
}

// Fills in every field that comes from the report. The event then points into the report.
void copy_report(const pubsub_itc_fw_app::ExecutionReportView& report, order_events::OrderEvent& event) {
    event.order_id = report.order_id;
    event.exec_id = report.exec_id;
    event.symbol = report.symbol;
    event.side = OrderEventEncoder::side_from(report.side);
    event.leaves_qty = report.leaves_qty;
    event.cum_qty = report.cum_qty;
    event.transact_time_ns = report.transact_time;
    event.cl_ord_id = present(report.has_cl_ord_id, report.cl_ord_id);
    event.orig_cl_ord_id = present(report.has_orig_cl_ord_id, report.orig_cl_ord_id);
    event.security_id = present(report.has_security_id, report.security_id);
    event.security_id_source = present(report.has_security_id_source, report.security_id_source);
    if (report.has_ord_type) {
        event.ord_type = OrderEventEncoder::order_type_from(report.ord_type);
    }
    event.price = present(report.has_price, report.price);
    event.stop_px = present(report.has_stop_px, report.stop_px);
    event.order_qty = present(report.has_order_qty, report.order_qty);
    if (report.has_time_in_force) {
        event.time_in_force = OrderEventEncoder::time_in_force_from(report.time_in_force);
    }
    if (report.has_expire_time) {
        event.expire_time_ns = report.expire_time;
    }
    event.account = present(report.has_account, report.account);
    event.min_qty = present(report.has_min_qty, report.min_qty);
    event.max_floor = present(report.has_max_floor, report.max_floor);
    event.exec_inst = present(report.has_exec_inst, report.exec_inst);
    event.ex_destination = present(report.has_ex_destination, report.ex_destination);
    event.text = present(report.has_text, report.text);
    event.parties.reserve(report.no_party_i_ds.size);
    for (const pubsub_itc_fw_app::PartyIDsView& party : report.no_party_i_ds) {
        event.parties.push_back(party_from(party));
    }
    event.underlyings.reserve(report.no_underlyings.size);
    for (const pubsub_itc_fw_app::UnderlyingsView& from : report.no_underlyings) {
        order_events::Underlying underlying;
        underlying.underlying_symbol = present(from.has_underlying_symbol, from.underlying_symbol);
        underlying.underlying_security_id = present(from.has_underlying_security_id, from.underlying_security_id);
        underlying.underlying_qty = present(from.has_underlying_qty, from.underlying_qty);
        event.underlyings.push_back(underlying);
    }
}

} // namespaces

OrderEventEncoder::OrderEventEncoder(pubsub_itc_fw::QuillLogger& logger, std::string producer_identity)
    : logger_(logger), producer_identity_(std::move(producer_identity)), arena_(initial_arena_size) {}

void OrderEventEncoder::encode(const pubsub_itc_fw::TopicRecordView& record, int32_t trading_day, EncodedRecord& encoded) {
    encoded.seq_no = record.seq_no;
    encoded.contents = EncodedRecord::Contents::Unreadable;
    encoded.symbol.clear();
    encoded.payload.clear();
    if (record.pdu_id != pubsub_itc_fw_app::ExecutionReport::message_pdu_id) {
        return;
    }

    pubsub_itc_fw_app::ExecutionReportView report{};
    while (true) {
        pubsub_itc_fw::BumpAllocator arena(arena_.data(), arena_.size());
        size_t consumed = 0;
        size_t arena_needed = 0;
        report = pubsub_itc_fw_app::ExecutionReportView{};
        if (pubsub_itc_fw_app::decode(report, record.payload.data, record.payload.size, consumed, arena, arena_needed)) {
            break;
        }
        // The decoder says how much space the lists it had reached need, so a report whose later lists need more takes more
        // than one attempt. A failure for any other reason needs no more space than there is.
        if (arena_needed <= arena_.size()) {
            return;
        }
        arena_.resize(arena_needed);
    }

    const std::optional<order_events::EventKind> kind = kind_of(report);
    if (!kind.has_value()) {
        encoded.contents = EncodedRecord::Contents::NothingToSay;
        return;
    }
    if (*kind == order_events::EventKind::Unknown) {
        PUBSUB_LOG(logger_, pubsub_itc_fw::FwLogLevel::Error,
                   "OrderEventEncoder: execution report {} has the ExecType {}, which no kind of event is defined for -- its event is published with the "
                   "kind Unknown",
                   record.seq_no, pubsub_itc_fw_app::to_string(report.exec_type));
    }

    order_events::OrderEvent event;
    event.producer_id = producer_identity_;
    event.trading_day = trading_day;
    event.seq_no = record.seq_no;
    event.event_kind = *kind;
    event.venue_time_ns = record.wall_time_ns;
    if (record.has_sender_comp_id && !record.sender_comp_id.empty()) {
        event.comp_id = record.sender_comp_id;
    } else {
        PUBSUB_LOG(logger_, pubsub_itc_fw::FwLogLevel::Error,
                   "OrderEventEncoder: execution report {} does not say whose order it is about -- its event is published without a comp id", record.seq_no);
    }
    copy_report(report, event);

    external_messaging::AvroBinaryWriter writer(encoded.payload);
    append_avro(writer, event);
    encoded.symbol.assign(report.symbol.data(), report.symbol.size());
    encoded.contents = EncodedRecord::Contents::Event;
}

order_events::Side OrderEventEncoder::side_from(pubsub_itc_fw_app::Side side) {
    switch (side) {
        case pubsub_itc_fw_app::Side::Buy:
            return order_events::Side::Buy;
        case pubsub_itc_fw_app::Side::Sell:
            return order_events::Side::Sell;
        case pubsub_itc_fw_app::Side::BuyMinus:
            return order_events::Side::BuyMinus;
        case pubsub_itc_fw_app::Side::SellPlus:
            return order_events::Side::SellPlus;
        case pubsub_itc_fw_app::Side::SellShort:
            return order_events::Side::SellShort;
        case pubsub_itc_fw_app::Side::SellShortExempt:
            return order_events::Side::SellShortExempt;
        case pubsub_itc_fw_app::Side::Undisclosed:
            return order_events::Side::Undisclosed;
        case pubsub_itc_fw_app::Side::Cross:
            return order_events::Side::Cross;
        case pubsub_itc_fw_app::Side::CrossShort:
            return order_events::Side::CrossShort;
        case pubsub_itc_fw_app::Side::CrossShortExempt:
            return order_events::Side::CrossShortExempt;
        case pubsub_itc_fw_app::Side::AsDefined:
            return order_events::Side::AsDefined;
        case pubsub_itc_fw_app::Side::Opposite:
            return order_events::Side::Opposite;
        case pubsub_itc_fw_app::Side::Subscribe:
            return order_events::Side::Subscribe;
        case pubsub_itc_fw_app::Side::Redeem:
            return order_events::Side::Redeem;
        case pubsub_itc_fw_app::Side::Lend:
            return order_events::Side::Lend;
        case pubsub_itc_fw_app::Side::Borrow:
            return order_events::Side::Borrow;
        case pubsub_itc_fw_app::Side::SellUndisclosed:
            return order_events::Side::SellUndisclosed;
    }
    return order_events::Side::Unknown;
}

order_events::OrderType OrderEventEncoder::order_type_from(pubsub_itc_fw_app::OrdType order_type) {
    switch (order_type) {
        case pubsub_itc_fw_app::OrdType::Market:
            return order_events::OrderType::Market;
        case pubsub_itc_fw_app::OrdType::Limit:
            return order_events::OrderType::Limit;
        case pubsub_itc_fw_app::OrdType::Stop:
            return order_events::OrderType::Stop;
        case pubsub_itc_fw_app::OrdType::StopLimit:
            return order_events::OrderType::StopLimit;
        case pubsub_itc_fw_app::OrdType::MarketOnClose:
            return order_events::OrderType::MarketOnClose;
        case pubsub_itc_fw_app::OrdType::WithOrWithout:
            return order_events::OrderType::WithOrWithout;
        case pubsub_itc_fw_app::OrdType::LimitOrBetter:
            return order_events::OrderType::LimitOrBetter;
        case pubsub_itc_fw_app::OrdType::LimitWithOrWithout:
            return order_events::OrderType::LimitWithOrWithout;
        case pubsub_itc_fw_app::OrdType::OnBasis:
            return order_events::OrderType::OnBasis;
        case pubsub_itc_fw_app::OrdType::OnClose:
            return order_events::OrderType::OnClose;
        case pubsub_itc_fw_app::OrdType::LimitOnClose:
            return order_events::OrderType::LimitOnClose;
        case pubsub_itc_fw_app::OrdType::ForexMarket:
            return order_events::OrderType::ForexMarket;
        case pubsub_itc_fw_app::OrdType::PreviouslyQuoted:
            return order_events::OrderType::PreviouslyQuoted;
        case pubsub_itc_fw_app::OrdType::PreviouslyIndicated:
            return order_events::OrderType::PreviouslyIndicated;
        case pubsub_itc_fw_app::OrdType::ForexLimit:
            return order_events::OrderType::ForexLimit;
        case pubsub_itc_fw_app::OrdType::ForexSwap:
            return order_events::OrderType::ForexSwap;
        case pubsub_itc_fw_app::OrdType::ForexPreviouslyQuoted:
            return order_events::OrderType::ForexPreviouslyQuoted;
        case pubsub_itc_fw_app::OrdType::Funari:
            return order_events::OrderType::Funari;
        case pubsub_itc_fw_app::OrdType::MarketIfTouched:
            return order_events::OrderType::MarketIfTouched;
        case pubsub_itc_fw_app::OrdType::MarketWithLeftOverAsLimit:
            return order_events::OrderType::MarketWithLeftOverAsLimit;
        case pubsub_itc_fw_app::OrdType::PreviousFundValuationPoint:
            return order_events::OrderType::PreviousFundValuationPoint;
        case pubsub_itc_fw_app::OrdType::NextFundValuationPoint:
            return order_events::OrderType::NextFundValuationPoint;
        case pubsub_itc_fw_app::OrdType::Pegged:
            return order_events::OrderType::Pegged;
        case pubsub_itc_fw_app::OrdType::CounterOrderSelection:
            return order_events::OrderType::CounterOrderSelection;
        case pubsub_itc_fw_app::OrdType::StopOnBidOrOffer:
            return order_events::OrderType::StopOnBidOrOffer;
        case pubsub_itc_fw_app::OrdType::StopLimitOnBidOrOffer:
            return order_events::OrderType::StopLimitOnBidOrOffer;
    }
    return order_events::OrderType::Unknown;
}

order_events::TimeInForce OrderEventEncoder::time_in_force_from(pubsub_itc_fw_app::TimeInForce time_in_force) {
    switch (time_in_force) {
        case pubsub_itc_fw_app::TimeInForce::Day:
            return order_events::TimeInForce::Day;
        case pubsub_itc_fw_app::TimeInForce::GoodTillCancel:
            return order_events::TimeInForce::GoodTillCancel;
        case pubsub_itc_fw_app::TimeInForce::AtTheOpening:
            return order_events::TimeInForce::AtTheOpening;
        case pubsub_itc_fw_app::TimeInForce::ImmediateOrCancel:
            return order_events::TimeInForce::ImmediateOrCancel;
        case pubsub_itc_fw_app::TimeInForce::FillOrKill:
            return order_events::TimeInForce::FillOrKill;
        case pubsub_itc_fw_app::TimeInForce::GoodTillCrossing:
            return order_events::TimeInForce::GoodTillCrossing;
        case pubsub_itc_fw_app::TimeInForce::GoodTillDate:
            return order_events::TimeInForce::GoodTillDate;
        case pubsub_itc_fw_app::TimeInForce::AtTheClose:
            return order_events::TimeInForce::AtTheClose;
        case pubsub_itc_fw_app::TimeInForce::GoodThroughCrossing:
            return order_events::TimeInForce::GoodThroughCrossing;
        case pubsub_itc_fw_app::TimeInForce::AtCrossing:
            return order_events::TimeInForce::AtCrossing;
        case pubsub_itc_fw_app::TimeInForce::GoodForTime:
            return order_events::TimeInForce::GoodForTime;
        case pubsub_itc_fw_app::TimeInForce::GoodForAuction:
            return order_events::TimeInForce::GoodForAuction;
        case pubsub_itc_fw_app::TimeInForce::GoodForMonth:
            return order_events::TimeInForce::GoodForMonth;
    }
    return order_events::TimeInForce::Unknown;
}

} // namespaces

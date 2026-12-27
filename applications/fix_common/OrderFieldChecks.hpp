#pragma once

// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <cstddef>
#include <string>
#include <string_view>
#include <vector>

#include <fmt/format.h>

#include <fix_orders.hpp>
#include <pubsub_itc_fw/SimpleSpan.hpp>

#include "FixOrderLimits.hpp"
#include "OrderFieldLimits.hpp"

namespace fix_common {

/**
 * @file OrderFieldChecks.hpp
 * @brief The checks of a member's order or cancel against the limits in OrderFieldLimits.hpp, and the check, made once
 *        at start-up, that the limits cannot let through an order too large for the venue to carry.
 */

/**
 * @brief The first field of a message found to break a limit: its name in FIX and in the binary protocol, what was
 *        found, and the limit. For a group, @c found is its number of entries; otherwise the field's length in bytes.
 *        Empty names mean every field is within its limit.
 */
struct FieldOverLimit {
    std::string_view fix_name;
    std::string_view binary_name;
    size_t found{0};
    size_t limit{0};
    bool is_group{false};

    [[nodiscard]] bool exists() const {
        return !fix_name.empty();
    }
};

namespace order_field_limits_detail {

[[nodiscard]] inline FieldOverLimit over_length(std::string_view fix_name, std::string_view binary_name, std::string_view value, size_t limit) {
    if (value.size() <= limit) {
        return {};
    }
    return FieldOverLimit{fix_name, binary_name, value.size(), limit, false};
}

[[nodiscard]] inline FieldOverLimit over_count(std::string_view fix_name, std::string_view binary_name, size_t count, size_t limit) {
    if (count <= limit) {
        return {};
    }
    return FieldOverLimit{fix_name, binary_name, count, limit, true};
}

} // namespaces

/**
 * @brief Checks the fields of a new order that have no limit checked elsewhere, and its groups.
 *
 * A template, so that it checks the order the FIX gateway builds (NewOrderSingle) and the one the binary gateway
 * decodes (NewOrderSingleView) by one set of rules: both have the same fields.
 *
 * @param[in] order  The order.
 * @param[in] limits The configured limits.
 * @return The first field found over its limit, or an empty FieldOverLimit.
 */
template <typename Order> [[nodiscard]] FieldOverLimit first_new_order_field_over_limit(const Order& order, const OrderFieldLimits& limits) {
    using order_field_limits_detail::over_count;
    using order_field_limits_detail::over_length;
    const size_t max_quantity_length = fix_order_limits::max_order_qty_length;
    const FieldOverLimit checks[] = {
        over_length("SecurityID", "security_id", order.security_id, limits.max_security_id_length),
        over_length("SecurityIDSource", "security_id_source", order.security_id_source, limits.max_security_id_source_length),
        over_length("Price", "price", order.price, fix_order_limits::max_price_length),
        over_length("StopPx", "stop_px", order.stop_px, fix_order_limits::max_price_length),
        over_length("Account", "account", order.account, limits.max_account_length),
        over_length("ExDestination", "ex_destination", order.ex_destination, limits.max_ex_destination_length),
        over_length("ExecInst", "exec_inst", order.exec_inst, limits.max_exec_inst_length),
        over_length("MinQty", "min_qty", order.min_qty, max_quantity_length),
        over_length("MaxFloor", "max_floor", order.max_floor, max_quantity_length),
        over_length("Text", "text", order.text, limits.max_text_length),
        over_count("NoPartyIDs", "no_party_i_ds", order.no_party_i_ds.size, limits.max_party_entries),
        over_count("NoUnderlyings", "no_underlyings", order.no_underlyings.size, limits.max_underlying_entries),
    };
    for (const FieldOverLimit& check : checks) {
        if (check.exists()) {
            return check;
        }
    }
    for (const auto& party : order.no_party_i_ds) {
        FieldOverLimit found = over_length("PartyID", "party_id", party.party_id, limits.max_party_id_length);
        if (!found.exists()) {
            found = over_count("NoPartySubIDs", "no_party_sub_i_ds", party.no_party_sub_i_ds.size, limits.max_party_sub_id_entries);
        }
        if (found.exists()) {
            return found;
        }
        for (const auto& sub : party.no_party_sub_i_ds) {
            found = over_length("PartySubID", "party_sub_id", sub.party_sub_id, limits.max_party_sub_id_length);
            if (found.exists()) {
                return found;
            }
        }
    }
    for (const auto& underlying : order.no_underlyings) {
        FieldOverLimit found = over_length("UnderlyingSymbol", "underlying_symbol", underlying.underlying_symbol, fix_order_limits::max_symbol_length);
        if (!found.exists()) {
            found = over_length("UnderlyingSecurityID", "underlying_security_id", underlying.underlying_security_id, limits.max_underlying_security_id_length);
        }
        if (!found.exists()) {
            found = over_length("UnderlyingQty", "underlying_qty", underlying.underlying_qty, max_quantity_length);
        }
        if (found.exists()) {
            return found;
        }
    }
    return {};
}

/// Room for any reason describe_field_over_limit writes.
inline constexpr size_t field_over_limit_text_capacity = 128;

/**
 * @brief Writes the reason a member is given for a field over its limit, naming the field @p name, into @p buffer.
 *
 * "NoPartyIDs has 2500 entries, more than the 16 accepted", or "Text exceeds maximum length of 256", in the words the
 * gateways already use for a ClOrdID that is too long.
 *
 * @param[in]  over     The field over its limit.
 * @param[in]  name     The field's name in the member's protocol: over.fix_name or over.binary_name.
 * @param[out] buffer   Where the reason is written, cut short if it does not fit in the buffer's size.
 * @return The reason, a view of @p buffer.
 */
[[nodiscard]] inline std::string_view describe_field_over_limit(const FieldOverLimit& over, std::string_view name, pubsub_itc_fw::SimpleSpan<char> buffer) {
    const auto written = over.is_group
                             ? fmt::format_to_n(buffer.data(), buffer.size(), "{} has {} entries, more than the {} accepted", name, over.found, over.limit)
                             : fmt::format_to_n(buffer.data(), buffer.size(), "{} exceeds maximum length of {}", name, over.limit);
    return std::string_view(buffer.data(), written.size < buffer.size() ? written.size : buffer.size());
}

/**
 * @brief Checks the fields of a request to cancel that have no limit checked elsewhere: Account and Text.
 *
 * Needed by the binary gateway, which passes on the member's request as the member sent it. The FIX gateway passes on
 * neither field.
 *
 * @param[in] request The request.
 * @param[in] limits  The configured limits.
 * @return The first field found over its limit, or an empty FieldOverLimit.
 */
template <typename Cancel> [[nodiscard]] FieldOverLimit first_cancel_field_over_limit(const Cancel& request, const OrderFieldLimits& limits) {
    using order_field_limits_detail::over_length;
    FieldOverLimit found = over_length("Account", "account", request.account, limits.max_account_length);
    if (!found.exists()) {
        found = over_length("Text", "text", request.text, limits.max_text_length);
    }
    return found;
}

/**
 * @brief Why the configured limits are not safe, or an empty string if they are.
 *
 * Builds the largest order the limits allow, every field at its longest and every group full, and the largest
 * execution report that could answer it, and measures three things against fix_order_limits::max_order_message_bytes:
 * the order as it is sent to the sequencers, the space the matching engine needs to decode it, and the report, written
 * as FIX. The FIX report's size is bounded, not measured: each field written as FIX text takes at most
 * fix_order_limits::max_fix_field_overhead bytes more than it does in the report's binary encoding, and the message's
 * header and trailer at most fix_order_limits::max_fix_header_and_trailer_bytes.
 *
 * Called once, when a gateway reads its configuration; it allocates.
 *
 * @param[in] limits      The configured limits.
 * @param[in] max_symbol_length    The configured limit on Symbol.
 * @param[in] max_order_qty_length The configured limit on OrderQty.
 * @return The reason the limits are refused, or an empty string.
 */
[[nodiscard]] inline std::string largest_order_problem(const OrderFieldLimits& limits, size_t max_symbol_length, size_t max_order_qty_length) {
    using pubsub_itc_fw_app::ListView;
    const std::string longest(fix_order_limits::max_order_message_bytes, 'X');
    const auto text_of = [&longest](size_t length) { return std::string_view(longest.data(), length < longest.size() ? length : longest.size()); };
    const std::string_view quantity = text_of(fix_order_limits::max_order_qty_length);
    const std::string_view price = text_of(fix_order_limits::max_price_length);

    std::vector<pubsub_itc_fw_app::PartySubIDs> sub_ids(limits.max_party_sub_id_entries);
    for (auto& sub : sub_ids) {
        sub.has_party_sub_id = true;
        sub.party_sub_id = text_of(limits.max_party_sub_id_length);
        sub.has_party_sub_id_type = true;
    }
    std::vector<pubsub_itc_fw_app::PartyIDs> parties(limits.max_party_entries);
    for (auto& party : parties) {
        party.has_party_id = true;
        party.party_id = text_of(limits.max_party_id_length);
        party.has_party_id_source = true;
        party.has_party_role = true;
        party.no_party_sub_i_ds = ListView<pubsub_itc_fw_app::PartySubIDs>{sub_ids.data(), sub_ids.size()};
    }
    std::vector<pubsub_itc_fw_app::Underlyings> underlyings(limits.max_underlying_entries);
    for (auto& underlying : underlyings) {
        underlying.has_underlying_symbol = true;
        underlying.underlying_symbol = text_of(fix_order_limits::max_symbol_length);
        underlying.has_underlying_security_id = true;
        underlying.underlying_security_id = text_of(limits.max_underlying_security_id_length);
        underlying.has_underlying_qty = true;
        underlying.underlying_qty = quantity;
    }

    pubsub_itc_fw_app::NewOrderSingle order{};
    order.cl_ord_id = text_of(fix_order_limits::max_cl_ord_id_length);
    order.symbol = text_of(max_symbol_length);
    order.order_qty = text_of(max_order_qty_length);
    order.has_security_id = true;
    order.security_id = text_of(limits.max_security_id_length);
    order.has_security_id_source = true;
    order.security_id_source = text_of(limits.max_security_id_source_length);
    order.has_price = true;
    order.price = price;
    order.has_stop_px = true;
    order.stop_px = price;
    order.has_time_in_force = true;
    order.has_account = true;
    order.account = text_of(limits.max_account_length);
    order.has_ex_destination = true;
    order.ex_destination = text_of(limits.max_ex_destination_length);
    order.has_exec_inst = true;
    order.exec_inst = text_of(limits.max_exec_inst_length);
    order.has_min_qty = true;
    order.min_qty = quantity;
    order.has_max_floor = true;
    order.max_floor = quantity;
    order.has_expire_time = true;
    order.has_text = true;
    order.text = text_of(limits.max_text_length);
    order.no_party_i_ds = ListView<pubsub_itc_fw_app::PartyIDs>{parties.data(), parties.size()};
    order.no_underlyings = ListView<pubsub_itc_fw_app::Underlyings>{underlyings.data(), underlyings.size()};

    // The report repeats the order, and adds identifiers and quantities of its own, each written at its longest. The
    // venue's own identifiers are given the ClOrdID's ceiling, which none of them reaches.
    pubsub_itc_fw_app::ExecutionReport report{};
    const std::string_view identifier = text_of(fix_order_limits::max_cl_ord_id_length);
    report.order_id = identifier;
    report.exec_id = identifier;
    report.symbol = order.symbol;
    report.leaves_qty = quantity;
    report.cum_qty = quantity;
    report.avg_px = price;
    report.security_id = order.security_id;
    report.security_id_source = order.security_id_source;
    report.cl_ord_id = identifier;
    report.orig_cl_ord_id = identifier;
    report.price = price;
    report.stop_px = price;
    report.order_qty = order.order_qty;
    report.account = order.account;
    report.ex_destination = order.ex_destination;
    report.exec_inst = order.exec_inst;
    report.last_qty = quantity;
    report.last_px = price;
    report.exec_ref_id = identifier;
    report.text = order.text;
    report.min_qty = quantity;
    report.max_floor = quantity;
    // Every optional field is marked present, so that its size is counted.
    report.has_security_id = true;
    report.has_security_id_source = true;
    report.has_cl_ord_id = true;
    report.has_orig_cl_ord_id = true;
    report.has_ord_type = true;
    report.has_price = true;
    report.has_stop_px = true;
    report.has_order_qty = true;
    report.has_time_in_force = true;
    report.has_account = true;
    report.has_ex_destination = true;
    report.has_exec_inst = true;
    report.has_last_qty = true;
    report.has_last_px = true;
    report.has_trade_date = true;
    report.has_exec_ref_id = true;
    report.has_ord_rej_reason = true;
    report.has_cxl_rej_reason = true;
    report.has_text = true;
    report.has_min_qty = true;
    report.has_max_floor = true;
    report.has_expire_time = true;
    report.no_party_i_ds = order.no_party_i_ds;
    report.no_underlyings = order.no_underlyings;

    // Fields of the report, counting each group entry's fields and each group's count: the report's own fields, and
    // for each party its three fields, its count of sub-IDs and two fields for each sub-ID, and for each underlying
    // its three fields.
    const size_t report_top_level_fields = 36;
    const size_t report_fields = report_top_level_fields + parties.size() * (4 + 2 * sub_ids.size()) + underlyings.size() * 3;

    const size_t order_bytes = pubsub_itc_fw_app::encoded_size(order);
    const size_t decode_arena_bytes = sizeof(pubsub_itc_fw_app::PartyIDsView) * parties.size() +
                                      sizeof(pubsub_itc_fw_app::PartySubIDsView) * parties.size() * sub_ids.size() +
                                      sizeof(pubsub_itc_fw_app::UnderlyingsView) * underlyings.size();
    const size_t fix_report_bytes =
        pubsub_itc_fw_app::encoded_size(report) + report_fields * fix_order_limits::max_fix_field_overhead + fix_order_limits::max_fix_header_and_trailer_bytes;

    const size_t most = fix_order_limits::max_order_message_bytes;
    const auto refusal = [](std::string_view what, size_t bytes) {
        return "the largest order these limits allow would make " + std::string(what) + " of " + std::to_string(bytes) + " bytes, more than " +
               std::to_string(most) + "; lower the limits on string lengths or on group entries";
    };
    if (order_bytes > most) {
        return refusal("an order message", order_bytes);
    }
    if (decode_arena_bytes > most) {
        return refusal("decoded group entries", decode_arena_bytes);
    }
    if (fix_report_bytes > most) {
        return refusal("a FIX execution report", fix_report_bytes);
    }
    return {};
}

} // namespaces

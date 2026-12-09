// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <cstddef>
#include <string>
#include <string_view>
#include <vector>

#include <gtest/gtest.h>

#include <fix_orders.hpp>

#include "FixOrderLimits.hpp"
#include "OrderFieldChecks.hpp"
#include "OrderFieldLimits.hpp"

namespace fix_common::tests {

namespace {

using pubsub_itc_fw_app::ListView;

/// The limits every environment file sets.
OrderFieldLimits environment_limits() {
    OrderFieldLimits limits;
    limits.max_security_id_length = 64;
    limits.max_security_id_source_length = 4;
    limits.max_account_length = 32;
    limits.max_ex_destination_length = 32;
    limits.max_exec_inst_length = 32;
    limits.max_text_length = 256;
    limits.max_party_id_length = 64;
    limits.max_party_sub_id_length = 64;
    limits.max_underlying_security_id_length = 64;
    limits.max_party_entries = 16;
    limits.max_party_sub_id_entries = 8;
    limits.max_underlying_entries = 16;
    return limits;
}

constexpr size_t environment_symbol_length = 35;
constexpr size_t environment_order_qty_length = 24;

/// An order with one party, which has one sub-ID, and one underlying, every field within its limit. The arrays the
/// groups point into are members, so the order must not outlive the OrderWithGroups.
struct OrderWithGroups {
    std::vector<pubsub_itc_fw_app::PartySubIDs> sub_ids{1};
    std::vector<pubsub_itc_fw_app::PartyIDs> parties{1};
    std::vector<pubsub_itc_fw_app::Underlyings> underlyings{1};
    pubsub_itc_fw_app::NewOrderSingle order{};

    OrderWithGroups() {
        sub_ids[0].has_party_sub_id = true;
        sub_ids[0].party_sub_id = "DESK-1";
        parties[0].has_party_id = true;
        parties[0].party_id = "TRADER-1";
        underlyings[0].has_underlying_symbol = true;
        underlyings[0].underlying_symbol = "BHP";
        underlyings[0].has_underlying_security_id = true;
        underlyings[0].underlying_security_id = "AU000000BHP4";
        underlyings[0].has_underlying_qty = true;
        underlyings[0].underlying_qty = "100";
        order.cl_ord_id = "ORDER-1";
        order.symbol = "BHP";
        order.order_qty = "100";
        order.has_account = true;
        order.account = "ACCOUNT-1";
        order.has_text = true;
        order.text = "a short note";
        point_groups();
    }

    /// Points the order and its party at the arrays, after a test has changed their sizes.
    void point_groups() {
        parties[0].no_party_sub_i_ds = ListView<pubsub_itc_fw_app::PartySubIDs>{sub_ids.data(), sub_ids.size()};
        for (auto& party : parties) {
            party.no_party_sub_i_ds = parties[0].no_party_sub_i_ds;
        }
        order.no_party_i_ds = ListView<pubsub_itc_fw_app::PartyIDs>{parties.data(), parties.size()};
        order.no_underlyings = ListView<pubsub_itc_fw_app::Underlyings>{underlyings.data(), underlyings.size()};
    }
};

std::string describe(const FieldOverLimit& over) {
    char buffer[field_over_limit_text_capacity];
    return std::string(describe_field_over_limit(over, over.fix_name, buffer, sizeof(buffer)));
}

} // namespaces

TEST(OrderFieldChecksTest, AnOrderWithinEveryLimitPasses) {
    const OrderWithGroups with_groups;
    EXPECT_FALSE(first_new_order_field_over_limit(with_groups.order, environment_limits()).exists());
}

TEST(OrderFieldChecksTest, AFieldExactlyAtItsLimitPasses) {
    OrderWithGroups with_groups;
    const std::string text(256, 'T');
    with_groups.order.text = text;
    EXPECT_FALSE(first_new_order_field_over_limit(with_groups.order, environment_limits()).exists());
}

TEST(OrderFieldChecksTest, EachStringFieldOverItsLimitIsNamed) {
    const std::string long_text(300, 'X');
    struct Case {
        std::string_view name;
        void (*lengthen)(OrderWithGroups&, std::string_view);
    };
    const Case cases[] = {
        {"SecurityID", [](OrderWithGroups& o, std::string_view s) { o.order.security_id = s; }},
        {"SecurityIDSource", [](OrderWithGroups& o, std::string_view s) { o.order.security_id_source = s; }},
        {"Price", [](OrderWithGroups& o, std::string_view s) { o.order.price = s; }},
        {"StopPx", [](OrderWithGroups& o, std::string_view s) { o.order.stop_px = s; }},
        {"Account", [](OrderWithGroups& o, std::string_view s) { o.order.account = s; }},
        {"ExDestination", [](OrderWithGroups& o, std::string_view s) { o.order.ex_destination = s; }},
        {"ExecInst", [](OrderWithGroups& o, std::string_view s) { o.order.exec_inst = s; }},
        {"MinQty", [](OrderWithGroups& o, std::string_view s) { o.order.min_qty = s; }},
        {"MaxFloor", [](OrderWithGroups& o, std::string_view s) { o.order.max_floor = s; }},
        {"Text", [](OrderWithGroups& o, std::string_view s) { o.order.text = s; }},
        {"PartyID", [](OrderWithGroups& o, std::string_view s) { o.parties[0].party_id = s; }},
        {"PartySubID", [](OrderWithGroups& o, std::string_view s) { o.sub_ids[0].party_sub_id = s; }},
        {"UnderlyingSymbol", [](OrderWithGroups& o, std::string_view s) { o.underlyings[0].underlying_symbol = s; }},
        {"UnderlyingSecurityID", [](OrderWithGroups& o, std::string_view s) { o.underlyings[0].underlying_security_id = s; }},
        {"UnderlyingQty", [](OrderWithGroups& o, std::string_view s) { o.underlyings[0].underlying_qty = s; }},
    };
    for (const Case& test_case : cases) {
        OrderWithGroups with_groups;
        test_case.lengthen(with_groups, long_text);
        const FieldOverLimit over = first_new_order_field_over_limit(with_groups.order, environment_limits());
        ASSERT_TRUE(over.exists()) << test_case.name;
        EXPECT_EQ(over.fix_name, test_case.name);
        EXPECT_FALSE(over.is_group);
        EXPECT_EQ(over.found, long_text.size());
    }
}

TEST(OrderFieldChecksTest, EachGroupWithTooManyEntriesIsNamed) {
    {
        OrderWithGroups with_groups;
        with_groups.parties.resize(17);
        with_groups.point_groups();
        const FieldOverLimit over = first_new_order_field_over_limit(with_groups.order, environment_limits());
        EXPECT_EQ(over.fix_name, "NoPartyIDs");
        EXPECT_EQ(describe(over), "NoPartyIDs has 17 entries, more than the 16 accepted");
    }
    {
        OrderWithGroups with_groups;
        with_groups.sub_ids.resize(9);
        with_groups.point_groups();
        EXPECT_EQ(first_new_order_field_over_limit(with_groups.order, environment_limits()).fix_name, "NoPartySubIDs");
    }
    {
        OrderWithGroups with_groups;
        with_groups.underlyings.resize(17);
        with_groups.point_groups();
        EXPECT_EQ(first_new_order_field_over_limit(with_groups.order, environment_limits()).fix_name, "NoUnderlyings");
    }
}

TEST(OrderFieldChecksTest, ALengthOverItsLimitIsDescribedAsTheGatewaysDescribeAClOrdID) {
    OrderWithGroups with_groups;
    const std::string text(257, 'T');
    with_groups.order.text = text;
    const FieldOverLimit over = first_new_order_field_over_limit(with_groups.order, environment_limits());
    EXPECT_EQ(describe(over), "Text exceeds maximum length of 256");
    char buffer[field_over_limit_text_capacity];
    EXPECT_EQ(describe_field_over_limit(over, over.binary_name, buffer, sizeof(buffer)), "text exceeds maximum length of 256");
}

TEST(OrderFieldChecksTest, TheBinaryGatewaysDecodedOrderIsCheckedByTheSameRules) {
    pubsub_itc_fw_app::PartyIDsView parties[17]{};
    pubsub_itc_fw_app::NewOrderSingleView order{};
    order.no_party_i_ds = ListView<pubsub_itc_fw_app::PartyIDsView>{parties, 17};
    const FieldOverLimit over = first_new_order_field_over_limit(order, environment_limits());
    EXPECT_EQ(over.binary_name, "no_party_i_ds");
    EXPECT_EQ(over.found, 17u);
}

TEST(OrderFieldChecksTest, ACancelsAccountAndTextAreChecked) {
    pubsub_itc_fw_app::OrderCancelRequestView request{};
    request.account = "ACCOUNT-1";
    request.text = "short";
    EXPECT_FALSE(first_cancel_field_over_limit(request, environment_limits()).exists());
    const std::string long_account(33, 'A');
    request.account = long_account;
    EXPECT_EQ(first_cancel_field_over_limit(request, environment_limits()).fix_name, "Account");
    request.account = "ACCOUNT-1";
    const std::string long_text(257, 'T');
    request.text = long_text;
    EXPECT_EQ(first_cancel_field_over_limit(request, environment_limits()).fix_name, "Text");
}

TEST(OrderFieldChecksTest, TheEnvironmentsLimitsAreAccepted) {
    EXPECT_EQ(largest_order_problem(environment_limits(), environment_symbol_length, environment_order_qty_length), "");
}

TEST(OrderFieldChecksTest, LimitsThatAllowTooLongAFieldAreRefused) {
    OrderFieldLimits limits = environment_limits();
    limits.max_text_length = fix_order_limits::max_order_message_bytes;
    const std::string problem = largest_order_problem(limits, environment_symbol_length, environment_order_qty_length);
    EXPECT_NE(problem.find("an order message of"), std::string::npos) << problem;
}

TEST(OrderFieldChecksTest, LimitsThatAllowTooManyEntriesAreRefused) {
    OrderFieldLimits limits = environment_limits();
    limits.max_party_entries = 2500;
    EXPECT_FALSE(largest_order_problem(limits, environment_symbol_length, environment_order_qty_length).empty());
}

TEST(OrderFieldChecksTest, TheReportIsMeasuredAndNotOnlyTheOrder) {
    // Group entries take more room in a FIX execution report than in the order message: every field gains its tag, the
    // '=' and the separator. Limits where the order fits and the report does not must still be refused, for the report.
    OrderFieldLimits limits = environment_limits();
    limits.max_party_entries = 32;
    limits.max_party_sub_id_entries = 16;
    limits.max_party_sub_id_length = 1;
    limits.max_party_id_length = 1;
    const std::string problem = largest_order_problem(limits, environment_symbol_length, environment_order_qty_length);
    EXPECT_NE(problem.find("a FIX execution report"), std::string::npos) << problem;
}

} // namespaces

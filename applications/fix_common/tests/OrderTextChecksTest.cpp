// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <cstddef>
#include <string>
#include <string_view>
#include <vector>

#include <gtest/gtest.h>

#include <fix_orders.hpp>
#include <pubsub_itc_fw/SimpleSpan.hpp>

#include "OrderTextChecks.hpp"

namespace fix_common::tests {

namespace {

using pubsub_itc_fw_app::ListView;

/// The letter e with an acute accent in Latin-1, which on its own is not UTF-8.
constexpr std::string_view latin_1_text = "caf\xE9";

} // namespaces

TEST(OrderTextChecksTest, ValidTextPasses) {
    const std::string_view valid[] = {
        "",
        "a",
        "exactly8",
        "plain text longer than eight bytes",
        "caf\xC3\xA9",
        "\xE2\x82\xAC 100",
        "\xE9\xA6\x99\xE6\xB8\xAF",
        "\xF0\x9F\x99\x82",
        "\xF4\x8F\xBF\xBF",
    };
    for (const std::string_view text : valid) {
        EXPECT_TRUE(is_valid_utf8(text)) << text;
    }
}

TEST(OrderTextChecksTest, AnInvalidByteIsFoundWhereverItIs) {
    // The check looks at eight bytes at a time while it can, so the invalid byte is tried in every place in and around them.
    for (size_t length = 1; length <= 24; ++length) {
        for (size_t position = 0; position < length; ++position) {
            std::string text(length, 'a');
            text[position] = '\xE9';
            EXPECT_FALSE(is_valid_utf8(text)) << "length " << length << ", position " << position;
        }
    }
}

TEST(OrderTextChecksTest, ACharacterCutShortAtTheEndIsInvalid) {
    for (const std::string_view character : {std::string_view("\xC3\xA9"), std::string_view("\xE2\x82\xAC"), std::string_view("\xF0\x9F\x99\x82")}) {
        for (size_t kept = 1; kept < character.size(); ++kept) {
            // The rest of the character follows the text in memory, so a check that reads past the end of the text finds it valid.
            const std::string whole = "seven c" + std::string(character);
            EXPECT_FALSE(is_valid_utf8(std::string_view(whole).substr(0, 7 + kept)));
        }
    }
}

TEST(OrderTextChecksTest, AsManyByteSequencesAreValidAsUnicodeHasCharacters) {
    // Unicode has 128 characters written in one byte, 1,920 in two, 61,440 in three (leaving out the 2,048 surrogates) and
    // 1,048,576 in four. Counting the valid sequences among all there are finds any rule that allows too many or too few.
    const size_t one_byte = 128;
    const size_t two_bytes = 1920;
    const size_t three_bytes = 61'440;

    std::string text(2, '\0');
    size_t valid = 0;
    for (int value = 0; value < (1 << 16); ++value) {
        text[0] = static_cast<char>(value >> 8);
        text[1] = static_cast<char>(value);
        valid += is_valid_utf8(text) ? 1 : 0;
    }
    EXPECT_EQ(valid, two_bytes + one_byte * one_byte);

    text.resize(3);
    valid = 0;
    for (int value = 0; value < (1 << 24); ++value) {
        text[0] = static_cast<char>(value >> 16);
        text[1] = static_cast<char>(value >> 8);
        text[2] = static_cast<char>(value);
        valid += is_valid_utf8(text) ? 1 : 0;
    }
    EXPECT_EQ(valid, three_bytes + 2 * one_byte * two_bytes + one_byte * one_byte * one_byte);

    // Four bytes, the first from 0xF0 up. Of the 64 values the last may have, only the lowest and highest are tried, and the
    // value on each side of them, which are invalid.
    text.resize(4);
    valid = 0;
    for (int value = 0xF0'0000; value < (1 << 24); ++value) {
        text[0] = static_cast<char>(value >> 16);
        text[1] = static_cast<char>(value >> 8);
        text[2] = static_cast<char>(value);
        for (const char last : {'\x7F', '\x80', '\xBF', '\xC0'}) {
            text[3] = last;
            valid += is_valid_utf8(text) ? 1 : 0;
        }
    }
    EXPECT_EQ(valid, size_t{1'048'576} / 64 * 2);
}

TEST(OrderTextChecksTest, EachTextFieldOfAnOrderIsChecked) {
    struct OrderWithGroups {
        std::vector<pubsub_itc_fw_app::PartySubIDs> sub_ids{1};
        std::vector<pubsub_itc_fw_app::PartyIDs> parties{1};
        std::vector<pubsub_itc_fw_app::Underlyings> underlyings{1};
        pubsub_itc_fw_app::NewOrderSingle order{};
    };
    struct Case {
        std::string_view fix_name;
        std::string_view binary_name;
        std::string_view& (*field)(OrderWithGroups&);
    };
    const Case cases[] = {
        {"ClOrdID", "cl_ord_id", [](OrderWithGroups& o) -> std::string_view& { return o.order.cl_ord_id; }},
        {"Symbol", "symbol", [](OrderWithGroups& o) -> std::string_view& { return o.order.symbol; }},
        {"SecurityID", "security_id", [](OrderWithGroups& o) -> std::string_view& { return o.order.security_id; }},
        {"SecurityIDSource", "security_id_source", [](OrderWithGroups& o) -> std::string_view& { return o.order.security_id_source; }},
        {"Account", "account", [](OrderWithGroups& o) -> std::string_view& { return o.order.account; }},
        {"ExDestination", "ex_destination", [](OrderWithGroups& o) -> std::string_view& { return o.order.ex_destination; }},
        {"ExecInst", "exec_inst", [](OrderWithGroups& o) -> std::string_view& { return o.order.exec_inst; }},
        {"Text", "text", [](OrderWithGroups& o) -> std::string_view& { return o.order.text; }},
        {"PartyID", "party_id", [](OrderWithGroups& o) -> std::string_view& { return o.parties[0].party_id; }},
        {"PartySubID", "party_sub_id", [](OrderWithGroups& o) -> std::string_view& { return o.sub_ids[0].party_sub_id; }},
        {"UnderlyingSymbol", "underlying_symbol", [](OrderWithGroups& o) -> std::string_view& { return o.underlyings[0].underlying_symbol; }},
        {"UnderlyingSecurityID", "underlying_security_id", [](OrderWithGroups& o) -> std::string_view& { return o.underlyings[0].underlying_security_id; }},
    };
    for (const Case& test_case : cases) {
        OrderWithGroups with_groups;
        with_groups.parties[0].no_party_sub_i_ds = ListView<pubsub_itc_fw_app::PartySubIDs>{with_groups.sub_ids.data(), with_groups.sub_ids.size()};
        with_groups.order.no_party_i_ds = ListView<pubsub_itc_fw_app::PartyIDs>{with_groups.parties.data(), with_groups.parties.size()};
        with_groups.order.no_underlyings = ListView<pubsub_itc_fw_app::Underlyings>{with_groups.underlyings.data(), with_groups.underlyings.size()};
        EXPECT_FALSE(first_new_order_field_not_utf8(with_groups.order).exists());
        test_case.field(with_groups) = latin_1_text;
        const FieldNotUtf8 found = first_new_order_field_not_utf8(with_groups.order);
        EXPECT_EQ(found.fix_name, test_case.fix_name);
        EXPECT_EQ(found.binary_name, test_case.binary_name);
    }
}

TEST(OrderTextChecksTest, EachTextFieldOfACancelIsChecked) {
    struct Case {
        std::string_view fix_name;
        std::string_view pubsub_itc_fw_app::OrderCancelRequest::*field;
    };
    const Case cases[] = {
        {"ClOrdID", &pubsub_itc_fw_app::OrderCancelRequest::cl_ord_id}, {"OrigClOrdID", &pubsub_itc_fw_app::OrderCancelRequest::orig_cl_ord_id},
        {"Symbol", &pubsub_itc_fw_app::OrderCancelRequest::symbol},     {"Account", &pubsub_itc_fw_app::OrderCancelRequest::account},
        {"Text", &pubsub_itc_fw_app::OrderCancelRequest::text},
    };
    for (const Case& test_case : cases) {
        pubsub_itc_fw_app::OrderCancelRequest request{};
        EXPECT_FALSE(first_cancel_field_not_utf8(request).exists());
        request.*test_case.field = latin_1_text;
        EXPECT_EQ(first_cancel_field_not_utf8(request).fix_name, test_case.fix_name);
    }
}

TEST(OrderTextChecksTest, TheReasonNamesTheField) {
    char buffer[64];
    EXPECT_EQ(describe_field_not_utf8("Text", buffer), "Text is not valid UTF-8");
    EXPECT_EQ(describe_field_not_utf8("Text", pubsub_itc_fw::SimpleSpan<char>(buffer).first(4)), "Text");
}

} // namespaces

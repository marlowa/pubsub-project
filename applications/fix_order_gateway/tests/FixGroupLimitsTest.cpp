// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <cstddef>
#include <string>

#include <gtest/gtest.h>

#include <fix_codec/FixMessageReader.hpp>

#include "FixGroupExtractor.hpp"
#include "OrderFieldChecks.hpp"
#include "OrderFieldLimits.hpp"

namespace fix_order_gateway::tests {

namespace {

/// A NewOrderSingle as a member sends it, with @p parties party entries, each with @p sub_ids sub-IDs, and
/// @p underlyings underlying entries; its BodyLength and CheckSum correct.
std::string new_order(int parties, int sub_ids, int underlyings) {
    std::string body = "35=D\x01"
                       "49=MEMBER\x01"
                       "56=GATEWAY\x01"
                       "34=2\x01"
                       "52=20261209-12:00:00.000\x01"
                       "11=ORDER-1\x01"
                       "55=BHP\x01"
                       "54=1\x01"
                       "60=20261209-12:00:00.000\x01"
                       "38=100\x01"
                       "40=2\x01"
                       "44=10\x01";
    if (parties > 0) {
        body += "453=" + std::to_string(parties) + "\x01";
        for (int party = 0; party < parties; ++party) {
            body += "448=P" + std::to_string(party) +
                    "\x01"
                    "447=D\x01"
                    "452=3\x01";
            if (sub_ids > 0) {
                body += "802=" + std::to_string(sub_ids) + "\x01";
                for (int sub = 0; sub < sub_ids; ++sub) {
                    body += "523=S" + std::to_string(sub) +
                            "\x01"
                            "803=1\x01";
                }
            }
        }
    }
    if (underlyings > 0) {
        body += "711=" + std::to_string(underlyings) + "\x01";
        for (int underlying = 0; underlying < underlyings; ++underlying) {
            body += "311=U" + std::to_string(underlying) + "\x01";
        }
    }
    std::string message = "8=FIXT.1.1\x01"
                          "9=" +
                          std::to_string(body.size()) + "\x01" + body;
    unsigned sum = 0;
    for (const char c : message) {
        sum += static_cast<unsigned char>(c);
    }
    const unsigned checksum = sum % 256;
    message += "10=" + std::string(checksum < 100 ? "0" : "") + std::string(checksum < 10 ? "0" : "") + std::to_string(checksum) + "\x01";
    return message;
}

fix_common::OrderFieldLimits limits() {
    fix_common::OrderFieldLimits result;
    result.max_party_entries = 16;
    result.max_party_sub_id_entries = 8;
    result.max_underlying_entries = 16;
    return result;
}

fix_common::FieldOverLimit check(const std::string& message) {
    const fix_codec::FixMessageReader reader(message);
    EXPECT_TRUE(reader.is_valid()) << message;
    return first_group_over_limit(reader, limits());
}

} // namespaces

TEST(FixGroupLimitsTest, GroupsAtTheirLimitsPass) {
    EXPECT_FALSE(check(new_order(16, 8, 16)).exists());
    EXPECT_FALSE(check(new_order(0, 0, 0)).exists());
}

TEST(FixGroupLimitsTest, TooManyPartiesAreFoundFromTheCount) {
    const fix_common::FieldOverLimit over = check(new_order(2500, 0, 0));
    EXPECT_EQ(over.fix_name, "NoPartyIDs");
    EXPECT_EQ(over.found, 2500U);
    EXPECT_EQ(over.limit, 16U);
    EXPECT_TRUE(over.is_group);
}

TEST(FixGroupLimitsTest, TooManySubIdsInAnyPartyAreFound) {
    EXPECT_EQ(check(new_order(2, 9, 0)).fix_name, "NoPartySubIDs");
}

TEST(FixGroupLimitsTest, TooManyUnderlyingsAreFound) {
    EXPECT_EQ(check(new_order(1, 1, 17)).fix_name, "NoUnderlyings");
}

} // namespaces

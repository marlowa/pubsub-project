// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

// Tests for required_value, which gives the value an optional holds and throws PreconditionAssertion when it holds none.

#include <memory>
#include <optional>
#include <string>
#include <type_traits>

#include <gtest/gtest.h>

#include <pubsub_itc_fw/PreconditionAssertion.hpp>
#include <pubsub_itc_fw/RequiredValue.hpp>

namespace {

using pubsub_itc_fw::PreconditionAssertion;
using pubsub_itc_fw::required_value;

TEST(RequiredValueTest, GivesTheValueItselfSoThatAChangeIsMadeToIt) {
    std::optional<int> held{5};
    required_value(held, "the test's number") = 7;
    EXPECT_EQ(held.value_or(0), 7);
}

TEST(RequiredValueTest, GivesTheValueOfAnOptionalThatMayNotBeChanged) {
    const std::optional<std::string> held{"held"};
    static_assert(std::is_same_v<decltype(required_value(held, "the test's text")), const std::string&>, "a reference to the value held, not a copy");
    EXPECT_EQ(required_value(held, "the test's text"), "held");
}

TEST(RequiredValueTest, MovesTheValueOutOfAnOptionalReturnedByAFunction) {
    const auto make = [] { return std::optional<std::unique_ptr<int>>{std::make_unique<int>(9)}; };
    const std::unique_ptr<int> value = required_value(make(), "the test's pointer");
    ASSERT_NE(value, nullptr);
    EXPECT_EQ(*value, 9);
}

TEST(RequiredValueTest, AnEmptyOptionalIsRefusedWithAMessageNamingWhatWasRequired) {
    std::optional<int> empty;
    try {
        static_cast<void>(required_value(empty, "RequiredValueTest: the number"));
        FAIL() << "an empty optional was not refused";
    } catch (const PreconditionAssertion& refusal) {
        EXPECT_NE(std::string(refusal.what()).find("RequiredValueTest: the number is required here and is not there"), std::string::npos) << refusal.what();
    }
}

TEST(RequiredValueTest, AnEmptyOptionalThatMayNotBeChangedIsRefused) {
    const std::optional<int> empty;
    EXPECT_THROW(static_cast<void>(required_value(empty, "the test's number")), PreconditionAssertion); // NOLINT(cppcoreguidelines-avoid-goto,hicpp-avoid-goto)
}

TEST(RequiredValueTest, AnEmptyOptionalReturnedByAFunctionIsRefused) {
    const auto make = [] { return std::optional<int>{}; };
    EXPECT_THROW(static_cast<void>(required_value(make(), "the test's number")),
                 PreconditionAssertion); // NOLINT(cppcoreguidelines-avoid-goto,hicpp-avoid-goto)
}

} // un-named namespace

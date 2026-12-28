// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

// Tests for SimpleSpan's constructors from a C array and from std::array: the span must hold the array's own first element
// and its own length, so that a function given the span cannot be told a wrong size.

#include <array>
#include <cstddef>
#include <type_traits>
#include <vector>

#include <gtest/gtest.h>

#include <pubsub_itc_fw/SimpleSpan.hpp>

namespace {

using pubsub_itc_fw::SimpleSpan;

TEST(SimpleSpanTest, ACArrayGivesItsFirstElementAndItsLength) {
    // NOLINTNEXTLINE(cppcoreguidelines-avoid-c-arrays,hicpp-avoid-c-arrays,modernize-avoid-c-arrays) -- a span made from a C array is what is tested
    char buffer[24]{};
    const SimpleSpan<char> span(buffer);
    EXPECT_EQ(span.data(), &buffer[0]);
    EXPECT_EQ(span.size(), sizeof(buffer));
}

TEST(SimpleSpanTest, AStdArrayGivesItsFirstElementAndItsLength) {
    std::array<int, 5> values{1, 2, 3, 4, 5};
    const SimpleSpan<int> span(values);
    EXPECT_EQ(span.data(), values.data());
    EXPECT_EQ(span.size(), values.size());
    span[2] = 30;
    EXPECT_EQ(values[2], 30) << "the span is a view of the array, not a copy";
}

TEST(SimpleSpanTest, AConstStdArrayGivesASpanOfConstElements) {
    const std::array<int, 3> values{7, 8, 9};
    const SimpleSpan<const int> span(values);
    EXPECT_EQ(span.data(), values.data());
    EXPECT_EQ(span.size(), 3U);
    EXPECT_EQ(span.back(), 9);
}

TEST(SimpleSpanTest, TheElementTypeIsDeducedFromEachKindOfArray) {
    // NOLINTNEXTLINE(cppcoreguidelines-avoid-c-arrays,hicpp-avoid-c-arrays,modernize-avoid-c-arrays) -- a span made from a C array is what is tested
    char buffer[8]{};
    std::array<int, 2> values{};
    const std::array<int, 2> constant_values{};
    std::vector<int> vector_values(4);
    // Each array is changed, so that each is one a span of modifiable elements can be made from.
    buffer[0] = 'a';
    values[0] = 1;
    static_assert(std::is_same_v<decltype(SimpleSpan(buffer)), SimpleSpan<char>>);
    static_assert(std::is_same_v<decltype(SimpleSpan(values)), SimpleSpan<int>>);
    static_assert(std::is_same_v<decltype(SimpleSpan(constant_values)), SimpleSpan<const int>>);
    static_assert(std::is_same_v<decltype(SimpleSpan(vector_values)), SimpleSpan<int>>);
    EXPECT_EQ(SimpleSpan(buffer).front(), 'a');
    EXPECT_EQ(SimpleSpan(values).front(), 1);
    EXPECT_EQ(SimpleSpan(vector_values).size(), 4U);
}

// A function that takes a span is given the array itself, so the length it sees is the array's.
size_t length_seen(SimpleSpan<char> buffer) {
    return buffer.size();
}

TEST(SimpleSpanTest, AnArrayPassedWhereASpanIsTakenCarriesItsLength) {
    // NOLINTNEXTLINE(cppcoreguidelines-avoid-c-arrays,hicpp-avoid-c-arrays,modernize-avoid-c-arrays) -- a span made from a C array is what is tested
    char small[4]{};
    std::array<char, 128> large{};
    EXPECT_EQ(length_seen(small), 4U);
    EXPECT_EQ(length_seen(large), 128U);
}

} // un-named namespace

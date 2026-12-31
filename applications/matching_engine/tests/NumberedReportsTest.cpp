// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <cstddef>
#include <cstdint>
#include <deque>
#include <optional>
#include <random>
#include <string>

#include <gtest/gtest.h>

#include <pubsub_itc_fw/PreconditionAssertion.hpp>

#include "HeldEngineReport.hpp"
#include "NumberedReports.hpp"

namespace matching_engine::tests {

namespace {

HeldEngineReport report_of(const std::string& text, int64_t number, int32_t epoch = 7) {
    HeldEngineReport report;
    report.bytes = reinterpret_cast<const uint8_t*>(text.data());
    report.size = text.size();
    report.report_engine_epoch = epoch;
    report.report_number = number;
    return report;
}

std::string text_at(const NumberedReports& reports, int64_t place) {
    const HeldEngineReport& report = reports.at(place);
    return std::string(reinterpret_cast<const char*>(report.bytes), report.size);
}

} // namespaces

TEST(NumberedReportsTest, AReportIsFoundByItsPositionInTheEnginesReports) {
    NumberedReports reports(10, 1000);
    EXPECT_EQ(reports.first_after(NumberedReports::Position{}), reports.end());
    static_cast<void>(reports.add(report_of("a", 1, 7)));
    static_cast<void>(reports.add(report_of("b", 2, 7)));
    static_cast<void>(reports.add(report_of("c", 1, 9)));
    EXPECT_EQ(reports.first_after(NumberedReports::Position{}), 0);
    EXPECT_EQ(reports.first_after(NumberedReports::Position{7, 1}), 1);
    EXPECT_EQ(reports.first_after(NumberedReports::Position{7, 2}), 2);
    EXPECT_EQ(reports.first_after(NumberedReports::Position{8, 500}), 2);
    EXPECT_EQ(reports.first_after(NumberedReports::Position{9, 1}), 3);
}

TEST(NumberedReportsTest, OnceClearedItHoldsNothingAndPlacesGoOnCounting) {
    NumberedReports reports(1, 1000);
    static_cast<void>(reports.add(report_of("a", 1)));
    static_cast<void>(reports.add(report_of("b", 2)));
    ASSERT_TRUE(reports.last_overwritten().has_value());
    reports.clear();
    EXPECT_EQ(reports.begin(), reports.end());
    EXPECT_FALSE(reports.last_overwritten().has_value());
    EXPECT_EQ(reports.add(report_of("c", 3)), 2);
}

TEST(NumberedReportsTest, AReportLargerThanTheStoreIsRefused) {
    NumberedReports reports(10, 4);
    EXPECT_THROW(static_cast<void>(reports.add(report_of("five!", 1))), pubsub_itc_fw::PreconditionAssertion);
}

// Reports of every size, round and round a small store, compared with a plain list: what is kept is always the latest ones,
// whole, and never fewer than fit in half the bytes.
TEST(NumberedReportsTest, WhateverTheSizesTheLatestReportsAreKeptWhole) {
    constexpr int64_t most_reports = 12;
    constexpr int64_t most_bytes = 200;
    for (uint32_t seed = 1; seed <= 50; ++seed) {
        std::mt19937 random(seed);
        NumberedReports reports(most_reports, most_bytes);
        std::deque<std::string> texts;
        for (int64_t number = 1; number <= 2000; ++number) {
            texts.emplace_back(1 + random() % 60, static_cast<char>('a' + number % 26));
            const int64_t place = reports.add(report_of(texts.back(), number));
            ASSERT_EQ(place, number - 1);
            const int64_t kept = reports.end() - reports.begin();
            ASSERT_LE(kept, most_reports);
            size_t bytes_of_latest = 0;
            for (int64_t index = 0; index < static_cast<int64_t>(texts.size()) && index < most_reports; ++index) {
                const std::string& text = texts[texts.size() - 1 - static_cast<size_t>(index)];
                bytes_of_latest += text.size();
                if (index < kept) {
                    ASSERT_EQ(text_at(reports, place - index), text) << "seed " << seed << " number " << number;
                } else {
                    ASSERT_GT(bytes_of_latest, static_cast<size_t>(most_bytes / 2)) << "overwritten although there was room for it";
                }
            }
            if (reports.begin() > 0) {
                const std::optional<NumberedReports::Position>& last_overwritten = reports.last_overwritten();
                ASSERT_TRUE(last_overwritten.has_value());
                ASSERT_EQ(last_overwritten.value_or(NumberedReports::Position{}).number, reports.begin());
            }
        }
    }
}

} // namespaces

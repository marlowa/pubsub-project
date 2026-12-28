// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include <gtest/gtest.h>

#include <pubsub_itc_fw/FwLogLevel.hpp>
#include <pubsub_itc_fw/QuillLogger.hpp>

#include "EngineReportPosition.hpp"
#include "KeptReports.hpp"

namespace sequencer::tests {

namespace {

using Clock = KeptReports::Clock;
using std::chrono::milliseconds;

constexpr Clock::duration lease_period = milliseconds{3000};
constexpr Clock::duration drift_allowance = milliseconds{250};

// What KeptReports asks the thread to do.
struct RecordingLinks : public KeptReportsLinksInterface {
    void forward_kept_report(int64_t execution_report_seq_no, const uint8_t* /*bytes*/, size_t /*size*/) override {
        forwarded.push_back(execution_report_seq_no);
    }
    void kept_reports_lost(int64_t total) override {
        lost = total;
    }
    void kept_reports_forwarded(int64_t discarded, int64_t count, int64_t /*bytes*/) override {
        discarded_as_forwarded = discarded;
        forwarded_count = count;
    }
    std::vector<int64_t> forwarded;
    int64_t lost{0};
    int64_t discarded_as_forwarded{-1};
    int64_t forwarded_count{-1};
};

class KeptReportsTest : public ::testing::Test {
  protected:
    void SetUp() override {
        kept_ = std::make_unique<KeptReports>(lease_period, drift_allowance, links_, logger_);
    }

    void keep(int64_t execution_report_seq_no, Clock::time_point at, std::optional<EngineReportPosition> position = std::nullopt) {
        const std::string bytes = "report-" + std::to_string(execution_report_seq_no);
        kept_->keep(execution_report_seq_no, reinterpret_cast<const uint8_t*>(bytes.data()), bytes.size(), position, at);
    }

    static int64_t ns(milliseconds value) {
        return std::chrono::duration_cast<std::chrono::nanoseconds>(value).count();
    }

    std::vector<std::string> log_;
    pubsub_itc_fw::QuillLogger logger_{pubsub_itc_fw::FwLogLevel::Info, [this](const std::string& line) { log_.push_back(line); }};
    RecordingLinks links_;
    std::unique_ptr<KeptReports> kept_;
    const Clock::time_point start_ = Clock::now();
};

} // namespaces

TEST_F(KeptReportsTest, EveryKeptReportIsForwardedOnTakingTheLead) {
    keep(1, start_);
    keep(2, start_);
    kept_->forward_all();
    EXPECT_EQ(links_.forwarded, (std::vector<int64_t>{1, 2}));
    EXPECT_EQ(links_.forwarded_count, 2);
    EXPECT_EQ(links_.discarded_as_forwarded, 0);
    EXPECT_EQ(kept_->count(), 0U);
}

TEST_F(KeptReportsTest, AReportFromBeforeTheLeaseTheLeaderWasLastGrantedIsNotNeeded) {
    keep(1, start_);
    keep(3, start_ + milliseconds{5});
    keep(2, start_ + milliseconds{3300});
    kept_->granted_lease_to_leader(start_ + lease_period + drift_allowance + milliseconds{1});
    kept_->forward_all();
    EXPECT_EQ(links_.forwarded, (std::vector<int64_t>{3, 2}))
        << "the leader forwarded everything it received a lease period and the drift allowance before the grant, and only that";
}

TEST_F(KeptReportsTest, AReportThatSaysWhereItStandsIsNotDiscardedByAge) {
    keep(1, start_, EngineReportPosition{1, 1});
    keep(2, start_ + milliseconds{3300}, EngineReportPosition{1, 2});
    kept_->granted_lease_to_leader(start_ + lease_period + drift_allowance + milliseconds{1});
    kept_->forward_all();
    EXPECT_EQ(links_.forwarded, (std::vector<int64_t>{1, 2}))
        << "the leader may have held the first back for a gateway with no connection, and its records never said it forwarded it";
    EXPECT_EQ(links_.discarded_as_forwarded, 0);
}

TEST_F(KeptReportsTest, ReportsDoNotAgeAgainstTheClockOnlyAgainstGrants) {
    keep(1, start_);
    kept_->forward_all();
    EXPECT_EQ(links_.forwarded, (std::vector<int64_t>{1})) << "no grant yet, so every report may be needed";
}

TEST_F(KeptReportsTest, AReportTheLeaderSaidItForwardedIsDiscardedAfterTheDelay) {
    keep(1, start_, EngineReportPosition{1, 5});
    keep(2, start_, EngineReportPosition{1, 6});
    kept_->leader_record_written(ns(milliseconds{1000}), EngineReportPosition{1, 5});
    kept_->leader_record_written(ns(milliseconds{1050}), std::nullopt);
    kept_->discard_those_the_leader_forwarded();
    EXPECT_EQ(kept_->count(), 2U) << "the record is not yet reports_forwarded_delay older than the latest";
    kept_->leader_record_written(ns(milliseconds{1100}), std::nullopt);
    kept_->discard_those_the_leader_forwarded();
    EXPECT_EQ(kept_->count(), 1U);
    kept_->forward_all();
    EXPECT_EQ(links_.forwarded, (std::vector<int64_t>{2}));
    EXPECT_EQ(links_.discarded_as_forwarded, 1);
}

TEST_F(KeptReportsTest, TheNewestSampleOldEnoughIsTheOneThatApplies) {
    keep(1, start_, EngineReportPosition{1, 5});
    keep(2, start_, EngineReportPosition{1, 6});
    keep(3, start_, EngineReportPosition{1, 7});
    kept_->leader_record_written(ns(milliseconds{1000}), EngineReportPosition{1, 5});
    kept_->leader_record_written(ns(milliseconds{1010}), EngineReportPosition{1, 6});
    kept_->leader_record_written(ns(milliseconds{1150}), EngineReportPosition{1, 7});
    kept_->discard_those_the_leader_forwarded();
    EXPECT_EQ(kept_->count(), 1U) << "through 6, written 140 ms before the latest; through 7 is too recent";
}

// At a high rate the leader's position moves with almost every record, many thousands of times in reports_forwarded_delay.
TEST_F(KeptReportsTest, WhatTheLeaderForwardedIsDiscardedHoweverOftenItsPositionMoves) {
    constexpr int64_t reports = 30'000;
    constexpr int64_t between_records_ns = 10'000; // 100,000 records a second, so 300 ms of them
    for (int64_t number = 1; number <= reports; ++number) {
        keep(number, start_, EngineReportPosition{1, number});
        kept_->leader_record_written(ns(milliseconds{1000}) + (number * between_records_ns), EngineReportPosition{1, number});
    }
    kept_->discard_those_the_leader_forwarded();
    // Forwarded in the last 100 ms, and so perhaps still in the leader's send buffers: 10,000 reports.
    EXPECT_GE(kept_->count(), 10'000U) << "a report was discarded sooner than reports_forwarded_delay after the leader forwarded it";
    EXPECT_LE(kept_->count(), 10'200U) << "reports the leader forwarded long enough ago were kept, and would be sent to their members again";
}

// A burst of orders stops, and the leader's next record comes half a second later: by then the whole burst was forwarded long ago.
TEST_F(KeptReportsTest, TheEndOfABurstIsDiscardedAtTheNextRecordHoweverMuchLaterItComes) {
    constexpr int64_t reports = 1000;
    for (int64_t number = 1; number <= reports; ++number) {
        keep(number, start_, EngineReportPosition{1, number});
        kept_->leader_record_written(ns(milliseconds{1000}) + (number * 10'000), EngineReportPosition{1, number});
    }
    keep(reports + 1, start_, EngineReportPosition{1, reports + 1});
    kept_->leader_record_written(ns(milliseconds{1500}), EngineReportPosition{1, reports + 1});
    kept_->discard_those_the_leader_forwarded();
    EXPECT_EQ(kept_->count(), 1U) << "only the report forwarded with the latest record may still be on its way";
}

// The clocks of two leaders can differ, so the first records of a new leader can seem older than the last of the old one.
TEST_F(KeptReportsTest, APositionFromALeaderWhoseClockIsBehindIsStillNoted) {
    keep(1, start_, EngineReportPosition{1, 5});
    keep(2, start_, EngineReportPosition{1, 6});
    kept_->leader_record_written(ns(milliseconds{5000}), EngineReportPosition{1, 5});
    kept_->leader_record_written(ns(milliseconds{4000}), EngineReportPosition{1, 6});
    kept_->leader_record_written(ns(milliseconds{5100}), std::nullopt);
    kept_->discard_those_the_leader_forwarded();
    EXPECT_EQ(kept_->count(), 0U);
}

TEST_F(KeptReportsTest, TheTimerDiscardsOnceAnInterval) {
    keep(1, start_, EngineReportPosition{1, 5});
    kept_->leader_record_written(ns(milliseconds{1000}), EngineReportPosition{1, 5});
    kept_->leader_record_written(ns(milliseconds{1200}), std::nullopt);
    kept_->tick(start_);
    EXPECT_EQ(kept_->count(), 0U);
    keep(2, start_, EngineReportPosition{1, 5});
    kept_->tick(start_ + milliseconds{500});
    EXPECT_EQ(kept_->count(), 1U) << "not yet a discard interval since the last";
    kept_->tick(start_ + KeptReports::discard_interval);
    EXPECT_EQ(kept_->count(), 0U);
}

// A run of reports lost to a full store is said twice, when it begins and once a discard interval has passed with none
// lost, with how many were lost, not once for each report: a flood of reports once wrote one Warning for each of 24,098
// (BUG-0256).
TEST_F(KeptReportsTest, ARunOfReportsLostIsSaidWhenItBeginsAndWhenItEndsNotForEachReport) {
    const auto says = [this](const std::string& words) {
        logger_.flush();
        return std::count_if(log_.begin(), log_.end(), [&words](const std::string& line) { return line.find(words) != std::string::npos; });
    };
    for (size_t index = 0; index < KeptReports::capacity_reports + 1000; ++index) {
        keep(static_cast<int64_t>(index), start_, EngineReportPosition{1, static_cast<int64_t>(index)});
    }
    EXPECT_EQ(links_.lost, 1000);
    EXPECT_EQ(says("reports still needed are being overwritten"), 1);

    // An interval in which reports were lost does not end the run; the next, with none lost, does.
    kept_->tick(start_ + KeptReports::discard_interval);
    EXPECT_EQ(says("no kept report has been overwritten for a second"), 0);
    kept_->tick(start_ + 2 * KeptReports::discard_interval);
    EXPECT_EQ(says("no kept report has been overwritten for a second -- 1000 report(s) still needed were overwritten"), 1);
    kept_->tick(start_ + 3 * KeptReports::discard_interval);
    EXPECT_EQ(says("no kept report has been overwritten for a second"), 1) << "said once";
}

// A full store first discards the reports the leader's records say it forwarded, and overwrites, and counts as lost, only
// those still needed, without waiting for the timer: in a flood, more reports than the store holds arrive between two
// ticks (BUG-0256).
TEST_F(KeptReportsTest, AFullStoreDiscardsWhatTheLeaderForwardedBeforeOverwritingAnything) {
    const auto capacity = static_cast<int64_t>(KeptReports::capacity_reports);
    for (int64_t index = 0; index < capacity; ++index) {
        keep(index, start_, EngineReportPosition{1, index});
    }
    // The leader says it forwarded the first half, in a record written more than the delay before its latest.
    kept_->leader_record_written(ns(milliseconds{1000}), EngineReportPosition{1, capacity / 2 - 1});
    kept_->leader_record_written(ns(milliseconds{1200}), std::nullopt);
    for (int64_t index = capacity; index < capacity + 1000; ++index) {
        keep(index, start_, EngineReportPosition{1, index});
    }
    EXPECT_EQ(links_.lost, 0) << "every report overwritten would have been one the leader forwarded";
    EXPECT_EQ(kept_->lost(), 0U);
    EXPECT_EQ(kept_->count(), static_cast<size_t>(capacity / 2 + 1000));

    // Once those are gone, a report still needed is overwritten, and counted.
    for (int64_t index = capacity + 1000; index < capacity + capacity / 2 + 1; ++index) {
        keep(index, start_, EngineReportPosition{1, index});
    }
    EXPECT_EQ(kept_->lost(), 1U);
}

TEST_F(KeptReportsTest, AReportLostToAFullStoreIsCounted) {
    for (size_t index = 0; index <= KeptReports::capacity_reports; ++index) {
        keep(static_cast<int64_t>(index), start_);
    }
    EXPECT_EQ(links_.lost, 1);
    EXPECT_EQ(kept_->lost(), 1U);
}

} // namespaces

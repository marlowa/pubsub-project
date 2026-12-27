// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include <gtest/gtest.h>

#include <leader_follower.hpp>
#include <pubsub_itc_fw/ConnectionID.hpp>
#include <pubsub_itc_fw/FwLogLevel.hpp>
#include <pubsub_itc_fw/QuillLogger.hpp>

#include "EngineReportPosition.hpp"
#include "TradingHaltState.hpp"
#include "TradingPhaseRequests.hpp"
#include "TradingPhaseState.hpp"
#include "TradingScheduleState.hpp"

namespace sequencer::tests {

namespace {

using Outcome = pubsub_itc_fw_app::TradingPhaseOutcome;
using Phase = pubsub_itc_fw_app::TradingPhase;
using EventReason = pubsub_itc_fw_app::TechnicalEventReason;
using ScheduleOutcome = pubsub_itc_fw_app::TradingScheduleOutcome;

constexpr int32_t today = 20'261'116;

// The facts TradingPhaseRequests decides from, and every TechnicalEvent and TradingSchedule written and answer sent, in
// order. Writing either notes it, as the sequencer notes every record it writes.
struct RecordingLinks : public TradingPhaseRequestsLinksInterface {
    [[nodiscard]] bool leading() const override {
        return is_leading;
    }
    [[nodiscard]] int32_t trading_day_started_for() const override {
        return started_for;
    }
    [[nodiscard]] const TradingPhaseState& trading_phase() const override {
        return phase;
    }
    [[nodiscard]] const TradingScheduleState& trading_schedule() const override {
        return schedule;
    }
    [[nodiscard]] const TradingHaltState& trading_halt() const override {
        return halt;
    }
    [[nodiscard]] int64_t last_seq_no() const override {
        return next - 1;
    }
    [[nodiscard]] int64_t next_seq_no() const override {
        return next;
    }
    [[nodiscard]] std::optional<EngineReportPosition> latest_engine_report_in_wal() const override {
        return reports_in_wal;
    }
    [[nodiscard]] std::optional<int64_t> last_execution_report_seq_no() const override {
        return last_report;
    }
    [[nodiscard]] bool an_engine_takes_orders() const override {
        return engine_takes_orders;
    }
    void ask_engine_position() override {
        ++engine_asked;
    }
    [[nodiscard]] std::optional<int64_t> follower_sequencer_holds_through() const override {
        return follower_holds;
    }
    void ask_publishers_what_they_hold(int64_t wanted_through) override {
        publishers_asked.push_back(wanted_through);
    }
    bool write_technical_event(const pubsub_itc_fw_app::TechnicalEvent& event) override {
        if (cannot_write) {
            return false;
        }
        written.push_back(event);
        phase.note_technical_event(next, event.phase, event.trading_day);
        halt.note_technical_event(next, event.halted, event.reason);
        ++next;
        return true;
    }
    int64_t write_firm_shares_for_the_day(int32_t trading_day) override {
        firm_shares_written_for.push_back(trading_day);
        if (cannot_write_firm_shares) {
            return 0;
        }
        // A number of its own, so that the records the other tests count are numbered as before.
        return 1000;
    }
    bool write_trading_schedule(const pubsub_itc_fw_app::TradingSchedule& record) override {
        if (cannot_write_schedule) {
            return false;
        }
        TradingScheduleState::ScheduleRecord kept{};
        kept.seq_no = next;
        kept.trading_day = record.trading_day;
        kept.operator_name = std::string(record.operator_name);
        for (const pubsub_itc_fw_app::TradingScheduleEntry& entry : record.entries) {
            kept.entries.push_back(ScheduledPhase{entry.phase, entry.earliest_utc_ns});
        }
        schedules_written.push_back(kept);
        schedule.note_schedule(kept);
        ++next;
        return true;
    }
    void answer(const pubsub_itc_fw::ConnectionID& /*connection*/, const pubsub_itc_fw_app::TradingPhaseAnswer& reply) override {
        answers.push_back(reply.outcome);
        last_answer = reply;
    }
    void stop_for_end_of_day(int64_t end_seq_no) override {
        stopped_at.push_back(end_seq_no);
    }
    std::vector<int64_t> stopped_at;
    void answer(const pubsub_itc_fw::ConnectionID& /*connection*/, const pubsub_itc_fw_app::TradingScheduleAnswer& reply) override {
        schedule_answers.push_back(reply.outcome);
        last_schedule_answer = reply;
    }

    bool is_leading{true};
    int32_t started_for{today};
    TradingPhaseState phase;
    TradingScheduleState schedule;
    TradingHaltState halt;
    int64_t next{1};
    bool engine_takes_orders{true};
    int engine_asked{0};
    // Nothing: high availability is off, and there is no follower sequencer.
    std::optional<int64_t> follower_holds;
    std::vector<int64_t> publishers_asked;
    bool cannot_write{false};
    std::vector<int32_t> firm_shares_written_for;
    bool cannot_write_firm_shares{false};
    bool cannot_write_schedule{false};
    std::optional<EngineReportPosition> reports_in_wal;
    // Where the WAL's latest execution report is; nothing when it is not known.
    std::optional<int64_t> last_report{0};
    std::vector<pubsub_itc_fw_app::TechnicalEvent> written;
    std::vector<Outcome> answers;
    pubsub_itc_fw_app::TradingPhaseAnswer last_answer{};
    std::vector<TradingScheduleState::ScheduleRecord> schedules_written;
    std::vector<ScheduleOutcome> schedule_answers;
    pubsub_itc_fw_app::TradingScheduleAnswer last_schedule_answer{};
};

class TradingPhaseRequestsTest : public ::testing::Test {
  protected:
    void SetUp() override {
        requests_ = std::make_unique<TradingPhaseRequests>(links_, logger_, 0, longest_wait_ns);
    }

    // Replaces the requests with ones that wait for @p publishers matching engine publishers at the end of day.
    void waiting_for_publishers(int32_t publishers) {
        requests_ = std::make_unique<TradingPhaseRequests>(links_, logger_, publishers, longest_wait_ns);
    }

    // The venue in the end-of-day begin, entered on request. @return the begin's position.
    int64_t in_the_end_of_day_begin() {
        closed_and_applied();
        ask(Phase::EndOfDayBegin);
        return links_.next - 1;
    }

    // How many lines of the Quill log contain @p words.
    size_t lines_saying(const std::string& words) {
        logger_.flush();
        size_t found = 0;
        for (const std::string& line : log_) {
            found += line.find(words) != std::string::npos ? 1 : 0;
        }
        return found;
    }

    static constexpr int64_t longest_wait_ns = 60'000'000'000;

    // The engine has acted on every command through @p highest_applied, and sent @p reports_sent reports under epoch 3,
    // holding @p held.
    void engine_says(int64_t highest_applied, int64_t reports_sent = 0, int64_t held = 0) {
        requests_->engine_position(highest_applied, TradingPhaseRequests::EngineReports{EngineReportPosition{reports_sent > 0 ? 3 : 0, reports_sent}, held});
    }

    void ask(Phase phase, int32_t trading_day = today) {
        requests_->request(connection_, "alice", trading_day, phase);
    }

    // Asks for the start of day with @p schedule.
    void start_with(const std::vector<ScheduledPhase>& schedule) {
        requests_->request(connection_, "alice", today, Phase::StartOfDay, schedule);
    }

    // Asks for the times that remain to be replaced by @p schedule.
    void replace_schedule(const std::vector<ScheduledPhase>& schedule, int32_t trading_day = today) {
        requests_->schedule_request(connection_, "alice", trading_day, schedule);
    }

    // The venue in the start of day, with the matching engine having acted on it.
    void started_and_applied() {
        ask(Phase::StartOfDay);
        engine_says(links_.next - 1);
    }

    // The venue open: start of day, pre-open and open, each written.
    void opened() {
        started_and_applied();
        ask(Phase::PreOpen);
        ask(Phase::Open);
    }

    // The venue closed, with the matching engine having acted on the close.
    void closed_and_applied() {
        opened();
        ask(Phase::Closed);
        engine_says(links_.next - 1);
    }

    std::vector<std::string> log_;
    pubsub_itc_fw::QuillLogger logger_{pubsub_itc_fw::FwLogLevel::Info, [this](const std::string& line) { log_.push_back(line); }};
    RecordingLinks links_;
    std::unique_ptr<TradingPhaseRequests> requests_;
    const pubsub_itc_fw::ConnectionID connection_{61};
};

} // namespaces

TEST_F(TradingPhaseRequestsTest, TheStartOfDayIsWrittenAsTheFirstRecordOfAnEmptyWal) {
    ask(Phase::StartOfDay);
    ASSERT_EQ(links_.written.size(), 1U);
    EXPECT_EQ(links_.written[0].phase, Phase::StartOfDay);
    EXPECT_EQ(links_.written[0].trading_day, today);
    EXPECT_FALSE(links_.written[0].halted);
    EXPECT_EQ(links_.written[0].reason, EventReason::RequestedByOperator);
    EXPECT_EQ(links_.answers, (std::vector<Outcome>{Outcome::Written}));
    EXPECT_TRUE(links_.last_answer.day_started);
    EXPECT_EQ(links_.last_answer.technical_event_seq_no, 1);
    ASSERT_EQ(links_.schedules_written.size(), 1U) << "the schedule follows the start of day, empty for a day run by hand";
    EXPECT_TRUE(links_.schedules_written[0].entries.empty());
    EXPECT_EQ(links_.last_answer.schedule_seq_no, 2);
}

// docs/availability/the_record_of_commands_never_stops_trading.md, section 5: the day's shares follow the schedule.
TEST_F(TradingPhaseRequestsTest, TheStartOfDayWritesTheFirmsSharesForTheDayAfterItsSchedule) {
    ask(Phase::StartOfDay);
    EXPECT_EQ(links_.firm_shares_written_for, (std::vector<int32_t>{today}));
    EXPECT_EQ(links_.answers, (std::vector<Outcome>{Outcome::Written}));
}

TEST_F(TradingPhaseRequestsTest, AStartOfDayWhoseFirmsSharesAreNotWrittenIsSaidNotToBeWritten) {
    links_.cannot_write_firm_shares = true;
    ask(Phase::StartOfDay);
    EXPECT_EQ(links_.answers, (std::vector<Outcome>{Outcome::NotWritten}));
}

TEST_F(TradingPhaseRequestsTest, AQuestionAboutTheStateIsAnsweredAndWritesNothing) {
    requests_->state_query(connection_, "alice");
    EXPECT_EQ(links_.answers, (std::vector<Outcome>{Outcome::StateOnly}));
    EXPECT_FALSE(links_.last_answer.day_started);
    EXPECT_EQ(links_.next, 1) << "a question writes nothing, not even the start of day";

    closed_and_applied();
    ask(Phase::EndOfDayBegin);
    const int64_t next_before = links_.next;
    requests_->state_query(connection_, "alice");
    EXPECT_EQ(links_.answers.back(), Outcome::StateOnly);
    EXPECT_TRUE(links_.last_answer.day_started);
    EXPECT_EQ(links_.last_answer.trading_day, today);
    EXPECT_EQ(links_.last_answer.phase, Phase::EndOfDayBegin);
    EXPECT_EQ(links_.next, next_before);
}

TEST_F(TradingPhaseRequestsTest, AQuestionAboutTheStateInTheClosedPhaseDoesNotEndTheDay) {
    closed_and_applied();
    const int64_t next_before = links_.next;
    requests_->state_query(connection_, "alice");
    EXPECT_EQ(links_.last_answer.phase, Phase::Closed);
    EXPECT_EQ(links_.next, next_before) << "the end of day is entered only when asked for, or at its time";
}

TEST_F(TradingPhaseRequestsTest, ASequencerThatDoesNotLeadAnswersAQuestionAboutTheStateAsNotLeader) {
    started_and_applied();
    links_.is_leading = false;
    requests_->state_query(connection_, "alice");
    EXPECT_EQ(links_.answers.back(), Outcome::NotLeader);
    EXPECT_TRUE(links_.last_answer.day_started) << "the state it knows from its WAL is given all the same";
}

TEST_F(TradingPhaseRequestsTest, ASequencerThatDoesNotLeadWritesNothing) {
    links_.is_leading = false;
    ask(Phase::StartOfDay);
    EXPECT_TRUE(links_.written.empty());
    EXPECT_EQ(links_.answers, (std::vector<Outcome>{Outcome::NotLeader}));
}

TEST_F(TradingPhaseRequestsTest, ARequestForAnotherTradingDayIsRefused) {
    ask(Phase::StartOfDay, 20'261'117);
    EXPECT_TRUE(links_.written.empty());
    EXPECT_EQ(links_.answers, (std::vector<Outcome>{Outcome::WrongTradingDay}));
}

TEST_F(TradingPhaseRequestsTest, AWalHoldingRecordsButNoStartOfDayIsNotStarted) {
    links_.next = 6;
    ask(Phase::StartOfDay);
    EXPECT_TRUE(links_.written.empty()) << "the start of day must be the first record";
    EXPECT_EQ(links_.answers, (std::vector<Outcome>{Outcome::WrongTradingDay}));
}

TEST_F(TradingPhaseRequestsTest, AskingForTheStartOfDayAgainWritesNothing) {
    ask(Phase::StartOfDay);
    ask(Phase::StartOfDay);
    EXPECT_EQ(links_.written.size(), 1U);
    EXPECT_EQ(links_.answers, (std::vector<Outcome>{Outcome::Written, Outcome::AlreadyInPhase}));
}

TEST_F(TradingPhaseRequestsTest, PreOpenWaitsForTheEngineToHaveActedOnTheStartOfDay) {
    ask(Phase::StartOfDay);
    ask(Phase::PreOpen);
    EXPECT_EQ(links_.written.size(), 1U);
    EXPECT_EQ(links_.answers.back(), Outcome::NotReady);
    EXPECT_EQ(links_.engine_asked, 1) << "the engine is asked how far it has got";
    engine_says(0);
    ask(Phase::PreOpen);
    EXPECT_EQ(links_.answers.back(), Outcome::NotReady) << "it has not reached the start of day";
    engine_says(1);
    ask(Phase::PreOpen);
    EXPECT_EQ(links_.answers.back(), Outcome::Written);
}

TEST_F(TradingPhaseRequestsTest, EveryPhaseIsEnteredOnRequestInOrder) {
    started_and_applied();
    ask(Phase::PreOpen);
    EXPECT_EQ(links_.last_answer.phase, Phase::PreOpen) << "open is not written until it is asked for";
    ask(Phase::Open);
    ask(Phase::Closed);
    engine_says(links_.next - 1);
    ask(Phase::EndOfDayBegin);
    ASSERT_EQ(links_.written.size(), 5U);
    const std::vector<Phase> wanted{Phase::StartOfDay, Phase::PreOpen, Phase::Open, Phase::Closed, Phase::EndOfDayBegin};
    for (size_t index = 0; index < wanted.size(); ++index) {
        EXPECT_EQ(links_.written[index].phase, wanted[index]) << "record " << index + 1;
        EXPECT_EQ(links_.written[index].trading_day, today);
    }
    EXPECT_EQ(links_.answers, (std::vector<Outcome>(5, Outcome::Written)));
    EXPECT_EQ(links_.last_answer.phase, Phase::EndOfDayBegin);
    EXPECT_EQ(links_.last_answer.technical_event_seq_no, 6) << "the start of day, its schedule, and four phases";
}

// The end-of-day begin says where the day's last execution report is in the WAL, and no other technical event does
// (R-0242).
TEST_F(TradingPhaseRequestsTest, TheEndOfDayBeginNamesTheDaysLastExecutionReport) {
    links_.last_report = 4321;
    in_the_end_of_day_begin();
    ASSERT_FALSE(links_.written.empty());
    EXPECT_EQ(links_.written.back().phase, Phase::EndOfDayBegin);
    EXPECT_EQ(links_.written.back().last_execution_report_seq_no, 4321);
    for (size_t index = 0; index + 1 < links_.written.size(); ++index) {
        EXPECT_EQ(links_.written[index].last_execution_report_seq_no, 0) << "record " << index + 1 << ", which is not the begin";
    }
}

// When where the latest report is not known, the begin is not written, and is once it is known again.
TEST_F(TradingPhaseRequestsTest, TheEndOfDayBeginWaitsWhileTheLastExecutionReportIsNotKnown) {
    links_.last_report.reset();
    closed_and_applied();
    const size_t written_before = links_.written.size();
    ask(Phase::EndOfDayBegin);
    EXPECT_EQ(links_.answers.back(), Outcome::NotReady);
    EXPECT_EQ(links_.written.size(), written_before) << "nothing written while the last report is not known";
    links_.last_report = 77;
    ask(Phase::EndOfDayBegin);
    EXPECT_EQ(links_.answers.back(), Outcome::Written);
    ASSERT_EQ(links_.written.size(), written_before + 1);
    EXPECT_EQ(links_.written.back().last_execution_report_seq_no, 77);
}

// A day with no execution report: the begin says 0.
TEST_F(TradingPhaseRequestsTest, TheEndOfDayBeginOfADayWithNoReportSaysZero) {
    in_the_end_of_day_begin();
    ASSERT_FALSE(links_.written.empty());
    EXPECT_EQ(links_.written.back().phase, Phase::EndOfDayBegin);
    EXPECT_EQ(links_.written.back().last_execution_report_seq_no, 0);
}

TEST_F(TradingPhaseRequestsTest, APhaseFurtherAheadThanTheNextIsRefused) {
    started_and_applied();
    ask(Phase::Open);
    ask(Phase::Closed);
    ask(Phase::EndOfDayBegin);
    EXPECT_EQ(links_.written.size(), 1U);
    EXPECT_EQ(links_.answers, (std::vector<Outcome>{Outcome::Written, Outcome::NotNext, Outcome::NotNext, Outcome::NotNext}));
}

TEST_F(TradingPhaseRequestsTest, TheEndOfDayWaitsForTheEngineToHaveActedOnTheClose) {
    opened();
    ask(Phase::Closed);
    const int64_t close_seq_no = links_.next - 1;
    const int asked_before = links_.engine_asked;
    ask(Phase::EndOfDayBegin);
    EXPECT_EQ(links_.answers.back(), Outcome::NotReady);
    EXPECT_EQ(links_.engine_asked, asked_before + 1) << "the engine is asked how far it has got";
    engine_says(close_seq_no - 1);
    ask(Phase::EndOfDayBegin);
    EXPECT_EQ(links_.answers.back(), Outcome::NotReady) << "it has not reached the close";
    engine_says(close_seq_no);
    ask(Phase::EndOfDayBegin);
    EXPECT_EQ(links_.answers.back(), Outcome::Written);
    EXPECT_EQ(links_.written.back().phase, Phase::EndOfDayBegin);
}

// The engine's answer can arrive before the close's reports, which travel on other connections: the end of day waits
// until the WAL holds every report the engine says it sent, and until it holds none unsent.
TEST_F(TradingPhaseRequestsTest, TheEndOfDayWaitsForEveryReportTheEngineSentToBeInTheWal) {
    opened();
    ask(Phase::Closed);
    const int64_t close_seq_no = links_.next - 1;
    engine_says(close_seq_no, 7);
    links_.reports_in_wal = EngineReportPosition{3, 5};
    ask(Phase::EndOfDayBegin);
    EXPECT_EQ(links_.answers.back(), Outcome::NotReady) << "reports 6 and 7 are not yet in the WAL";
    links_.reports_in_wal = EngineReportPosition{3, 7};
    engine_says(close_seq_no, 7, 2);
    ask(Phase::EndOfDayBegin);
    EXPECT_EQ(links_.answers.back(), Outcome::NotReady) << "the engine holds reports not yet sent";
    engine_says(close_seq_no, 7);
    ask(Phase::EndOfDayBegin);
    EXPECT_EQ(links_.answers.back(), Outcome::Written);
}

// Reports numbered under a later epoch of the engine come after every report of an earlier one.
TEST_F(TradingPhaseRequestsTest, AReportInTheWalUnderALaterEpochCoversEveryEarlierOne) {
    opened();
    ask(Phase::Closed);
    engine_says(links_.next - 1, 7);
    links_.reports_in_wal = EngineReportPosition{4, 1};
    ask(Phase::EndOfDayBegin);
    EXPECT_EQ(links_.answers.back(), Outcome::Written);
}

TEST_F(TradingPhaseRequestsTest, WithNoEngineTheVenueDoesNotMoveToTheEndOfDay) {
    opened();
    ask(Phase::Closed);
    links_.engine_takes_orders = false;
    const int asked_before = links_.engine_asked;
    ask(Phase::EndOfDayBegin);
    EXPECT_EQ(links_.answers.back(), Outcome::NotReady);
    EXPECT_EQ(links_.engine_asked, asked_before) << "there is no engine to ask";
}

TEST_F(TradingPhaseRequestsTest, WithNoEngineTheVenueDoesNotMoveToPreOpen) {
    ask(Phase::StartOfDay);
    links_.engine_takes_orders = false;
    ask(Phase::PreOpen);
    EXPECT_EQ(links_.answers.back(), Outcome::NotReady);
    EXPECT_EQ(links_.engine_asked, 0) << "there is no engine to ask";
}

TEST_F(TradingPhaseRequestsTest, AskingForAPhaseAlreadyPassedWritesNothing) {
    closed_and_applied();
    const size_t written_before = links_.written.size();
    links_.answers.clear();
    ask(Phase::StartOfDay);
    ask(Phase::PreOpen);
    ask(Phase::Open);
    ask(Phase::Closed);
    EXPECT_EQ(links_.written.size(), written_before);
    EXPECT_EQ(links_.answers, (std::vector<Outcome>{Outcome::AlreadyPast, Outcome::AlreadyPast, Outcome::AlreadyPast, Outcome::AlreadyInPhase}));
}

TEST_F(TradingPhaseRequestsTest, PreOpenBeforeTheStartOfDayIsNotTheNextPhase) {
    ask(Phase::PreOpen);
    EXPECT_TRUE(links_.written.empty());
    EXPECT_EQ(links_.answers, (std::vector<Outcome>{Outcome::NotNext}));
}

TEST_F(TradingPhaseRequestsTest, TheVenueClosesWhileHaltedByAnOperator) {
    opened();
    links_.halt.note_technical_event(links_.next++, true, EventReason::DeclaredByOperator);
    ask(Phase::Closed);
    EXPECT_EQ(links_.answers.back(), Outcome::Written) << "a halt must not stop the close from cancelling the open orders";
    EXPECT_EQ(links_.written.back().phase, Phase::Closed);
    EXPECT_TRUE(links_.written.back().halted);
}

TEST_F(TradingPhaseRequestsTest, TheVenueDoesNotCloseWhileTheOrdersCannotBeAccountedFor) {
    opened();
    links_.halt.note_technical_event(links_.next++, true, EventReason::CannotAccountForBook);
    const size_t written_before = links_.written.size();
    ask(Phase::Closed);
    EXPECT_EQ(links_.written.size(), written_before);
    EXPECT_EQ(links_.answers.back(), Outcome::NotReady);
}

TEST_F(TradingPhaseRequestsTest, AHaltIsCarriedIntoTheNextPhase) {
    started_and_applied();
    links_.halt.note_technical_event(links_.next++, true, EventReason::DeclaredByOperator);
    ask(Phase::PreOpen);
    ASSERT_EQ(links_.written.size(), 2U);
    EXPECT_TRUE(links_.written[1].halted);
    EXPECT_TRUE(links_.halt.halted());
    const std::optional<TradingHaltState::TechnicalEventRecord> halt = links_.halt.latest();
    if (!halt.has_value()) {
        FAIL() << "the state holds no halt although trading is halted";
    }
    EXPECT_EQ(halt->reason, EventReason::DeclaredByOperator);
}

TEST_F(TradingPhaseRequestsTest, AHaltBecauseTheOrdersCannotBeAccountedForHoldsThePhase) {
    started_and_applied();
    links_.halt.note_technical_event(links_.next++, true, EventReason::CannotAccountForBook);
    ask(Phase::PreOpen);
    EXPECT_EQ(links_.written.size(), 1U);
    EXPECT_EQ(links_.answers.back(), Outcome::NotReady);
}

TEST_F(TradingPhaseRequestsTest, WhatWasKnownOfTheEngineIsForgottenOnLosingTheLead) {
    started_and_applied();
    requests_->stopped_leading();
    ask(Phase::PreOpen);
    EXPECT_EQ(links_.answers.back(), Outcome::NotReady) << "the next engine is asked afresh";
}

TEST_F(TradingPhaseRequestsTest, AnEventThatCannotBeWrittenIsSaidSo) {
    links_.cannot_write = true;
    ask(Phase::StartOfDay);
    EXPECT_EQ(links_.answers, (std::vector<Outcome>{Outcome::NotWritten}));
    EXPECT_FALSE(links_.last_answer.day_started);
}

// ---- The day's schedule ---------------------------------------------------------------------------------------------

TEST_F(TradingPhaseRequestsTest, TheScheduleSentWithTheStartOfDayIsWrittenStraightAfterIt) {
    start_with({{Phase::PreOpen, 1000}, {Phase::Open, 2000}});
    ASSERT_EQ(links_.written.size(), 1U);
    ASSERT_EQ(links_.schedules_written.size(), 1U);
    const TradingScheduleState::ScheduleRecord& schedule = links_.schedules_written[0];
    EXPECT_EQ(schedule.seq_no, 2);
    EXPECT_EQ(schedule.trading_day, today);
    EXPECT_EQ(schedule.operator_name, "alice");
    EXPECT_EQ(schedule.entries, (std::vector<ScheduledPhase>{{Phase::PreOpen, 1000}, {Phase::Open, 2000}}));
    EXPECT_EQ(links_.answers, (std::vector<Outcome>{Outcome::Written}));
    EXPECT_EQ(links_.last_answer.technical_event_seq_no, 1);
    EXPECT_EQ(links_.last_answer.schedule_seq_no, 2);
}

TEST_F(TradingPhaseRequestsTest, AScheduleTheVenueCannotFollowIsRefusedAndNothingIsWritten) {
    start_with({{Phase::Open, 1000}});
    start_with({{Phase::PreOpen, 2000}, {Phase::Open, 1000}});
    start_with({{Phase::PreOpen, 1000}, {Phase::Closed, 2000}});
    start_with({{Phase::PreOpen, -1}});
    EXPECT_TRUE(links_.written.empty());
    EXPECT_TRUE(links_.schedules_written.empty());
    EXPECT_EQ(links_.answers, (std::vector<Outcome>(4, Outcome::ScheduleRefused)));
    EXPECT_FALSE(links_.last_answer.day_started);
}

TEST_F(TradingPhaseRequestsTest, AScheduleCheckAllowsAsSoonAsPossibleAfterATime) {
    EXPECT_EQ(schedule_problem(Phase::StartOfDay, {{Phase::PreOpen, 1000}, {Phase::Open, 0}, {Phase::Closed, 3000}, {Phase::EndOfDayBegin, 0}}), "");
    EXPECT_EQ(schedule_problem(Phase::StartOfDay, {}), "") << "a day run entirely by hand";
    EXPECT_EQ(schedule_problem(Phase::Open, {{Phase::Closed, 3000}}), "");
    EXPECT_NE(schedule_problem(Phase::Open, {{Phase::Open, 3000}}), "") << "a schedule never names the phase the venue is in";
    EXPECT_NE(schedule_problem(Phase::Open, {{Phase::EndOfDayBegin, 3000}}), "") << "nor skips one";
    EXPECT_NE(schedule_problem(Phase::StartOfDay, {{Phase::PreOpen, 3000}, {Phase::Open, 0}, {Phase::Closed, 2000}}), "")
        << "a time after an as-soon-as-possible entry is still compared with the times before it";
}

// The leader stopped between writing the start of day and the schedule: the request sent again writes the schedule alone.
TEST_F(TradingPhaseRequestsTest, AStartOfDayWithoutItsScheduleIsGivenItByTheRequestSentAgain) {
    links_.cannot_write_schedule = true;
    start_with({{Phase::PreOpen, 1000}});
    EXPECT_EQ(links_.answers.back(), Outcome::NotWritten);
    EXPECT_EQ(links_.written.size(), 1U);
    EXPECT_TRUE(links_.schedules_written.empty());
    links_.cannot_write_schedule = false;
    start_with({{Phase::PreOpen, 1000}});
    EXPECT_EQ(links_.answers.back(), Outcome::Written);
    EXPECT_EQ(links_.written.size(), 1U) << "the start of day is not written twice";
    ASSERT_EQ(links_.schedules_written.size(), 1U);
    EXPECT_EQ(links_.last_answer.technical_event_seq_no, 0);
    EXPECT_EQ(links_.last_answer.schedule_seq_no, 2);
    start_with({{Phase::PreOpen, 1000}});
    EXPECT_EQ(links_.answers.back(), Outcome::AlreadyInPhase);
    EXPECT_EQ(links_.schedules_written.size(), 1U) << "once a schedule is recorded, the start-of-day request does not replace it";
}

TEST_F(TradingPhaseRequestsTest, NoPhaseIsEnteredBeforeItsTime) {
    start_with({{Phase::PreOpen, 1000}});
    engine_says(links_.next - 1);
    requests_->scheduled_check(999);
    EXPECT_EQ(links_.written.size(), 1U);
    requests_->scheduled_check(1000);
    ASSERT_EQ(links_.written.size(), 2U);
    EXPECT_EQ(links_.written[1].phase, Phase::PreOpen);
    EXPECT_EQ(links_.written[1].reason, EventReason::Scheduled);
}

TEST_F(TradingPhaseRequestsTest, TheEngineIsAskedOneCheckAheadSoThePhaseIsEnteredAtTheCheckItsTimeComes) {
    start_with({{Phase::PreOpen, 5000}});
    requests_->scheduled_check(3000, 1000);
    EXPECT_EQ(links_.engine_asked, 0) << "more than one check ahead";
    requests_->scheduled_check(4000, 1000);
    EXPECT_EQ(links_.engine_asked, 1) << "one check ahead";
    engine_says(1);
    requests_->scheduled_check(5000, 1000);
    ASSERT_EQ(links_.written.size(), 2U) << "entered at the check its time comes";
    EXPECT_EQ(links_.written[1].phase, Phase::PreOpen);
}

TEST_F(TradingPhaseRequestsTest, AScheduledPhaseWaitsForItsConditions) {
    start_with({{Phase::PreOpen, 1000}});
    requests_->scheduled_check(2000);
    EXPECT_EQ(links_.written.size(), 1U) << "the engine has not said it acted on the start of day";
    EXPECT_EQ(links_.engine_asked, 1);
    engine_says(1);
    requests_->scheduled_check(2001);
    ASSERT_EQ(links_.written.size(), 2U);
    EXPECT_EQ(links_.written[1].phase, Phase::PreOpen);
}

TEST_F(TradingPhaseRequestsTest, AWaitingPhaseIsReportedOnceAtWarningNotEverySecond) {
    start_with({{Phase::PreOpen, 0}});
    links_.engine_takes_orders = false;
    log_.clear();
    requests_->scheduled_check(1);
    requests_->scheduled_check(2);
    requests_->scheduled_check(3);
    logger_.flush();
    size_t reported = 0;
    for (const std::string& line : log_) {
        reported += line.find("was not entered") != std::string::npos ? 1 : 0;
    }
    EXPECT_EQ(reported, 1U);
}

TEST_F(TradingPhaseRequestsTest, TheScheduleTakesTheVenueThroughEveryPhase) {
    start_with({{Phase::PreOpen, 0}, {Phase::Open, 0}, {Phase::Closed, 5000}, {Phase::EndOfDayBegin, 0}});
    engine_says(links_.next - 1);
    requests_->scheduled_check(1);
    requests_->scheduled_check(2);
    EXPECT_EQ(links_.written.size(), 3U) << "one phase for each check";
    requests_->scheduled_check(4999);
    EXPECT_EQ(links_.written.size(), 3U);
    requests_->scheduled_check(5000);
    EXPECT_EQ(links_.written.size(), 4U);
    requests_->scheduled_check(5001);
    EXPECT_EQ(links_.written.size(), 4U) << "the end of day waits for the engine to have acted on the close";
    engine_says(links_.next - 1);
    requests_->scheduled_check(5002);
    ASSERT_EQ(links_.written.size(), 5U);
    const std::vector<Phase> wanted{Phase::StartOfDay, Phase::PreOpen, Phase::Open, Phase::Closed, Phase::EndOfDayBegin};
    for (size_t index = 0; index < wanted.size(); ++index) {
        EXPECT_EQ(links_.written[index].phase, wanted[index]) << "record " << index + 1;
        EXPECT_EQ(links_.written[index].reason, index == 0 ? EventReason::RequestedByOperator : EventReason::Scheduled) << "record " << index + 1;
    }
    requests_->scheduled_check(9000);
    ASSERT_EQ(links_.written.size(), 6U) << "with no follower sequencer and no publisher, every copy is complete at once";
    EXPECT_EQ(links_.written.back().phase, Phase::EndOfDayEnd);
    EXPECT_EQ(links_.written.back().reason, EventReason::EveryCopyComplete);
    requests_->scheduled_check(9001);
    EXPECT_EQ(links_.written.size(), 6U) << "nothing follows the end-of-day end";
}

TEST_F(TradingPhaseRequestsTest, APhaseTheScheduleLeavesOutIsEnteredOnlyOnRequest) {
    start_with({{Phase::PreOpen, 0}});
    engine_says(links_.next - 1);
    requests_->scheduled_check(1);
    requests_->scheduled_check(1'000'000);
    EXPECT_EQ(links_.written.size(), 2U);
    EXPECT_EQ(links_.written.back().phase, Phase::PreOpen);
    ask(Phase::Open);
    EXPECT_EQ(links_.written.back().phase, Phase::Open);
}

TEST_F(TradingPhaseRequestsTest, ASequencerThatDoesNotLeadDoesNotFollowTheSchedule) {
    start_with({{Phase::PreOpen, 0}});
    engine_says(links_.next - 1);
    links_.is_leading = false;
    requests_->scheduled_check(1);
    EXPECT_EQ(links_.written.size(), 1U);
}

TEST_F(TradingPhaseRequestsTest, ARequestAndTheScheduleTogetherEnterAPhaseOnce) {
    start_with({{Phase::PreOpen, 0}});
    engine_says(links_.next - 1);
    ask(Phase::PreOpen);
    requests_->scheduled_check(1);
    requests_->scheduled_check(2);
    EXPECT_EQ(links_.written.size(), 2U);
    EXPECT_EQ(links_.written.back().reason, EventReason::RequestedByOperator);
}

TEST_F(TradingPhaseRequestsTest, TheScheduleClosesTheVenueWhileHaltedByAnOperator) {
    start_with({{Phase::PreOpen, 0}, {Phase::Open, 0}, {Phase::Closed, 100}});
    engine_says(links_.next - 1);
    requests_->scheduled_check(1);
    requests_->scheduled_check(2);
    links_.halt.note_technical_event(links_.next++, true, EventReason::DeclaredByOperator);
    requests_->scheduled_check(100);
    EXPECT_EQ(links_.written.back().phase, Phase::Closed);
    EXPECT_TRUE(links_.written.back().halted);
}

TEST_F(TradingPhaseRequestsTest, TheScheduleDoesNotCloseTheVenueWhileTheOrdersCannotBeAccountedFor) {
    start_with({{Phase::PreOpen, 0}, {Phase::Open, 0}, {Phase::Closed, 100}});
    engine_says(links_.next - 1);
    requests_->scheduled_check(1);
    requests_->scheduled_check(2);
    links_.halt.note_technical_event(links_.next++, true, EventReason::CannotAccountForBook);
    requests_->scheduled_check(100);
    EXPECT_EQ(links_.written.back().phase, Phase::Open);
}

TEST_F(TradingPhaseRequestsTest, AReplacedScheduleTakesEffect) {
    start_with({{Phase::PreOpen, 0}, {Phase::Open, 0}, {Phase::Closed, 5000}});
    engine_says(links_.next - 1);
    requests_->scheduled_check(1);
    requests_->scheduled_check(2);
    replace_schedule({{Phase::Closed, 3000}, {Phase::EndOfDayBegin, 0}});
    EXPECT_EQ(links_.schedule_answers, (std::vector<ScheduleOutcome>{ScheduleOutcome::Written}));
    ASSERT_EQ(links_.schedules_written.size(), 2U);
    EXPECT_EQ(links_.last_schedule_answer.schedule_seq_no, links_.schedules_written[1].seq_no);
    requests_->scheduled_check(3000);
    EXPECT_EQ(links_.written.back().phase, Phase::Closed) << "the early close";
}

TEST_F(TradingPhaseRequestsTest, AnEmptyReplacementLeavesTheRestOfTheDayToTheOperator) {
    start_with({{Phase::PreOpen, 0}, {Phase::Open, 0}, {Phase::Closed, 5000}});
    engine_says(links_.next - 1);
    requests_->scheduled_check(1);
    requests_->scheduled_check(2);
    replace_schedule({});
    EXPECT_EQ(links_.schedule_answers.back(), ScheduleOutcome::Written);
    requests_->scheduled_check(6000);
    EXPECT_EQ(links_.written.back().phase, Phase::Open);
}

TEST_F(TradingPhaseRequestsTest, AReplacementNamingAPhaseEnteredOrPassedIsRefused) {
    opened();
    const size_t schedules_before = links_.schedules_written.size();
    replace_schedule({{Phase::Open, 3000}, {Phase::Closed, 4000}});
    replace_schedule({{Phase::PreOpen, 3000}});
    replace_schedule({{Phase::EndOfDayBegin, 3000}});
    EXPECT_EQ(links_.schedule_answers, (std::vector<ScheduleOutcome>(3, ScheduleOutcome::Refused)));
    EXPECT_EQ(links_.schedules_written.size(), schedules_before);
}

TEST_F(TradingPhaseRequestsTest, AReplacementIsRefusedByAFollowerBeforeTheDayAndForAnotherDay) {
    replace_schedule({{Phase::PreOpen, 3000}});
    ask(Phase::StartOfDay);
    replace_schedule({{Phase::PreOpen, 3000}}, 20'261'117);
    links_.is_leading = false;
    replace_schedule({{Phase::PreOpen, 3000}});
    EXPECT_EQ(links_.schedule_answers,
              (std::vector<ScheduleOutcome>{ScheduleOutcome::TradingDayNotStarted, ScheduleOutcome::WrongTradingDay, ScheduleOutcome::NotLeader}));
    EXPECT_EQ(links_.schedules_written.size(), 1U) << "only the start of day's own";
}

TEST_F(TradingPhaseRequestsTest, AScheduleThatCannotBeWrittenIsSaidSo) {
    ask(Phase::StartOfDay);
    links_.cannot_write_schedule = true;
    replace_schedule({{Phase::PreOpen, 3000}});
    EXPECT_EQ(links_.schedule_answers, (std::vector<ScheduleOutcome>{ScheduleOutcome::NotWritten}));
}

TEST_F(TradingPhaseRequestsTest, TheEndOfDayEndIsNeverWrittenOnRequest) {
    in_the_end_of_day_begin();
    const size_t written_before = links_.written.size();
    ask(Phase::EndOfDayEnd);
    EXPECT_EQ(links_.answers.back(), Outcome::WrittenByTheVenue);
    EXPECT_EQ(links_.written.size(), written_before);
}

TEST_F(TradingPhaseRequestsTest, TheEndOfDayEndIsNotWrittenOnRequestBeforeTheBegin) {
    closed_and_applied();
    ask(Phase::EndOfDayEnd);
    EXPECT_EQ(links_.answers.back(), Outcome::WrittenByTheVenue);
    EXPECT_EQ(links_.written.back().phase, Phase::Closed);
}

TEST_F(TradingPhaseRequestsTest, ARequestForTheEndOfDayEndOnceWrittenIsAnsweredAlreadyInPhase) {
    in_the_end_of_day_begin();
    requests_->scheduled_check(1);
    ASSERT_EQ(links_.written.back().phase, Phase::EndOfDayEnd);
    ask(Phase::EndOfDayEnd);
    EXPECT_EQ(links_.answers.back(), Outcome::AlreadyInPhase);
}

TEST_F(TradingPhaseRequestsTest, AScheduleThatNamesTheEndOfDayEndIsRefused) {
    start_with({{Phase::PreOpen, 0}, {Phase::Open, 0}, {Phase::Closed, 0}, {Phase::EndOfDayBegin, 0}, {Phase::EndOfDayEnd, 0}});
    EXPECT_EQ(links_.answers.back(), Outcome::ScheduleRefused);
    EXPECT_TRUE(links_.written.empty());
}

TEST_F(TradingPhaseRequestsTest, TheEndOfDayEndWaitsForTheFollowerSequencerToHoldTheBegin) {
    links_.follower_holds = 0;
    const int64_t begin_seq_no = in_the_end_of_day_begin();
    links_.follower_holds = begin_seq_no - 1;
    requests_->scheduled_check(1);
    EXPECT_EQ(links_.written.back().phase, Phase::EndOfDayBegin) << "the follower sequencer lacks the begin";
    links_.follower_holds = begin_seq_no;
    requests_->scheduled_check(2);
    EXPECT_EQ(links_.written.back().phase, Phase::EndOfDayEnd);
    EXPECT_EQ(links_.written.back().reason, EventReason::EveryCopyComplete);
}

TEST_F(TradingPhaseRequestsTest, TheEndOfDayEndWaitsForEveryPublisherWaitedFor) {
    waiting_for_publishers(2);
    const int64_t begin_seq_no = in_the_end_of_day_begin();
    const pubsub_itc_fw::ConnectionID first{71};
    const pubsub_itc_fw::ConnectionID second{72};
    requests_->scheduled_check(1);
    EXPECT_EQ(links_.publishers_asked, (std::vector<int64_t>{begin_seq_no})) << "each check asks the publishers";
    requests_->publisher_holds(first, begin_seq_no);
    requests_->publisher_holds(second, begin_seq_no - 1);
    requests_->scheduled_check(2);
    EXPECT_EQ(links_.written.back().phase, Phase::EndOfDayBegin) << "the second publisher lacks the begin";
    EXPECT_EQ(links_.publishers_asked.size(), 2U);
    requests_->publisher_holds(second, begin_seq_no);
    requests_->scheduled_check(3);
    EXPECT_EQ(links_.written.back().phase, Phase::EndOfDayEnd);
    EXPECT_EQ(links_.publishers_asked.size(), 2U) << "nobody is asked once every copy is complete";
}

TEST_F(TradingPhaseRequestsTest, APublisherWhoseConnectionWentNoLongerCounts) {
    waiting_for_publishers(1);
    const int64_t begin_seq_no = in_the_end_of_day_begin();
    const pubsub_itc_fw::ConnectionID publisher{71};
    requests_->publisher_holds(publisher, begin_seq_no);
    requests_->publisher_gone(publisher);
    requests_->scheduled_check(1);
    EXPECT_EQ(links_.written.back().phase, Phase::EndOfDayBegin);
}

TEST_F(TradingPhaseRequestsTest, TheEndOfDayEndIsWrittenWithACopyIncompleteOnceTheLimitPasses) {
    links_.follower_holds = 0;
    in_the_end_of_day_begin();
    requests_->scheduled_check(1000);
    requests_->scheduled_check(1000 + longest_wait_ns - 1);
    EXPECT_EQ(links_.written.back().phase, Phase::EndOfDayBegin);
    requests_->scheduled_check(1000 + longest_wait_ns);
    EXPECT_EQ(links_.written.back().phase, Phase::EndOfDayEnd);
    EXPECT_EQ(links_.written.back().reason, EventReason::CopiesNotCompleteInTime);
    EXPECT_EQ(lines_saying("with a copy of the WAL still incomplete"), 1U);
}

TEST_F(TradingPhaseRequestsTest, ANewLeaderWaitsTheWholeTimeForTheCopiesAgain) {
    links_.follower_holds = 0;
    in_the_end_of_day_begin();
    requests_->scheduled_check(1000);
    requests_->stopped_leading();
    requests_->scheduled_check(1000 + longest_wait_ns);
    EXPECT_EQ(links_.written.back().phase, Phase::EndOfDayBegin) << "the wait starts again at the new leader's first check";
    requests_->scheduled_check(1000 + 2 * longest_wait_ns);
    EXPECT_EQ(links_.written.back().phase, Phase::EndOfDayEnd);
}

TEST_F(TradingPhaseRequestsTest, TheWaitForTheCopiesIsLoggedOncePerChange) {
    links_.follower_holds = 0;
    const int64_t begin_seq_no = in_the_end_of_day_begin();
    requests_->scheduled_check(1);
    requests_->scheduled_check(2);
    links_.follower_holds = begin_seq_no - 1;
    requests_->scheduled_check(3);
    EXPECT_EQ(lines_saying("the end-of-day end is not yet written"), 2U);
}

TEST_F(TradingPhaseRequestsTest, TheFollowerSequencerAcknowledgingTheEndIsLoggedOnce) {
    links_.follower_holds = 0;
    const int64_t begin_seq_no = in_the_end_of_day_begin();
    links_.follower_holds = begin_seq_no;
    requests_->scheduled_check(1);
    const int64_t end_seq_no = links_.next - 1;
    requests_->scheduled_check(2);
    EXPECT_EQ(lines_saying("has acknowledged the end-of-day end"), 0U);
    links_.follower_holds = end_seq_no;
    requests_->scheduled_check(3);
    requests_->scheduled_check(4);
    EXPECT_EQ(lines_saying("has acknowledged the end-of-day end"), 1U);
}

// The leading sequencer stops for the end of day only once the follower sequencer has acknowledged the end, so that both
// WALs end with it (docs/venue/start_and_end_of_day.md, section 4.2, decision 4), and asks to stop once.
TEST_F(TradingPhaseRequestsTest, TheLeaderStopsOnceTheFollowerSequencerHoldsTheEnd) {
    const int64_t begin_seq_no = in_the_end_of_day_begin();
    links_.follower_holds = begin_seq_no;
    requests_->scheduled_check(1);
    ASSERT_EQ(links_.written.back().phase, Phase::EndOfDayEnd);
    const int64_t end_seq_no = links_.last_seq_no();
    links_.follower_holds = end_seq_no - 1;
    requests_->scheduled_check(2);
    EXPECT_TRUE(links_.stopped_at.empty()) << "the follower does not yet hold the end";
    links_.follower_holds = end_seq_no;
    requests_->scheduled_check(3);
    requests_->scheduled_check(4);
    EXPECT_EQ(links_.stopped_at, (std::vector<int64_t>{end_seq_no}));
}

TEST_F(TradingPhaseRequestsTest, WithNoFollowerSequencerTheLeaderStopsOnceTheEndIsWritten) {
    links_.follower_holds.reset();
    in_the_end_of_day_begin();
    requests_->scheduled_check(1);
    ASSERT_EQ(links_.written.back().phase, Phase::EndOfDayEnd);
    requests_->scheduled_check(2);
    EXPECT_EQ(links_.stopped_at.size(), 1U);
}

// A follower that never acknowledges the end, because it has gone or its acknowledgement was lost, keeps the leader up only
// for the limit of time, and the leader says so (decision 4, case 5).
TEST_F(TradingPhaseRequestsTest, TheLeaderStopsWithoutTheAcknowledgementOnceTheLimitPasses) {
    const int64_t begin_seq_no = in_the_end_of_day_begin();
    links_.follower_holds = begin_seq_no;
    requests_->scheduled_check(1000);
    ASSERT_EQ(links_.written.back().phase, Phase::EndOfDayEnd);
    requests_->scheduled_check(2000);
    requests_->scheduled_check(2000 + longest_wait_ns - 1);
    EXPECT_TRUE(links_.stopped_at.empty());
    requests_->scheduled_check(2000 + longest_wait_ns);
    EXPECT_EQ(links_.stopped_at.size(), 1U);
    EXPECT_EQ(lines_saying("has not acknowledged the end-of-day end"), 1U);
}

// A leader that finds the venue already in the end-of-day end, which it did not write, goes on: it may be serving a copy of
// a day's WAL to a check, and one restarted after the end has exited on its last-state file.
TEST_F(TradingPhaseRequestsTest, ALeaderThatDidNotWriteTheEndDoesNotStopForIt) {
    links_.follower_holds.reset();
    in_the_end_of_day_begin();
    // Written as if by an earlier leader: the request object that writes it is not the one checked afterwards.
    requests_->scheduled_check(1);
    ASSERT_EQ(links_.written.back().phase, Phase::EndOfDayEnd);
    links_.stopped_at.clear();
    requests_ = std::make_unique<TradingPhaseRequests>(links_, logger_, 0, longest_wait_ns);
    requests_->scheduled_check(2);
    requests_->scheduled_check(2 + longest_wait_ns);
    EXPECT_TRUE(links_.stopped_at.empty());
}

} // namespaces

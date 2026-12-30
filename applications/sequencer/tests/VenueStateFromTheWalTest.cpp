// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include <gtest/gtest.h>

#include <pubsub_itc_fw/FwLogLevel.hpp>
#include <pubsub_itc_fw/QuillLogger.hpp>

#include <fix_orders.hpp>
#include <venue_messages.hpp>

#include "FirmShares.hpp"
#include "GatewayIds.hpp"
#include "SessionIdentity.hpp"
#include "TradingHaltState.hpp"
#include "TradingPhaseState.hpp"
#include "TradingScheduleState.hpp"
#include "VenueStateFromTheWal.hpp"
#include "VoidedCommandList.hpp"

namespace sequencer::tests {

namespace {

using How = VenueStateFromTheWal::How;
using Record = VenueStateFromTheWal::Record;

// A command encoded, kept so that a Record can point into it.
template <typename Command> std::vector<uint8_t> encoded(const Command& command) {
    size_t written = 0;
    size_t needed = 0;
    static_cast<void>(pubsub_itc_fw_app::encode(command, nullptr, 0, written, needed));
    std::vector<uint8_t> bytes(needed);
    EXPECT_TRUE(pubsub_itc_fw_app::encode(command, bytes.data(), bytes.size(), written, needed));
    bytes.resize(written);
    return bytes;
}

Record record_of(int16_t pdu_id, const std::vector<uint8_t>& bytes) {
    Record record{};
    record.pdu_id = pdu_id;
    record.payload = bytes.data();
    record.size = bytes.size();
    return record;
}

Record members_order() {
    Record record{};
    record.pdu_id = static_cast<int16_t>(pubsub_itc_fw_app::PduId::PduIdTag::NewOrderSingle);
    return record;
}

Record report_answering(int64_t command) {
    Record record{};
    record.pdu_id = static_cast<int16_t>(pubsub_itc_fw_app::PduId::PduIdTag::ExecutionReport);
    record.has_answers_seq_no = true;
    record.answers_seq_no = command;
    return record;
}

class VenueStateFromTheWalTest : public ::testing::Test {
  protected:
    void SetUp() override {
        state_ = std::make_unique<VenueStateFromTheWal>(logger_);
        halt_ = encoded(pubsub_itc_fw_app::TechnicalEvent{pubsub_itc_fw_app::TradingPhase::Open, true, 20'261'103,
                                                          pubsub_itc_fw_app::TechnicalEventReason::DeclaredByOperator});
        lift_ = encoded(pubsub_itc_fw_app::TechnicalEvent{pubsub_itc_fw_app::TradingPhase::Open, false, 20'261'103,
                                                          pubsub_itc_fw_app::TechnicalEventReason::LiftedByOperator});
        void_of_5_ = encoded(pubsub_itc_fw_app::VoidCommands{5, 5, false, pubsub_itc_fw_app::VoidReason::EngineDiedApplying});
    }

    [[nodiscard]] Record halt() const {
        return record_of(static_cast<int16_t>(pubsub_itc_fw_app::TechnicalEvent::message_pdu_id), halt_);
    }
    [[nodiscard]] Record lift() const {
        return record_of(static_cast<int16_t>(pubsub_itc_fw_app::TechnicalEvent::message_pdu_id), lift_);
    }
    [[nodiscard]] Record void_of_5() const {
        return record_of(static_cast<int16_t>(pubsub_itc_fw_app::VoidCommands::message_pdu_id), void_of_5_);
    }

    std::vector<std::string> log_;
    pubsub_itc_fw::QuillLogger logger_{pubsub_itc_fw::FwLogLevel::Info, [this](const std::string& line) { log_.push_back(line); }};
    std::unique_ptr<VenueStateFromTheWal> state_;
    std::vector<uint8_t> halt_;
    std::vector<uint8_t> lift_;
    std::vector<uint8_t> void_of_5_;
};

} // namespaces

namespace {

Record phase_change(const std::vector<uint8_t>& bytes) {
    return record_of(static_cast<int16_t>(pubsub_itc_fw_app::TechnicalEvent::message_pdu_id), bytes);
}

std::vector<uint8_t> entering(pubsub_itc_fw_app::TradingPhase phase, int32_t trading_day, bool halted = false) {
    return encoded(pubsub_itc_fw_app::TechnicalEvent{phase, halted, trading_day, pubsub_itc_fw_app::TechnicalEventReason::RequestedByOperator});
}

} // namespaces

TEST_F(VenueStateFromTheWalTest, TheTradingDayHasNotStartedUntilTheWalHoldsAStartOfDay) {
    EXPECT_FALSE(state_->trading_day_started());
    EXPECT_EQ(state_->trading_day(), 0);
    Record dated = members_order();
    dated.has_trading_date = true;
    dated.trading_date = 20'261'103;
    static_cast<void>(state_->note_record(1, dated, How::written_as_follower));
    EXPECT_FALSE(state_->trading_day_started()) << "the date written on a command is not a start of day";
}

TEST_F(VenueStateFromTheWalTest, TheStartOfDayFixesTheTradingDayHoweverTheRecordIsHeld) {
    const std::vector<uint8_t> start = entering(pubsub_itc_fw_app::TradingPhase::StartOfDay, 20'261'116);
    for (const How how : {How::read_at_open, How::written_as_follower, How::written_by_this_leader}) {
        VenueStateFromTheWal state(logger_);
        EXPECT_TRUE(state.note_record(1, phase_change(start), how).phase_changed);
        EXPECT_TRUE(state.trading_day_started());
        EXPECT_EQ(state.trading_day(), 20'261'116);
        const std::optional<TradingPhaseState::PhaseRecord> phase = state.trading_phase().latest();
        if (!phase.has_value()) {
            FAIL() << "the state holds no trading phase after the start of day";
        }
        EXPECT_EQ(phase->phase, pubsub_itc_fw_app::TradingPhase::StartOfDay);
    }
}

TEST_F(VenueStateFromTheWalTest, EachTechnicalEventGivesThePhaseAndDiscardingOneGoesBack) {
    const std::vector<uint8_t> start = entering(pubsub_itc_fw_app::TradingPhase::StartOfDay, 20'261'116);
    const std::vector<uint8_t> pre_open = entering(pubsub_itc_fw_app::TradingPhase::PreOpen, 20'261'116);
    const std::vector<uint8_t> open = entering(pubsub_itc_fw_app::TradingPhase::Open, 20'261'116);
    static_cast<void>(state_->note_record(1, phase_change(start), How::written_as_follower));
    static_cast<void>(state_->note_record(2, phase_change(pre_open), How::written_as_follower));
    static_cast<void>(state_->note_record(3, phase_change(open), How::written_as_follower));
    const std::optional<TradingPhaseState::PhaseRecord> after_open = state_->trading_phase().latest();
    if (!after_open.has_value()) {
        FAIL() << "the state holds no trading phase after three phase changes";
    }
    EXPECT_EQ(after_open->phase, pubsub_itc_fw_app::TradingPhase::Open);
    EXPECT_EQ(state_->trading_phase().entered_at(pubsub_itc_fw_app::TradingPhase::PreOpen), 2);
    static_cast<void>(state_->discard_after(2));
    const std::optional<TradingPhaseState::PhaseRecord> after_discard = state_->trading_phase().latest();
    if (!after_discard.has_value()) {
        FAIL() << "the state holds no trading phase after the open was discarded";
    }
    EXPECT_EQ(after_discard->phase, pubsub_itc_fw_app::TradingPhase::PreOpen);
    static_cast<void>(state_->discard_after(0));
    EXPECT_FALSE(state_->trading_day_started()) << "a discarded start of day leaves no trading day";
}

TEST_F(VenueStateFromTheWalTest, AChangeOfPhaseWhileHaltedCarriesTheHaltOn) {
    const std::vector<uint8_t> start = entering(pubsub_itc_fw_app::TradingPhase::StartOfDay, 20'261'116);
    const std::vector<uint8_t> halt_in_start = encoded(pubsub_itc_fw_app::TechnicalEvent{pubsub_itc_fw_app::TradingPhase::StartOfDay, true, 20'261'116,
                                                                                         pubsub_itc_fw_app::TechnicalEventReason::DeclaredByOperator});
    const std::vector<uint8_t> pre_open_halted = entering(pubsub_itc_fw_app::TradingPhase::PreOpen, 20'261'116, true);
    static_cast<void>(state_->note_record(1, phase_change(start), How::written_by_this_leader));
    static_cast<void>(state_->note_record(2, phase_change(halt_in_start), How::written_by_this_leader));
    const VenueStateFromTheWal::Noted noted = state_->note_record(3, phase_change(pre_open_halted), How::written_by_this_leader);
    EXPECT_TRUE(noted.phase_changed);
    EXPECT_FALSE(noted.halt_changed);
    EXPECT_TRUE(state_->trading_halt().halted());
    const std::optional<TradingHaltState::TechnicalEventRecord> recorded_halt = state_->trading_halt().latest();
    if (!recorded_halt.has_value()) {
        FAIL() << "the state holds no halt although trading is halted";
    }
    EXPECT_EQ(recorded_halt->reason, pubsub_itc_fw_app::TechnicalEventReason::DeclaredByOperator) << "the halt keeps the reason it was declared with";
}

TEST_F(VenueStateFromTheWalTest, TheHighestCommandAnsweredRisesWithReportsAndNeverFalls) {
    static_cast<void>(state_->note_record(10, report_answering(7), How::written_by_this_leader));
    static_cast<void>(state_->note_record(11, report_answering(4), How::written_as_follower));
    static_cast<void>(state_->note_record(12, members_order(), How::read_at_open));
    EXPECT_EQ(state_->highest_command_answered(), 7);
    EXPECT_FALSE(state_->discard_after(5));
    EXPECT_EQ(state_->highest_command_answered(), 7) << "not lowered by records discarded";
}

// The latest execution report is the last one noted, however it is held; other records do not move it (R-0242).
TEST_F(VenueStateFromTheWalTest, TheLatestExecutionReportIsTheLastNoted) {
    EXPECT_EQ(state_->last_execution_report_seq_no(), std::optional<int64_t>{0}) << "no report yet";
    static_cast<void>(state_->note_record(10, report_answering(7), How::read_at_open));
    static_cast<void>(state_->note_record(11, report_answering(8), How::written_as_follower));
    static_cast<void>(state_->note_record(12, members_order(), How::written_by_this_leader));
    EXPECT_EQ(state_->last_execution_report_seq_no(), std::optional<int64_t>{11}) << "a member's order is not a report";
}

// A discard that removes the latest report leaves it unknown, until the next report is noted.
TEST_F(VenueStateFromTheWalTest, ADiscardOfTheLatestExecutionReportLeavesItUnknownUntilTheNext) {
    static_cast<void>(state_->note_record(10, report_answering(7), How::written_by_this_leader));
    static_cast<void>(state_->note_record(11, members_order(), How::written_by_this_leader));
    static_cast<void>(state_->note_record(12, report_answering(11), How::written_by_this_leader));
    static_cast<void>(state_->discard_after(12));
    EXPECT_EQ(state_->last_execution_report_seq_no(), std::optional<int64_t>{12}) << "a discard after it leaves it";
    static_cast<void>(state_->discard_after(11));
    EXPECT_FALSE(state_->last_execution_report_seq_no().has_value()) << "the one before 12 is not known without reading the WAL";
    static_cast<void>(state_->note_record(12, report_answering(11), How::written_as_follower));
    EXPECT_EQ(state_->last_execution_report_seq_no(), std::optional<int64_t>{12});
}

TEST_F(VenueStateFromTheWalTest, AVoidIsNotedHoweverItIsHeldAndOnlyOnce) {
    EXPECT_TRUE(state_->note_record(20, void_of_5(), How::read_at_open).void_added);
    EXPECT_FALSE(state_->note_record(20, void_of_5(), How::written_as_follower).void_added) << "held already";
    ASSERT_EQ(state_->voids().size(), 1U);
    EXPECT_NE(state_->voids().voiding(5, fix_common::VoidedKind::cancel), nullptr);
}

TEST_F(VenueStateFromTheWalTest, AVoidWrittenAsLeaderIsSentToTheEnginesOnceCommitted) {
    EXPECT_TRUE(state_->note_record(20, void_of_5(), How::written_by_this_leader).void_added);
    EXPECT_FALSE(state_->take_voids_due(19));
    EXPECT_TRUE(state_->take_voids_due(20));
    EXPECT_FALSE(state_->take_voids_due(21)) << "owed once";
}

TEST_F(VenueStateFromTheWalTest, AVoidHeldAsFollowerIsNotOwedToTheEngines) {
    static_cast<void>(state_->note_record(20, void_of_5(), How::written_as_follower));
    EXPECT_FALSE(state_->take_voids_due(100));
}

TEST_F(VenueStateFromTheWalTest, AVoidThatDoesNotDecodeIsNotKept) {
    const std::vector<uint8_t> garbage{0xff};
    EXPECT_FALSE(
        state_->note_record(20, record_of(static_cast<int16_t>(pubsub_itc_fw_app::VoidCommands::message_pdu_id), garbage), How::read_at_open).void_added);
    EXPECT_TRUE(state_->voids().empty());
}

TEST_F(VenueStateFromTheWalTest, ATechnicalEventHaltsTradingAfterTheLastMembersCommand) {
    static_cast<void>(state_->note_record(1, members_order(), How::written_by_this_leader));
    EXPECT_TRUE(state_->note_record(2, halt(), How::written_by_this_leader).halt_changed);
    EXPECT_TRUE(state_->trading_halt().halted());
    const std::optional<TradingHaltState::TechnicalEventRecord> recorded_halt = state_->trading_halt().latest();
    if (!recorded_halt.has_value()) {
        FAIL() << "the state holds no halt although trading is halted";
    }
    EXPECT_EQ(recorded_halt->last_members_command_before, 1);
    EXPECT_FALSE(state_->note_record(3, halt(), How::written_as_follower).halt_changed) << "halted already";
    EXPECT_TRUE(state_->note_record(4, lift(), How::written_as_follower).halt_changed);
    EXPECT_FALSE(state_->trading_halt().halted());
}

TEST_F(VenueStateFromTheWalTest, DiscardingRecordsDiscardsTheVoidsAndHaltsAfterThePoint) {
    static_cast<void>(state_->note_record(1, members_order(), How::written_as_follower));
    static_cast<void>(state_->note_record(2, void_of_5(), How::written_as_follower));
    static_cast<void>(state_->note_record(3, halt(), How::written_as_follower));
    EXPECT_TRUE(state_->discard_after(1));
    EXPECT_FALSE(state_->trading_halt().halted());
    EXPECT_TRUE(state_->voids().empty());
}

// The cancels on disconnect waiting to be carried out are kept from the WAL by every instance, however it holds the
// records: a SessionEnded starts a wait from the record's own time, a SessionEndWithdrawn ends it, and so does a
// CancelSessionOrders; discarded records take the waits they started with them.
TEST_F(VenueStateFromTheWalTest, CancelsOnDisconnectAreKeptFromTheWal) {
    constexpr int64_t second = 1'000'000'000;
    const fix_common::SessionIdentity member = fix_common::SessionIdentity::make("MEMBER", gateway_ids::fix_order_gateway);
    const fix_common::SessionIdentity other = fix_common::SessionIdentity::make("OTHER", gateway_ids::fix_order_gateway);
    const std::vector<uint8_t> member_ended = encoded(pubsub_itc_fw_app::SessionEnded{"MEMBER", gateway_ids::fix_order_gateway, 8, false});
    const std::vector<uint8_t> other_ended = encoded(pubsub_itc_fw_app::SessionEnded{"OTHER", gateway_ids::fix_order_gateway, 8, false});
    const std::vector<uint8_t> member_withdrawn = encoded(pubsub_itc_fw_app::SessionEndWithdrawn{"MEMBER", gateway_ids::fix_order_gateway});
    const std::vector<uint8_t> other_cancelled = encoded(pubsub_itc_fw_app::CancelSessionOrders{"OTHER", gateway_ids::fix_order_gateway, 13, 1});

    Record ended = record_of(static_cast<int16_t>(pubsub_itc_fw_app::SessionEnded::message_pdu_id), member_ended);
    ended.wall_time_ns = 100 * second;
    static_cast<void>(state_->note_record(10, ended, How::written_as_follower));
    Record ended_other = record_of(static_cast<int16_t>(pubsub_itc_fw_app::SessionEnded::message_pdu_id), other_ended);
    ended_other.wall_time_ns = 101 * second;
    static_cast<void>(state_->note_record(11, ended_other, How::read_at_open));
    EXPECT_TRUE(state_->session_cancels().pending(member));
    EXPECT_TRUE(state_->session_cancels().pending(other));

    int due = 0;
    state_->session_cancels().for_each_due(108 * second, [&due](const fix_common::SessionIdentity&) { ++due; });
    EXPECT_EQ(due, 1) << "the member's wait runs from its record's time, 100 s, and is due at 108 s; the other's is due at 109 s";

    static_cast<void>(state_->note_record(12, record_of(static_cast<int16_t>(pubsub_itc_fw_app::SessionEndWithdrawn::message_pdu_id), member_withdrawn),
                                          How::written_by_this_leader));
    EXPECT_FALSE(state_->session_cancels().pending(member));
    static_cast<void>(state_->note_record(13, record_of(static_cast<int16_t>(pubsub_itc_fw_app::CancelSessionOrders::message_pdu_id), other_cancelled),
                                          How::written_by_this_leader));
    EXPECT_FALSE(state_->session_cancels().pending(other));

    // The command could cancel one order, and the WAL holds the report of one, so another command is due.
    EXPECT_FALSE(state_->session_cancels().next_command_due());
    Record cancelled = record_of(static_cast<int16_t>(pubsub_itc_fw_app::PduId::PduIdTag::ExecutionReport), other_cancelled);
    cancelled.produced_by_seq_no = 13;
    static_cast<void>(state_->note_record(14, cancelled, How::written_as_follower));
    EXPECT_TRUE(state_->session_cancels().next_command_due());

    static_cast<void>(state_->note_record(15, ended, How::written_as_follower));
    static_cast<void>(state_->discard_after(14));
    EXPECT_FALSE(state_->session_cancels().pending(member));
}

TEST_F(VenueStateFromTheWalTest, TheLatestTradingScheduleIsTheScheduleAndDiscardingOneGoesBack) {
    const std::vector<uint8_t> start = entering(pubsub_itc_fw_app::TradingPhase::StartOfDay, 20'261'116);
    static_cast<void>(state_->note_record(1, phase_change(start), How::read_at_open));
    std::vector<pubsub_itc_fw_app::TradingScheduleEntry> first_entries{{pubsub_itc_fw_app::TradingPhase::PreOpen, 1000},
                                                                       {pubsub_itc_fw_app::TradingPhase::Open, 2000}};
    pubsub_itc_fw_app::TradingSchedule first{};
    first.trading_day = 20'261'116;
    first.entries = pubsub_itc_fw_app::ListView<pubsub_itc_fw_app::TradingScheduleEntry>{first_entries.data(), first_entries.size()};
    first.operator_name = "alice";
    const std::vector<uint8_t> first_bytes = encoded(first);
    std::vector<pubsub_itc_fw_app::TradingScheduleEntry> second_entries{{pubsub_itc_fw_app::TradingPhase::PreOpen, 500}};
    pubsub_itc_fw_app::TradingSchedule second{};
    second.trading_day = 20'261'116;
    second.entries = pubsub_itc_fw_app::ListView<pubsub_itc_fw_app::TradingScheduleEntry>{second_entries.data(), second_entries.size()};
    second.operator_name = "bob";
    const std::vector<uint8_t> second_bytes = encoded(second);
    const auto pdu_id = static_cast<int16_t>(pubsub_itc_fw_app::TradingSchedule::message_pdu_id);

    EXPECT_FALSE(state_->trading_schedule().recorded());
    EXPECT_TRUE(state_->note_record(2, record_of(pdu_id, first_bytes), How::written_as_follower).schedule_changed);
    EXPECT_TRUE(state_->note_record(7, record_of(pdu_id, second_bytes), How::written_by_this_leader).schedule_changed);
    ASSERT_TRUE(state_->trading_schedule().recorded());
    EXPECT_EQ(state_->trading_schedule().latest()->seq_no, 7);
    EXPECT_EQ(state_->trading_schedule().latest()->operator_name, "bob");
    const std::optional<ScheduledPhase> pre_open = state_->trading_schedule().entry_for(pubsub_itc_fw_app::TradingPhase::PreOpen);
    if (!pre_open.has_value()) {
        FAIL() << "the later schedule has no entry for the pre-open";
    }
    EXPECT_EQ(pre_open->earliest_utc_ns, 500);
    EXPECT_FALSE(state_->trading_schedule().entry_for(pubsub_itc_fw_app::TradingPhase::Open).has_value()) << "the later schedule replaces the earlier";

    static_cast<void>(state_->discard_after(6));
    EXPECT_EQ(state_->trading_schedule().latest()->seq_no, 2);
    const std::optional<ScheduledPhase> open_again = state_->trading_schedule().entry_for(pubsub_itc_fw_app::TradingPhase::Open);
    if (!open_again.has_value()) {
        FAIL() << "after the later schedule was discarded, the earlier one has no entry for the open";
    }
    EXPECT_EQ(open_again->earliest_utc_ns, 2000);
}

// docs/availability/the_record_of_commands_never_stops_trading.md, section 5: each member's new order is counted against
// its firm however the instance came to hold it, so that one starting or taking the lead during the day knows the counts.
TEST_F(VenueStateFromTheWalTest, EachMembersNewOrderIsCountedAgainstItsFirmHoweverItIsHeld) {
    FirmShares shares(3, logger_);
    state_->count_new_orders_in(shares);
    Record order = members_order();
    order.sender_comp_id = "CAM001";
    int64_t seq_no = 0;
    for (const How how : {How::read_at_open, How::written_as_follower, How::written_by_this_leader}) {
        const VenueStateFromTheWal::Noted noted = state_->note_record(++seq_no, order, how);
        EXPECT_TRUE(noted.firm_counted);
        EXPECT_EQ(noted.firm.placed, seq_no);
    }
    EXPECT_TRUE(shares.at_share("CAM001")) << "three orders, a share of three";
}

// docs/availability/another_cancel_after_a_refusal.md: a refused cancel whose order may be sent another counts as one new
// order, so that a member cannot fill the record of commands with cancels it knows will be refused.
TEST_F(VenueStateFromTheWalTest, ARefusedCancelWhoseOrderMayBeSentAnotherCountsAgainstTheFirm) {
    FirmShares shares(2, logger_);
    state_->count_new_orders_in(shares);
    Record report{};
    report.pdu_id = static_cast<int16_t>(pubsub_itc_fw_app::PduId::PduIdTag::ExecutionReport);
    report.sender_comp_id = "CAM001";
    EXPECT_FALSE(state_->note_record(1, report, How::written_by_this_leader).firm_counted) << "any other report counts for nothing";
    report.order_takes_another_cancel = true;
    EXPECT_EQ(state_->note_record(2, report, How::read_at_open).firm.placed, 1);
    EXPECT_FALSE(shares.at_share("CAM001"));
    EXPECT_EQ(state_->note_record(3, report, How::written_as_follower).firm.placed, 2);
    EXPECT_TRUE(shares.at_share("CAM001"));
}

TEST_F(VenueStateFromTheWalTest, NeitherACancelNorACommandWithoutACompIdIsCounted) {
    FirmShares shares(3, logger_);
    state_->count_new_orders_in(shares);
    Record cancel{};
    cancel.pdu_id = static_cast<int16_t>(pubsub_itc_fw_app::PduId::PduIdTag::OrderCancelRequest);
    cancel.sender_comp_id = "CAM001";
    EXPECT_FALSE(state_->note_record(1, cancel, How::written_by_this_leader).firm_counted);
    EXPECT_FALSE(state_->note_record(2, members_order(), How::written_by_this_leader).firm_counted);
    EXPECT_EQ(shares.firm_count(), 0U);
}

// docs/availability/the_record_of_commands_never_stops_trading.md, section 5.1: an operator's change of a firm's share
// for the day applies from its record, however the instance came to hold it.
TEST_F(VenueStateFromTheWalTest, AFirmShareChangedRecordChangesTheFirmsShare) {
    FirmShares shares(3, logger_);
    std::vector<pubsub_itc_fw_app::FirmShareEntryView> firms{{"CAM", 3}};
    std::vector<pubsub_itc_fw_app::CompIdFirmEntryView> comp_ids{{"CAM001", "CAM"}};
    pubsub_itc_fw_app::FirmSharesForTheDayView day{};
    day.firms = pubsub_itc_fw_app::ListView<pubsub_itc_fw_app::FirmShareEntryView>{firms.data(), firms.size()};
    day.comp_ids = pubsub_itc_fw_app::ListView<pubsub_itc_fw_app::CompIdFirmEntryView>{comp_ids.data(), comp_ids.size()};
    shares.take_from_wal(day);
    state_->count_new_orders_in(shares);
    pubsub_itc_fw_app::FirmShareChanged change{};
    change.firm_id = "CAM";
    change.old_share = 3;
    change.new_share = 7;
    change.operator_name = "alice";
    change.reason = "a share set wrongly";
    const std::vector<uint8_t> bytes = encoded(change);
    static_cast<void>(state_->note_record(1, record_of(pubsub_itc_fw_app::FirmShareChanged::message_pdu_id, bytes), How::read_at_open));
    EXPECT_EQ(shares.share_of("CAM"), std::optional<int64_t>{7});
}

} // namespaces

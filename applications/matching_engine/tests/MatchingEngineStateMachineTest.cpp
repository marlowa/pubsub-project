// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

/**
 * @file MatchingEngineStateMachineTest.cpp
 * @brief Unit tests for matching_engine::MatchingEngineStateMachine.
 *
 * The state machine is the matching engine's handling of commands with nothing else attached: no
 * connections, no clock, no timers. These tests give it commands directly and check the reports it
 * produces and what the book holds afterwards, which is what the engine's high availability tests can
 * only check through a running venue. Every report is copied as it is produced, because its string
 * fields point into buffers that end with the call.
 */

#include <MatchingEngineStateMachine.hpp>

#include <stdlib.h> // NOLINT(hicpp-deprecated-headers,modernize-deprecated-headers) -- for POSIX's mkdtemp, which <cstdlib> does not declare

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <limits>
#include <map>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

#include <gtest/gtest.h>

#include <FixOrderLimits.hpp>
#include <OrderBook.hpp>
#include <OrderEntry.hpp>
#include <OrderKey.hpp>
#include <SessionIdentity.hpp>
#include <VoidedCommandList.hpp>
#include <fix_orders.hpp>
#include <matching_engine_test_events.hpp>
#include <pubsub_itc_fw/FwLogLevel.hpp>
#include <pubsub_itc_fw/PreconditionAssertion.hpp>
#include <pubsub_itc_fw/QuillLogger.hpp>
#include <venue_messages.hpp>

#include <ReportIdentifiers.hpp>
#include <UnreadableCommand.hpp>

namespace matching_engine::tests {

namespace {

// A report as the state machine produced it, with its strings copied out.
struct RecordedReport {
    std::string order_id;
    std::string exec_id;
    pubsub_itc_fw_app::ExecType exec_type{};
    pubsub_itc_fw_app::OrdStatus ord_status{};
    bool has_cl_ord_id{false};
    std::string cl_ord_id;
    std::string orig_cl_ord_id;
    std::string symbol;
    pubsub_itc_fw_app::Side side{};
    std::string order_qty;
    std::string price;
    bool has_time_in_force{false};
    pubsub_itc_fw_app::TimeInForce time_in_force{};
    bool has_expire_time{false};
    int64_t expire_time{0};
    std::string leaves_qty;
    bool has_ord_rej_reason{false};
    pubsub_itc_fw_app::OrdRejReason ord_rej_reason{};
    std::string text;
    int64_t transact_time{0};
    int64_t sequence_number{0}; // the command the report answers, or 0
    int64_t produced_by{0};     // the command being applied when it was produced
    std::string comp_id;
    ReportIsRepeat repeat{ReportIsRepeat::no};
    std::map<std::string, std::string> other_terms; // the fields of the order that the engine does not act on, by FIX name
};

// The fields of an order, or of a report, that the engine does not act on, by FIX name. Only those that are present.
template <typename Message> std::map<std::string, std::string> other_terms_of(const Message& message) {
    std::map<std::string, std::string> terms;
    const auto add = [&terms](const char* name, bool present, std::string_view value) {
        if (present) {
            terms[name] = std::string(value);
        }
    };
    add("StopPx", message.has_stop_px, message.stop_px);
    add("Account", message.has_account, message.account);
    add("MinQty", message.has_min_qty, message.min_qty);
    add("MaxFloor", message.has_max_floor, message.max_floor);
    add("SecurityID", message.has_security_id, message.security_id);
    add("SecurityIDSource", message.has_security_id_source, message.security_id_source);
    add("ExDestination", message.has_ex_destination, message.ex_destination);
    add("ExecInst", message.has_exec_inst, message.exec_inst);
    add("Text", message.has_text, message.text);
    return terms;
}

struct RecordedOutcome {
    std::string cl_ord_id;
    pubsub_itc_fw_app::OrderOutcomeKind outcome{};
    ReportIsRepeat repeat{ReportIsRepeat::no};
    int64_t sequence_number{0};
};

// Records everything the state machine hands to its outputs.
class RecordingOutputs : public MatchingEngineOutputsInterface {
  public:
    void send_report(const pubsub_itc_fw_app::ExecutionReport& report, int64_t produced_by, int64_t sequence_number, const fix_common::SessionIdentity& session,
                     ReportIsRepeat repeat) override {
        if (fail_next_report) {
            fail_next_report = false;
            throw std::runtime_error("the test made sending this report fail");
        }
        RecordedReport recorded;
        recorded.order_id = std::string(report.order_id);
        recorded.exec_id = std::string(report.exec_id);
        recorded.exec_type = report.exec_type;
        recorded.ord_status = report.ord_status;
        recorded.has_cl_ord_id = report.has_cl_ord_id;
        recorded.cl_ord_id = std::string(report.cl_ord_id);
        recorded.orig_cl_ord_id = report.has_orig_cl_ord_id ? std::string(report.orig_cl_ord_id) : std::string();
        recorded.symbol = std::string(report.symbol);
        recorded.side = report.side;
        recorded.order_qty = report.has_order_qty ? std::string(report.order_qty) : std::string();
        recorded.price = report.has_price ? std::string(report.price) : std::string();
        recorded.has_time_in_force = report.has_time_in_force;
        recorded.time_in_force = report.time_in_force;
        recorded.has_expire_time = report.has_expire_time;
        recorded.expire_time = report.expire_time;
        recorded.leaves_qty = std::string(report.leaves_qty);
        recorded.has_ord_rej_reason = report.has_ord_rej_reason;
        recorded.ord_rej_reason = report.ord_rej_reason;
        recorded.text = report.has_text ? std::string(report.text) : std::string();
        recorded.transact_time = report.transact_time;
        recorded.sequence_number = sequence_number;
        recorded.produced_by = produced_by;
        recorded.comp_id = std::string(session.comp_id_view());
        recorded.repeat = repeat;
        recorded.other_terms = other_terms_of(report);
        reports.push_back(recorded);
    }

    void order_outcome(const fix_common::SessionIdentity& /*session*/, std::string_view cl_ord_id, pubsub_itc_fw_app::OrderOutcomeKind outcome,
                       ReportIsRepeat repeat, int64_t sequence_number, std::string_view /*orig_cl_ord_id*/) override {
        if (fail_next_outcome) {
            fail_next_outcome = false;
            throw std::runtime_error("the test made telling it what became of this command fail");
        }
        outcomes.push_back(RecordedOutcome{std::string(cl_ord_id), outcome, repeat, sequence_number});
    }

    void order_accepted() override {
        ++accepted;
    }

    void order_refused_for_a_full_book() override {
        ++refused_for_a_full_book;
    }

    // Set by a test to make the next call of that kind throw, as a defect reached while applying a command would.
    bool fail_next_report{false};
    bool fail_next_outcome{false};

    std::vector<RecordedReport> reports;
    std::vector<RecordedOutcome> outcomes;
    int accepted{0};
    int refused_for_a_full_book{0};
};

constexpr OrderBook::SlotIndex region_capacity = 4;
constexpr size_t map_capacity = 16;
constexpr int64_t taken_at = 1'700'000'000'000'000'000;
constexpr int32_t trading_day = 20'231'114;

// The TechnicalEvent the leading sequencer writes when no engine could be trading within the longest recovery the venue
// does by itself, after the cancel of the book.
pubsub_itc_fw_app::TechnicalEventView halt_for_recovery() {
    pubsub_itc_fw_app::TechnicalEventView view{};
    view.phase = pubsub_itc_fw_app::TradingPhase::Open;
    view.halted = true;
    view.trading_day = trading_day;
    view.reason = pubsub_itc_fw_app::TechnicalEventReason::RecoveryTooLong;
    return view;
}

ReportIdentifiers::Secret test_secret() {
    ReportIdentifiers::Secret secret{};
    for (size_t index = 0; index < secret.size(); ++index) {
        secret[index] = static_cast<uint8_t>(index * 7 + 3);
    }
    return secret;
}

// The identifiers an engine with the test's secret gives on the test's trading date, made by an object of their own
// so that a test compares what the state machine produced with what the definition says, not with itself.
std::string order_id_of(int64_t placed_at_seq_no) {
    ReportIdentifiers identifiers(test_secret());
    identifiers.use_trading_date(trading_day);
    ReportIdentifiers::Buffer buffer{};
    return std::string(identifiers.order_id(buffer, placed_at_seq_no));
}

std::string exec_id_of(int64_t sequence_number, int64_t place) {
    ReportIdentifiers identifiers(test_secret());
    identifiers.use_trading_date(trading_day);
    ReportIdentifiers::Buffer buffer{};
    return std::string(identifiers.exec_id(buffer, sequence_number, place));
}

const fix_common::SessionIdentity member = fix_common::SessionIdentity::make("MEMBER-A", 1);
const fix_common::SessionIdentity other_member = fix_common::SessionIdentity::make("MEMBER-B", 1);

pubsub_itc_fw_app::NewOrderSingleView new_order(std::string_view cl_ord_id, std::string_view quantity = "100") {
    pubsub_itc_fw_app::NewOrderSingleView view{};
    view.cl_ord_id = cl_ord_id;
    view.side = pubsub_itc_fw_app::Side::Buy;
    view.symbol = "VOD.L";
    view.ord_type = pubsub_itc_fw_app::OrdType::Limit;
    view.order_qty = quantity;
    view.has_price = true;
    view.price = "101.25";
    return view;
}

pubsub_itc_fw_app::OrderCancelRequestView cancel_of(std::string_view orig_cl_ord_id, std::string_view cl_ord_id) {
    pubsub_itc_fw_app::OrderCancelRequestView view{};
    view.cl_ord_id = cl_ord_id;
    view.orig_cl_ord_id = orig_cl_ord_id;
    view.side = pubsub_itc_fw_app::Side::Buy;
    view.symbol = "VOD.L";
    return view;
}

class MatchingEngineStateMachineTest : public ::testing::Test {
  protected:
    void SetUp() override {
        // Under the working directory rather than a machine-wide location, as the book's own tests do.
        char tmpl[] = "state_machine_test_XXXXXX";
        ASSERT_NE(::mkdtemp(tmpl), nullptr);
        dir_ = tmpl;
        book_.open(dir_ + "/open_orders.region", region_capacity, map_capacity);
    }

    // A copy of the region as it is now, for a test to open as the next process would. The region itself is held by book_ for as long
    // as the test runs, as a running engine holds its own.
    [[nodiscard]] std::string region_as_a_dead_process_left_it() const {
        const std::string copy = dir_ + "/left_by_a_dead_process.region";
        std::filesystem::copy_file(dir_ + "/open_orders.region", copy, std::filesystem::copy_options::overwrite_existing);
        return copy;
    }

    void TearDown() override {
        std::error_code ec;
        std::filesystem::remove_all(dir_, ec);
    }

    std::string dir_;
    std::vector<std::string> log_;
    pubsub_itc_fw::QuillLogger logger_{pubsub_itc_fw::FwLogLevel::Info, [this](const std::string& record) { log_.push_back(record); }};
    OrderBook book_;
    RecordingOutputs outputs_;
    ReportIdentifiers identifiers_{test_secret()};
    MatchingEngineStateMachine machine_{book_, identifiers_, outputs_, logger_};
    // For a second state machine in a test, as a second engine would hold its own.
    ReportIdentifiers second_identifiers_{test_secret()};
};

// ---- live new orders --------------------------------------------------------------------

TEST_F(MatchingEngineStateMachineTest, AcceptsANewOrderOntoTheBookAndAcknowledgesIt) {
    machine_.apply_new_order(new_order("ORD-1"), 5, taken_at, trading_day, member, CommandSource::live);

    ASSERT_EQ(outputs_.reports.size(), 1U);
    const RecordedReport& report = outputs_.reports[0];
    EXPECT_EQ(report.exec_type, pubsub_itc_fw_app::ExecType::New);
    EXPECT_EQ(report.ord_status, pubsub_itc_fw_app::OrdStatus::New);
    EXPECT_EQ(report.order_id, order_id_of(5)) << "an OrderID is made from the sequence number of the new order that placed it";
    EXPECT_EQ(report.exec_id, exec_id_of(5, 0)) << "an ExecID is made from the sequence number of its command and its place among the command's reports";
    EXPECT_EQ(report.cl_ord_id, "ORD-1");
    EXPECT_EQ(report.leaves_qty, "100");
    EXPECT_EQ(report.transact_time, taken_at) << "the report carries the time it was given, not a clock of its own";
    EXPECT_EQ(report.sequence_number, 5);
    EXPECT_EQ(report.comp_id, "MEMBER-A");
    EXPECT_EQ(report.repeat, ReportIsRepeat::no);

    EXPECT_TRUE(book_.contains(OrderKey::make(member, "ORD-1")));
    EXPECT_EQ(book_.published(), 5) << "the book is published to the order once its report has been sent";
    EXPECT_EQ(outputs_.accepted, 1);
    ASSERT_EQ(outputs_.outcomes.size(), 1U);
    EXPECT_EQ(outputs_.outcomes[0].outcome, pubsub_itc_fw_app::OrderOutcomeKind::Accepted);
    EXPECT_EQ(machine_.highest_applied(), 5);
}

// The recorder of the venue's orders sees only the report, and publishes every field of the order from it (R-0237).
TEST_F(MatchingEngineStateMachineTest, TheReportAcceptingAnOrderCarriesTheFieldsTheEngineDoesNotUse) {
    pubsub_itc_fw_app::NewOrderSingleView order = new_order("ORD-1");
    order.has_stop_px = true;
    order.stop_px = "the order's StopPx";
    order.has_account = true;
    order.account = "the order's Account";
    order.has_min_qty = true;
    order.min_qty = "the order's MinQty";
    order.has_max_floor = true;
    order.max_floor = "the order's MaxFloor";
    order.has_security_id = true;
    order.security_id = "the order's SecurityID";
    order.has_security_id_source = true;
    order.security_id_source = "the order's SecurityIDSource";
    order.has_ex_destination = true;
    order.ex_destination = "the order's ExDestination";
    order.has_exec_inst = true;
    order.exec_inst = "the order's ExecInst";
    order.has_text = true;
    order.text = "the order's Text";
    const std::map<std::string, std::string> sent = other_terms_of(order);
    ASSERT_EQ(sent.size(), 9U);
    machine_.apply_new_order(order, 1, taken_at, trading_day, member, CommandSource::live);

    ASSERT_EQ(outputs_.reports.size(), 1U);
    EXPECT_EQ(outputs_.reports[0].exec_type, pubsub_itc_fw_app::ExecType::New);
    EXPECT_EQ(outputs_.reports[0].other_terms, sent);
}

TEST_F(MatchingEngineStateMachineTest, TheReportAcceptingAnOrderLeavesOutTheFieldsTheOrderDidNotHave) {
    machine_.apply_new_order(new_order("ORD-1"), 1, taken_at, trading_day, member, CommandSource::live);

    ASSERT_EQ(outputs_.reports.size(), 1U);
    EXPECT_TRUE(outputs_.reports[0].other_terms.empty());
}

TEST_F(MatchingEngineStateMachineTest, NamesOrdersAndReportsByTheSequenceNumbersOfTheirCommands) {
    machine_.apply_new_order(new_order("ORD-1"), 1, taken_at, trading_day, member, CommandSource::live);
    machine_.apply_new_order(new_order("ORD-2"), 2, taken_at, trading_day, member, CommandSource::live);

    ASSERT_EQ(outputs_.reports.size(), 2U);
    EXPECT_EQ(outputs_.reports[1].order_id, order_id_of(2));
    EXPECT_EQ(outputs_.reports[1].exec_id, exec_id_of(2, 0));
}

TEST_F(MatchingEngineStateMachineTest, RefusesASecondOrderWithTheSameClOrdIdFromTheSameSession) {
    machine_.apply_new_order(new_order("ORD-1"), 1, taken_at, trading_day, member, CommandSource::live);
    machine_.apply_new_order(new_order("ORD-1"), 2, taken_at, trading_day, member, CommandSource::live);

    ASSERT_EQ(outputs_.reports.size(), 2U);
    const RecordedReport& refusal = outputs_.reports[1];
    EXPECT_EQ(refusal.exec_type, pubsub_itc_fw_app::ExecType::Rejected);
    EXPECT_EQ(refusal.order_id, "NONE");
    EXPECT_TRUE(refusal.has_ord_rej_reason);
    EXPECT_EQ(refusal.ord_rej_reason, pubsub_itc_fw_app::OrdRejReason::DuplicateOrder);
    EXPECT_EQ(outputs_.accepted, 1);
    EXPECT_EQ(outputs_.outcomes.back().outcome, pubsub_itc_fw_app::OrderOutcomeKind::RefusedDuplicate);
    EXPECT_EQ(book_.published(), 1) << "a live refusal changes nothing and is not published, so a restart applies it again";
}

TEST_F(MatchingEngineStateMachineTest, TheSameClOrdIdFromAnotherSessionIsAnotherOrder) {
    machine_.apply_new_order(new_order("ORD-1"), 1, taken_at, trading_day, member, CommandSource::live);
    machine_.apply_new_order(new_order("ORD-1"), 2, taken_at, trading_day, other_member, CommandSource::live);

    ASSERT_EQ(outputs_.reports.size(), 2U);
    EXPECT_EQ(outputs_.reports[1].exec_type, pubsub_itc_fw_app::ExecType::New);
    EXPECT_EQ(book_.size(), 2U);
}

TEST_F(MatchingEngineStateMachineTest, RefusesAnOrderWhoseSequenceNumberDoesNotGoForward) {
    machine_.apply_new_order(new_order("ORD-1"), 7, taken_at, trading_day, member, CommandSource::live);
    machine_.apply_new_order(new_order("ORD-2"), 7, taken_at, trading_day, member, CommandSource::live);

    ASSERT_EQ(outputs_.reports.size(), 2U);
    EXPECT_EQ(outputs_.reports[1].exec_type, pubsub_itc_fw_app::ExecType::Rejected);
    EXPECT_EQ(outputs_.reports[1].text, "Venue could not process the order: it arrived out of sequence");
    EXPECT_FALSE(book_.contains(OrderKey::make(member, "ORD-2")));
}

TEST_F(MatchingEngineStateMachineTest, RefusesALiveOrderAtOrBelowThePositionACatchUpReached) {
    machine_.note_caught_up_to(10);
    machine_.apply_new_order(new_order("ORD-1"), 10, taken_at, trading_day, member, CommandSource::live);

    ASSERT_EQ(outputs_.reports.size(), 1U);
    EXPECT_EQ(outputs_.reports[0].exec_type, pubsub_itc_fw_app::ExecType::Rejected);
    EXPECT_EQ(book_.size(), 0U);
}

TEST_F(MatchingEngineStateMachineTest, RefusesAClOrdIdLongerThanTheBookHolds) {
    const std::string too_long(fix_order_limits::max_cl_ord_id_length + 1, 'X');
    machine_.apply_new_order(new_order(too_long), 1, taken_at, trading_day, member, CommandSource::live);

    ASSERT_EQ(outputs_.reports.size(), 1U);
    EXPECT_EQ(outputs_.reports[0].exec_type, pubsub_itc_fw_app::ExecType::Rejected);
    EXPECT_EQ(outputs_.reports[0].text, "ClOrdID exceeds maximum length of " + std::to_string(fix_order_limits::max_cl_ord_id_length));
    EXPECT_EQ(book_.size(), 0U);
    EXPECT_EQ(outputs_.outcomes.back().outcome, pubsub_itc_fw_app::OrderOutcomeKind::RefusedTooLong);
}

TEST_F(MatchingEngineStateMachineTest, KeepsASymbolOfTheLongestLengthWhole) {
    // 35 characters, the longest Financial Instrument Short Name (ISO 18774).
    const std::string longest(fix_order_limits::max_symbol_length, 'S');
    pubsub_itc_fw_app::NewOrderSingleView order = new_order("ORD-1");
    order.symbol = longest;
    machine_.apply_new_order(order, 1, taken_at, trading_day, member, CommandSource::live);

    const OrderEntry* entry = book_.find(OrderKey::make(member, "ORD-1"));
    ASSERT_NE(entry, nullptr);
    EXPECT_EQ(entry->get_symbol(), longest) << "the symbol is stored whole, not cut short";
}

TEST_F(MatchingEngineStateMachineTest, RefusesASymbolLongerThanTheBookHolds) {
    const std::string too_long(fix_order_limits::max_symbol_length + 1, 'S');
    pubsub_itc_fw_app::NewOrderSingleView order = new_order("ORD-1");
    order.symbol = too_long;
    machine_.apply_new_order(order, 1, taken_at, trading_day, member, CommandSource::live);

    ASSERT_EQ(outputs_.reports.size(), 1U);
    EXPECT_EQ(outputs_.reports[0].exec_type, pubsub_itc_fw_app::ExecType::Rejected);
    EXPECT_EQ(outputs_.reports[0].text, "Symbol exceeds maximum length of " + std::to_string(fix_order_limits::max_symbol_length));
    EXPECT_EQ(outputs_.reports[0].symbol, too_long) << "the refusal echoes what the member sent";
    EXPECT_EQ(book_.size(), 0U);
    EXPECT_EQ(outputs_.outcomes.back().outcome, pubsub_itc_fw_app::OrderOutcomeKind::RefusedTooLong);
}

TEST_F(MatchingEngineStateMachineTest, RefusesAQuantityOrPriceLongerThanTheBookHolds) {
    const std::string too_long(fix_order_limits::max_order_qty_length + 1, '1');
    machine_.apply_new_order(new_order("ORD-1", too_long), 1, taken_at, trading_day, member, CommandSource::live);
    ASSERT_EQ(outputs_.reports.size(), 1U);
    EXPECT_EQ(outputs_.reports[0].text, "OrderQty exceeds maximum length of " + std::to_string(fix_order_limits::max_order_qty_length));

    pubsub_itc_fw_app::NewOrderSingleView order = new_order("ORD-2");
    const std::string long_price(fix_order_limits::max_price_length + 1, '9');
    order.price = long_price;
    machine_.apply_new_order(order, 2, taken_at, trading_day, member, CommandSource::live);
    ASSERT_EQ(outputs_.reports.size(), 2U);
    EXPECT_EQ(outputs_.reports[1].text, "Price exceeds maximum length of " + std::to_string(fix_order_limits::max_price_length));
    EXPECT_EQ(book_.size(), 0U);
}

TEST_F(MatchingEngineStateMachineTest, RefusesEveryNewOrderWhileHalted) {
    pubsub_itc_fw_app::TechnicalEventView halt{};
    halt.phase = pubsub_itc_fw_app::TradingPhase::Open;
    halt.halted = true;
    halt.trading_day = trading_day;
    halt.reason = pubsub_itc_fw_app::TechnicalEventReason::DeclaredByOperator;
    machine_.apply_technical_event(halt, 1, 0, trading_day, CommandSource::live);
    outputs_.reports.clear();
    machine_.apply_new_order(new_order("ORD-1"), 2, taken_at, trading_day, member, CommandSource::live);

    ASSERT_EQ(outputs_.reports.size(), 1U);
    EXPECT_EQ(outputs_.reports[0].exec_type, pubsub_itc_fw_app::ExecType::Rejected);
    EXPECT_EQ(outputs_.reports[0].ord_rej_reason, pubsub_itc_fw_app::OrdRejReason::ExchangeClosed);
    EXPECT_EQ(outputs_.reports[0].text, "trading is halted");
    EXPECT_EQ(book_.size(), 0U);
    EXPECT_TRUE(machine_.halted());
}

TEST_F(MatchingEngineStateMachineTest, RefusesAnOrderWhenTheRegionIsFull) {
    for (int64_t number = 1; number <= region_capacity; ++number) {
        const std::string cl_ord_id = "ORD-" + std::to_string(number);
        machine_.apply_new_order(new_order(cl_ord_id), number, taken_at, trading_day, member, CommandSource::live);
    }
    machine_.apply_new_order(new_order("ORD-FULL"), region_capacity + 1, taken_at, trading_day, member, CommandSource::live);

    ASSERT_EQ(outputs_.reports.size(), static_cast<size_t>(region_capacity) + 1);
    const RecordedReport& refusal = outputs_.reports.back();
    EXPECT_EQ(refusal.exec_type, pubsub_itc_fw_app::ExecType::Rejected);
    EXPECT_EQ(refusal.text, "the venue is holding as many open orders as it can");
    EXPECT_EQ(outputs_.accepted, region_capacity);
    EXPECT_EQ(outputs_.refused_for_a_full_book, 1);
}

// The sequencer writes the time of every command into its WAL record, so a record with none is the sequencer's
// defect. The engine refuses the command rather than supply a time of its own, which would differ from one engine
// to the next, and the refusal carries the time the command did, zero.
TEST_F(MatchingEngineStateMachineTest, RefusesANewOrderThatCarriesNoTime) {
    machine_.apply_new_order(new_order("ORD-1"), 1, 0, trading_day, member, CommandSource::live);

    ASSERT_EQ(outputs_.reports.size(), 1U);
    EXPECT_EQ(outputs_.reports[0].exec_type, pubsub_itc_fw_app::ExecType::Rejected);
    EXPECT_EQ(outputs_.reports[0].text, "Venue could not process the order: it carried no time");
    EXPECT_EQ(outputs_.reports[0].transact_time, 0);
    EXPECT_EQ(outputs_.reports[0].repeat, ReportIsRepeat::no);
    EXPECT_EQ(book_.size(), 0U);
    EXPECT_EQ(outputs_.accepted, 0);
    EXPECT_EQ(machine_.highest_applied(), 1) << "the command was acted on, by refusing it";
}

TEST_F(MatchingEngineStateMachineTest, ACatchUpRefusesAnOrderThatCarriesNoTimeAsAPossibleRepeatAndPublishes) {
    machine_.apply_new_order(new_order("ORD-1"), 8, 0, trading_day, member, CommandSource::catch_up);

    ASSERT_EQ(outputs_.reports.size(), 1U);
    EXPECT_EQ(outputs_.reports[0].text, "Venue could not process the order: it carried no time");
    EXPECT_EQ(outputs_.reports[0].repeat, ReportIsRepeat::yes);
    EXPECT_EQ(book_.size(), 0U);
    EXPECT_EQ(book_.published(), 8);
}

// The trading date is what the keys of the identifiers come from, so a command without one is refused, as one without
// a time is: it is a defect in the sequencer, and every engine refuses it alike. The refusal carries the command's time.
TEST_F(MatchingEngineStateMachineTest, RefusesANewOrderThatCarriesNoTradingDate) {
    machine_.apply_new_order(new_order("ORD-1"), 1, taken_at, 0, member, CommandSource::live);

    ASSERT_EQ(outputs_.reports.size(), 1U);
    EXPECT_EQ(outputs_.reports[0].exec_type, pubsub_itc_fw_app::ExecType::Rejected);
    EXPECT_EQ(outputs_.reports[0].text, "Venue could not process the order: it carried no trading date");
    EXPECT_EQ(outputs_.reports[0].transact_time, taken_at);
    EXPECT_EQ(book_.size(), 0U);
}

TEST_F(MatchingEngineStateMachineTest, RefusesACancelThatCarriesNoTradingDateAndLeavesTheOrder) {
    machine_.apply_new_order(new_order("ORD-1"), 1, taken_at, trading_day, member, CommandSource::live);
    machine_.apply_cancel(cancel_of("ORD-1", "CXL-1"), 2, taken_at, 0, member, CommandSource::live);

    ASSERT_EQ(outputs_.reports.size(), 2U);
    EXPECT_EQ(outputs_.reports[1].text, "Venue could not process the cancel: it carried no trading date. The order is unchanged");
    EXPECT_TRUE(book_.contains(OrderKey::make(member, "ORD-1")));
}

// Support staff turn an ExecID a member quotes back into the command behind it, with the day key.
TEST_F(MatchingEngineStateMachineTest, AReportsExecIdTurnsBackIntoItsCommandsSequenceNumber) {
    machine_.apply_new_order(new_order("ORD-1"), 41, taken_at, trading_day, member, CommandSource::live);
    machine_.apply_cancel(cancel_of("ORD-1", "CXL-1"), 42, taken_at, trading_day, member, CommandSource::live);

    ASSERT_EQ(outputs_.reports.size(), 2U);
    ReportIdentifiers support(test_secret());
    support.use_trading_date(trading_day);
    const auto accepted = support.position_of(outputs_.reports[0].exec_id);
    const auto cancelled = support.position_of(outputs_.reports[1].exec_id);
    const auto order = support.position_of(outputs_.reports[1].order_id);
    if (!accepted.has_value() || !cancelled.has_value() || !order.has_value()) {
        FAIL() << "an identifier in the reports did not turn back into a position";
    }
    EXPECT_EQ(accepted->sequence_number, 41);
    EXPECT_EQ(cancelled->sequence_number, 42);
    EXPECT_EQ(order->sequence_number, 41) << "the cancel's report names the order by the new order that placed it";
}

// An identifier holds sequence numbers below 2^36. A command beyond that could only be given an identifier another report
// already has, so it is not answered at all, and trading halts.
TEST_F(MatchingEngineStateMachineTest, ACommandBeyondWhatAnIdentifierHoldsIsNotAnsweredAndHaltsTrading) {
    machine_.apply_new_order(new_order("ORD-1"), ReportIdentifiers::sequence_number_limit, taken_at, trading_day, member, CommandSource::live);

    EXPECT_TRUE(outputs_.reports.empty());
    EXPECT_EQ(book_.size(), 0U);
    EXPECT_TRUE(machine_.halted());
}

// ---- a command that fails while it is applied --------------------------------------------

// A failure while one command is applied costs that command, not the engine. Here the failure comes before the command
// has changed the book or been answered, in a duplicate's refusal, so it is rejected to its member as one the venue could
// not process, and the next command is applied as usual.
TEST_F(MatchingEngineStateMachineTest, AFailureBeforeACommandChangesAnythingRejectsThatCommandAndTheNextIsApplied) {
    machine_.apply_new_order(new_order("ORD-1"), 1, taken_at, trading_day, member, CommandSource::live);
    outputs_.fail_next_outcome = true;
    machine_.apply_new_order(new_order("ORD-1"), 2, taken_at, trading_day, member, CommandSource::live);

    ASSERT_EQ(outputs_.reports.size(), 2U);
    const RecordedReport& rejection = outputs_.reports[1];
    EXPECT_EQ(rejection.exec_type, pubsub_itc_fw_app::ExecType::Rejected);
    EXPECT_EQ(rejection.text, "Venue could not process the order");
    EXPECT_EQ(rejection.exec_id, exec_id_of(2, 0));
    EXPECT_EQ(book_.size(), 1U);
    logger_.flush();
    EXPECT_TRUE(std::any_of(log_.begin(), log_.end(), [](const std::string& line) {
        return line.find("command seq=2 failed while it was applied") != std::string::npos && line.find("is rejected to its member") != std::string::npos;
    }));

    machine_.apply_new_order(new_order("ORD-2"), 3, taken_at, trading_day, member, CommandSource::live);
    ASSERT_EQ(outputs_.reports.size(), 3U);
    EXPECT_EQ(outputs_.reports[2].exec_type, pubsub_itc_fw_app::ExecType::New);
    EXPECT_EQ(book_.size(), 2U);
}

// The member is told the order's own status whatever the reason its cancel was refused (R-0151): New while it is open, with
// its OrderID. The sequencer relies on it too, to take another cancel for the order.
TEST_F(MatchingEngineStateMachineTest, EveryRefusalOfACancelGivesTheStatusOfTheOrderAsTheBookHoldsIt) {
    machine_.apply_new_order(new_order("ORD-1", "250"), 1, taken_at, trading_day, member, CommandSource::live);
    const std::string too_long(fix_order_limits::max_cl_ord_id_length + 1, 'X');

    outputs_.fail_next_outcome = true;
    machine_.apply_cancel(cancel_of("NO-SUCH-ORDER", "CXL-2"), 2, taken_at, trading_day, member, CommandSource::live);
    EXPECT_EQ(outputs_.reports.back().ord_status, pubsub_itc_fw_app::OrdStatus::Rejected) << "the book holds no such order";
    EXPECT_EQ(outputs_.reports.back().order_id, "NONE");

    const auto expect_open = [this](int64_t sequence_number, const char* why) {
        const RecordedReport& refusal = outputs_.reports.back();
        EXPECT_EQ(refusal.sequence_number, sequence_number) << why;
        EXPECT_EQ(refusal.exec_type, pubsub_itc_fw_app::ExecType::Rejected) << why;
        EXPECT_EQ(refusal.ord_status, pubsub_itc_fw_app::OrdStatus::New) << why;
        EXPECT_EQ(refusal.order_id, order_id_of(1)) << why;
        EXPECT_EQ(refusal.leaves_qty, "250") << why;
        EXPECT_TRUE(book_.contains(OrderKey::make(member, "ORD-1"))) << why;
    };
    pubsub_itc_fw_app::OrderCancelRequestView wrong_side = cancel_of("ORD-1", "CXL-3");
    wrong_side.side = pubsub_itc_fw_app::Side::Sell;
    outputs_.fail_next_outcome = true;
    machine_.apply_cancel(wrong_side, 3, taken_at, trading_day, member, CommandSource::live);
    EXPECT_EQ(outputs_.reports.back().text, "Venue could not process the cancel. The order is unchanged");
    expect_open(3, "applying the cancel failed");

    machine_.apply_cancel(cancel_of("ORD-1", "CXL-4"), 4, 0, trading_day, member, CommandSource::live);
    expect_open(4, "the cancel carried no time");
    machine_.apply_cancel(cancel_of("ORD-1", too_long), 5, taken_at, trading_day, member, CommandSource::live);
    expect_open(5, "the cancel's own ClOrdID is too long");
}

// Here the failure comes after the order was put on the book, in sending its acknowledgement. A rejection would then
// contradict a book that holds the order, so nothing more is sent: the order stands, and the book is published to it.
TEST_F(MatchingEngineStateMachineTest, AFailureAfterTheBookChangedLeavesTheChangeAndSendsNoRejection) {
    outputs_.fail_next_report = true;
    machine_.apply_new_order(new_order("ORD-1"), 1, taken_at, trading_day, member, CommandSource::live);

    EXPECT_TRUE(outputs_.reports.empty());
    EXPECT_TRUE(book_.contains(OrderKey::make(member, "ORD-1")));
    EXPECT_EQ(book_.published(), 1);
    EXPECT_TRUE(book_.consistency_problem().empty());

    machine_.apply_cancel(cancel_of("ORD-1", "CXL-1"), 2, taken_at, trading_day, member, CommandSource::live);
    ASSERT_EQ(outputs_.reports.size(), 1U);
    EXPECT_EQ(outputs_.reports[0].exec_type, pubsub_itc_fw_app::ExecType::Canceled);
}

// ---- live cancels -----------------------------------------------------------------------

TEST_F(MatchingEngineStateMachineTest, RefusesACancelThatCarriesNoTimeAndLeavesTheOrder) {
    machine_.apply_new_order(new_order("ORD-1"), 1, taken_at, trading_day, member, CommandSource::live);
    machine_.apply_cancel(cancel_of("ORD-1", "CXL-1"), 2, 0, trading_day, member, CommandSource::live);

    ASSERT_EQ(outputs_.reports.size(), 2U);
    EXPECT_EQ(outputs_.reports[1].text, "Venue could not process the cancel: it carried no time. The order is unchanged");
    EXPECT_EQ(outputs_.reports[1].orig_cl_ord_id, "ORD-1");
    EXPECT_EQ(outputs_.reports[1].transact_time, 0);
    EXPECT_TRUE(book_.contains(OrderKey::make(member, "ORD-1")));
}

TEST_F(MatchingEngineStateMachineTest, ACatchUpRefusesACancelThatCarriesNoTimeAndLeavesTheOrder) {
    machine_.apply_new_order(new_order("ORD-1"), 1, taken_at, trading_day, member, CommandSource::catch_up);
    machine_.apply_cancel(cancel_of("ORD-1", "CXL-1"), 2, 0, trading_day, member, CommandSource::catch_up);

    ASSERT_EQ(outputs_.reports.size(), 2U);
    EXPECT_EQ(outputs_.reports[1].exec_type, pubsub_itc_fw_app::ExecType::Rejected);
    EXPECT_EQ(outputs_.reports[1].repeat, ReportIsRepeat::yes);
    EXPECT_TRUE(book_.contains(OrderKey::make(member, "ORD-1")));
    EXPECT_EQ(book_.published(), 2);
}

TEST_F(MatchingEngineStateMachineTest, CancelsAnOpenOrderAndReportsItsTerms) {
    machine_.apply_new_order(new_order("ORD-1", "250"), 1, taken_at, trading_day, member, CommandSource::live);
    machine_.apply_cancel(cancel_of("ORD-1", "CXL-1"), 2, taken_at + 1, trading_day, member, CommandSource::live);

    ASSERT_EQ(outputs_.reports.size(), 2U);
    const RecordedReport& cancelled = outputs_.reports[1];
    EXPECT_EQ(cancelled.exec_type, pubsub_itc_fw_app::ExecType::Canceled);
    EXPECT_EQ(cancelled.order_id, order_id_of(1)) << "the report names the order cancelled";
    EXPECT_EQ(cancelled.exec_id, exec_id_of(2, 0)) << "the report is named by the cancel's own sequence number";
    EXPECT_EQ(cancelled.cl_ord_id, "CXL-1");
    EXPECT_EQ(cancelled.orig_cl_ord_id, "ORD-1");
    EXPECT_EQ(cancelled.order_qty, "250") << "the quantity comes from the order on the book, not the cancel";
    EXPECT_EQ(cancelled.transact_time, taken_at + 1);
    EXPECT_FALSE(book_.contains(OrderKey::make(member, "ORD-1")));
    EXPECT_EQ(book_.published(), 2);
    EXPECT_EQ(outputs_.outcomes.back().outcome, pubsub_itc_fw_app::OrderOutcomeKind::Cancelled);
}

TEST_F(MatchingEngineStateMachineTest, RefusesACancelWhoseSymbolOrSideIsNotTheOrdersAndLeavesTheOrderOpen) {
    struct Case {
        std::string_view symbol;
        pubsub_itc_fw_app::Side side;
        std::string_view text;
    };
    const Case cases[] = {
        {"BP.L", pubsub_itc_fw_app::Side::Buy, "Symbol differs from the order's. The order is unchanged"},
        {"VOD.LN", pubsub_itc_fw_app::Side::Buy, "Symbol differs from the order's. The order is unchanged"},
        {"VOD.L", pubsub_itc_fw_app::Side::Sell, "Side differs from the order's. The order is unchanged"},
        {"BP.L", pubsub_itc_fw_app::Side::Sell, "Symbol and Side differ from the order's. The order is unchanged"},
    };
    machine_.apply_new_order(new_order("ORD-1", "250"), 1, taken_at, trading_day, member, CommandSource::live);
    int64_t sequence_number = 2;
    for (const Case& test_case : cases) {
        pubsub_itc_fw_app::OrderCancelRequestView cancel = cancel_of("ORD-1", "");
        const std::string cl_ord_id = "CXL-" + std::to_string(sequence_number);
        cancel.cl_ord_id = cl_ord_id;
        cancel.symbol = test_case.symbol;
        cancel.side = test_case.side;
        machine_.apply_cancel(cancel, sequence_number, taken_at, trading_day, member, CommandSource::live);

        const RecordedReport& refusal = outputs_.reports.back();
        EXPECT_EQ(refusal.sequence_number, sequence_number);
        EXPECT_EQ(refusal.exec_type, pubsub_itc_fw_app::ExecType::Rejected);
        EXPECT_EQ(refusal.ord_status, pubsub_itc_fw_app::OrdStatus::New) << "the order is still open, and the member is told so";
        EXPECT_EQ(refusal.order_id, order_id_of(1));
        EXPECT_EQ(refusal.leaves_qty, "250");
        EXPECT_EQ(refusal.ord_rej_reason, pubsub_itc_fw_app::OrdRejReason::Other);
        EXPECT_EQ(refusal.text, test_case.text);
        EXPECT_EQ(refusal.orig_cl_ord_id, "ORD-1") << "carried so the gateway answers with an OrderCancelReject";
        EXPECT_EQ(outputs_.outcomes.back().outcome, pubsub_itc_fw_app::OrderOutcomeKind::CancelRefusedMismatch);
        EXPECT_TRUE(book_.contains(OrderKey::make(member, "ORD-1")));
        ++sequence_number;
    }
    machine_.apply_cancel(cancel_of("ORD-1", "CXL-RIGHT"), sequence_number, taken_at, trading_day, member, CommandSource::live);
    EXPECT_FALSE(book_.contains(OrderKey::make(member, "ORD-1"))) << "a cancel that names the order correctly still cancels it";
}

TEST_F(MatchingEngineStateMachineTest, ACatchUpRefusesACancelWhoseSideIsNotTheOrdersAsALiveCancelIs) {
    machine_.apply_new_order(new_order("ORD-1"), 1, taken_at, trading_day, member, CommandSource::catch_up);
    pubsub_itc_fw_app::OrderCancelRequestView cancel = cancel_of("ORD-1", "CXL-1");
    cancel.side = pubsub_itc_fw_app::Side::Sell;
    machine_.apply_cancel(cancel, 2, taken_at, trading_day, member, CommandSource::catch_up);

    EXPECT_EQ(outputs_.reports.back().exec_type, pubsub_itc_fw_app::ExecType::Rejected);
    EXPECT_EQ(outputs_.reports.back().repeat, ReportIsRepeat::yes);
    EXPECT_TRUE(book_.contains(OrderKey::make(member, "ORD-1")));
    EXPECT_EQ(book_.published(), 2) << "the book has reached the refused command's position";
}

TEST_F(MatchingEngineStateMachineTest, RefusesACancelOfAnOrderTheBookDoesNotHold) {
    machine_.apply_cancel(cancel_of("ORD-9", "CXL-1"), 1, taken_at, trading_day, member, CommandSource::live);

    ASSERT_EQ(outputs_.reports.size(), 1U);
    EXPECT_EQ(outputs_.reports[0].exec_type, pubsub_itc_fw_app::ExecType::Rejected);
    EXPECT_EQ(outputs_.reports[0].ord_rej_reason, pubsub_itc_fw_app::OrdRejReason::UnknownOrder);
    EXPECT_EQ(outputs_.reports[0].orig_cl_ord_id, "ORD-9") << "carried so the gateway answers with an OrderCancelReject";
    EXPECT_EQ(outputs_.outcomes.back().outcome, pubsub_itc_fw_app::OrderOutcomeKind::CancelRefusedUnknown);
}

TEST_F(MatchingEngineStateMachineTest, ACancelFromAnotherSessionDoesNotFindTheOrder) {
    machine_.apply_new_order(new_order("ORD-1"), 1, taken_at, trading_day, member, CommandSource::live);
    machine_.apply_cancel(cancel_of("ORD-1", "CXL-1"), 2, taken_at, trading_day, other_member, CommandSource::live);

    ASSERT_EQ(outputs_.reports.size(), 2U);
    EXPECT_EQ(outputs_.reports[1].ord_rej_reason, pubsub_itc_fw_app::OrdRejReason::UnknownOrder);
    EXPECT_TRUE(book_.contains(OrderKey::make(member, "ORD-1")));
}

TEST_F(MatchingEngineStateMachineTest, RefusesACancelWhoseSequenceNumberDoesNotGoForward) {
    machine_.apply_new_order(new_order("ORD-1"), 4, taken_at, trading_day, member, CommandSource::live);
    machine_.apply_cancel(cancel_of("ORD-1", "CXL-1"), 3, taken_at, trading_day, member, CommandSource::live);

    ASSERT_EQ(outputs_.reports.size(), 2U);
    EXPECT_EQ(outputs_.reports[1].text, "Venue could not process the cancel: it arrived out of sequence. The order is unchanged");
    EXPECT_TRUE(book_.contains(OrderKey::make(member, "ORD-1")));
}

// ---- catch-up ---------------------------------------------------------------------------

TEST_F(MatchingEngineStateMachineTest, ACatchUpAppliesAnOrderAndReportsItAsAPossibleRepeat) {
    machine_.apply_new_order(new_order("ORD-1"), 3, taken_at, trading_day, member, CommandSource::catch_up);

    ASSERT_EQ(outputs_.reports.size(), 1U);
    EXPECT_EQ(outputs_.reports[0].exec_type, pubsub_itc_fw_app::ExecType::New);
    EXPECT_EQ(outputs_.reports[0].repeat, ReportIsRepeat::yes);
    EXPECT_TRUE(book_.contains(OrderKey::make(member, "ORD-1")));
    EXPECT_EQ(book_.published(), 3);
    EXPECT_EQ(outputs_.accepted, 0) << "an order applied from a catch-up is not counted as processed";
    EXPECT_EQ(machine_.highest_applied(), 3) << "a command applied by a catch-up is applied, whether or not the catch-up completes";
}

// The halt is set by a command at a position in the WAL, so an engine catching up meets it where the engine that applied
// it live did, and refuses the orders after it as that engine did.
TEST_F(MatchingEngineStateMachineTest, ACatchUpRefusesANewOrderWhileHaltedAsTheLiveEngineDid) {
    OrderBook caught_up_book;
    caught_up_book.open(dir_ + "/caught_up.region", region_capacity, map_capacity);
    RecordingOutputs caught_up_outputs;
    MatchingEngineStateMachine caught_up{caught_up_book, second_identifiers_, caught_up_outputs, logger_};

    for (MatchingEngineStateMachine* machine : {&machine_, &caught_up}) {
        const CommandSource source = machine == &machine_ ? CommandSource::live : CommandSource::catch_up;
        machine->apply_new_order(new_order("ORD-1"), 1, taken_at, trading_day, member, source);
        machine->apply_cancel_book(std::numeric_limits<int64_t>::max(), 2, taken_at, trading_day, source);
        machine->apply_technical_event(halt_for_recovery(), 3, 0, trading_day, source);
        machine->apply_new_order(new_order("ORD-2"), 4, taken_at, trading_day, member, source);
    }

    ASSERT_EQ(caught_up_outputs.reports.size(), 3U);
    EXPECT_EQ(caught_up_outputs.reports[2].exec_type, pubsub_itc_fw_app::ExecType::Rejected);
    EXPECT_EQ(caught_up_outputs.reports[2].text, "trading is halted");
    ASSERT_EQ(outputs_.reports.size(), caught_up_outputs.reports.size());
    for (size_t index = 0; index < outputs_.reports.size(); ++index) {
        EXPECT_EQ(outputs_.reports[index].exec_id, caught_up_outputs.reports[index].exec_id) << "report " << index;
        EXPECT_EQ(outputs_.reports[index].exec_type, caught_up_outputs.reports[index].exec_type) << "report " << index;
    }
    EXPECT_TRUE(caught_up.halted());
    EXPECT_EQ(caught_up_book.size(), 0U);
}

// A cancel of the book never halts, however many orders it cancels: when the venue halts, a TechnicalEvent says so.
TEST_F(MatchingEngineStateMachineTest, ACancelBookCommandLeavesTradingAsItWas) {
    machine_.apply_new_order(new_order("ORD-1"), 1, taken_at, trading_day, member, CommandSource::live);
    const MatchingEngineStateMachine::BookCancelledByCommand result =
        machine_.apply_cancel_book(std::numeric_limits<int64_t>::max(), 2, taken_at, trading_day, CommandSource::live);
    EXPECT_EQ(result.reports_sent, 1);
    EXPECT_FALSE(machine_.halted());
}

// The halt is kept in the region with the orders, because an engine that restarts resumes from the published position and
// is not sent the command again.
TEST_F(MatchingEngineStateMachineTest, TheHaltIsFoundInTheRegionByTheNextProcessToOpenIt) {
    machine_.apply_new_order(new_order("ORD-1"), 1, taken_at, trading_day, member, CommandSource::live);
    machine_.apply_technical_event(halt_for_recovery(), 2, 0, trading_day, CommandSource::live);
    ASSERT_TRUE(machine_.halted());

    OrderBook reopened;
    ASSERT_TRUE(reopened.open(region_as_a_dead_process_left_it(), region_capacity, map_capacity));
    EXPECT_TRUE(reopened.halted());
    EXPECT_EQ(reopened.published(), 2);
}

// The command being applied is kept in the region, so that the next process to open it knows the one before died applying
// it (docs/availability/voided_commands.md, section 4.1); and zero there means it was not applying one.
TEST_F(MatchingEngineStateMachineTest, TheCommandBeingAppliedIsFoundInTheRegionByTheNextProcessToOpenIt) {
    book_.set_applying(7);
    {
        OrderBook reopened;
        ASSERT_TRUE(reopened.open(region_as_a_dead_process_left_it(), region_capacity, map_capacity));
        EXPECT_EQ(reopened.applying_when_opened(), 7);
    }
    book_.set_applying(0);
    OrderBook reopened;
    ASSERT_TRUE(reopened.open(region_as_a_dead_process_left_it(), region_capacity, map_capacity));
    EXPECT_EQ(reopened.applying_when_opened(), 0);
}

pubsub_itc_fw_app::TechnicalEventView technical_event(bool halted, int32_t day) {
    pubsub_itc_fw_app::TechnicalEventView view{};
    view.phase = pubsub_itc_fw_app::TradingPhase::Open;
    view.halted = halted;
    view.trading_day = day;
    view.reason = halted ? pubsub_itc_fw_app::TechnicalEventReason::DeclaredByOperator : pubsub_itc_fw_app::TechnicalEventReason::LiftedByOperator;
    return view;
}

// The technical event says whether trading is halted. While halted, a new order is refused and a cancel is still carried
// out, so that a member can always take its orders off the book; one that is not halted lifts the halt.
TEST_F(MatchingEngineStateMachineTest, ATechnicalEventHaltsAndLiftsAndACancelIsCarriedOutWhileHalted) {
    machine_.apply_new_order(new_order("ORD-1"), 1, taken_at, trading_day, member, CommandSource::live);
    const MatchingEngineStateMachine::TechnicalEventApplied halt =
        machine_.apply_technical_event(technical_event(true, trading_day), 2, 0, trading_day, CommandSource::live);
    EXPECT_TRUE(halt.applied);
    EXPECT_TRUE(halt.halt_changed);
    EXPECT_TRUE(machine_.halted());
    EXPECT_EQ(book_.published(), 2);
    outputs_.reports.clear();

    machine_.apply_new_order(new_order("ORD-2"), 3, taken_at, trading_day, member, CommandSource::live);
    machine_.apply_cancel(cancel_of("ORD-1", "CXL-1"), 4, taken_at, trading_day, member, CommandSource::live);
    ASSERT_EQ(outputs_.reports.size(), 2U);
    EXPECT_EQ(outputs_.reports[0].exec_type, pubsub_itc_fw_app::ExecType::Rejected);
    EXPECT_EQ(outputs_.reports[1].exec_type, pubsub_itc_fw_app::ExecType::Canceled) << "a cancel is carried out while halted";

    const MatchingEngineStateMachine::TechnicalEventApplied lift =
        machine_.apply_technical_event(technical_event(false, trading_day), 5, 0, trading_day, CommandSource::live);
    EXPECT_TRUE(lift.halt_changed);
    EXPECT_FALSE(machine_.halted());
    outputs_.reports.clear();
    machine_.apply_new_order(new_order("ORD-3"), 6, taken_at, trading_day, member, CommandSource::live);
    ASSERT_EQ(outputs_.reports.size(), 1U);
    EXPECT_EQ(outputs_.reports[0].exec_type, pubsub_itc_fw_app::ExecType::New);
}

// A halt declared for one trading day cannot stop trading on a later one.
TEST_F(MatchingEngineStateMachineTest, ATechnicalEventForAnOlderTradingDayIsRefused) {
    const MatchingEngineStateMachine::TechnicalEventApplied result =
        machine_.apply_technical_event(technical_event(true, trading_day - 1), 1, 0, trading_day, CommandSource::live);
    EXPECT_FALSE(result.applied);
    EXPECT_FALSE(machine_.halted());
    EXPECT_EQ(book_.published(), 1) << "published all the same, so a restart does not meet it as new";
}

pubsub_itc_fw_app::TechnicalEventView entering(pubsub_itc_fw_app::TradingPhase phase, bool halted = false) {
    pubsub_itc_fw_app::TechnicalEventView view{};
    view.phase = phase;
    view.halted = halted;
    view.trading_day = trading_day;
    view.reason = halted ? pubsub_itc_fw_app::TechnicalEventReason::DeclaredByOperator : pubsub_itc_fw_app::TechnicalEventReason::RequestedByOperator;
    return view;
}

// The close cancels every order on the book, in the order they were placed, each with a report to its member that
// answers the close: sent with the close's sequence number, and named by it and the report's place.
TEST_F(MatchingEngineStateMachineTest, TheCloseCancelsEveryOpenOrderWithAReportAnsweringIt) {
    machine_.apply_new_order(new_order("ORD-B"), 2, taken_at, trading_day, other_member, CommandSource::live);
    machine_.apply_new_order(new_order("ORD-A"), 3, taken_at, trading_day, member, CommandSource::live);
    outputs_.reports.clear();

    const MatchingEngineStateMachine::TechnicalEventApplied result =
        machine_.apply_technical_event(entering(pubsub_itc_fw_app::TradingPhase::Closed), 4, taken_at + 9, trading_day, CommandSource::live);

    EXPECT_TRUE(result.applied);
    EXPECT_EQ(result.orders_cancelled, 2);
    ASSERT_EQ(outputs_.reports.size(), 2U);
    EXPECT_EQ(outputs_.reports[0].cl_ord_id, "ORD-B") << "in the order the orders were placed";
    EXPECT_EQ(outputs_.reports[0].comp_id, "MEMBER-B");
    EXPECT_EQ(outputs_.reports[0].exec_id, exec_id_of(4, 0));
    EXPECT_EQ(outputs_.reports[1].cl_ord_id, "ORD-A");
    EXPECT_EQ(outputs_.reports[1].exec_id, exec_id_of(4, 1));
    for (const RecordedReport& report : outputs_.reports) {
        EXPECT_EQ(report.exec_type, pubsub_itc_fw_app::ExecType::Canceled);
        EXPECT_EQ(report.sequence_number, 4) << "each report answers the close";
        EXPECT_EQ(report.transact_time, taken_at + 9) << "the time the close carries";
        EXPECT_EQ(report.repeat, ReportIsRepeat::no);
    }
    EXPECT_EQ(book_.size(), 0U);
    EXPECT_EQ(book_.published(), 4);
    EXPECT_TRUE(book_.consistency_problem().empty());
}

// Only the closed phase cancels: the other phases leave the book as it is.
TEST_F(MatchingEngineStateMachineTest, NoPhaseButTheClosedOneCancelsAnOrder) {
    machine_.apply_new_order(new_order("ORD-1"), 1, taken_at, trading_day, member, CommandSource::live);
    outputs_.reports.clear();
    int64_t seq_no = 2;
    for (const pubsub_itc_fw_app::TradingPhase phase :
         {pubsub_itc_fw_app::TradingPhase::StartOfDay, pubsub_itc_fw_app::TradingPhase::PreOpen, pubsub_itc_fw_app::TradingPhase::Open,
          pubsub_itc_fw_app::TradingPhase::EndOfDayBegin, pubsub_itc_fw_app::TradingPhase::EndOfDayEnd}) {
        EXPECT_EQ(machine_.apply_technical_event(entering(phase), seq_no++, taken_at, trading_day, CommandSource::live).orders_cancelled, 0);
    }
    EXPECT_TRUE(outputs_.reports.empty());
    EXPECT_EQ(book_.size(), 1U);
}

// The close cancels while trading is halted by an operator: a halt must not keep orders open overnight.
TEST_F(MatchingEngineStateMachineTest, TheCloseCancelsWhileHalted) {
    machine_.apply_new_order(new_order("ORD-1"), 1, taken_at, trading_day, member, CommandSource::live);
    machine_.apply_technical_event(entering(pubsub_itc_fw_app::TradingPhase::Open, true), 2, taken_at, trading_day, CommandSource::live);
    outputs_.reports.clear();
    const MatchingEngineStateMachine::TechnicalEventApplied result =
        machine_.apply_technical_event(entering(pubsub_itc_fw_app::TradingPhase::Closed, true), 3, taken_at, trading_day, CommandSource::live);
    EXPECT_EQ(result.orders_cancelled, 1);
    EXPECT_TRUE(machine_.halted());
    EXPECT_EQ(book_.size(), 0U);
}

// An engine that meets the close in a catch-up cancels the same orders with the same reports, marked as possible
// repeats, and the close is applied once.
TEST_F(MatchingEngineStateMachineTest, TheCloseCancelsAlikeLiveAndFromACatchUpAndOnce) {
    OrderBook caught_up_book;
    caught_up_book.open(dir_ + "/caught_up.region", region_capacity, map_capacity);
    RecordingOutputs caught_up_outputs;
    MatchingEngineStateMachine caught_up{caught_up_book, second_identifiers_, caught_up_outputs, logger_};

    for (MatchingEngineStateMachine* machine : {&machine_, &caught_up}) {
        const CommandSource source = machine == &machine_ ? CommandSource::live : CommandSource::catch_up;
        machine->apply_new_order(new_order("ORD-1"), 1, taken_at, trading_day, member, source);
        machine->apply_new_order(new_order("ORD-2"), 2, taken_at, trading_day, other_member, source);
        EXPECT_EQ(machine->apply_technical_event(entering(pubsub_itc_fw_app::TradingPhase::Closed), 3, taken_at, trading_day, source).orders_cancelled, 2);
    }
    EXPECT_FALSE(machine_.apply_technical_event(entering(pubsub_itc_fw_app::TradingPhase::Closed), 3, taken_at, trading_day, CommandSource::catch_up).applied)
        << "applied once, by its sequence number";

    ASSERT_EQ(outputs_.reports.size(), caught_up_outputs.reports.size());
    for (size_t index = 0; index < outputs_.reports.size(); ++index) {
        EXPECT_EQ(outputs_.reports[index].exec_id, caught_up_outputs.reports[index].exec_id) << "report " << index;
        EXPECT_EQ(outputs_.reports[index].sequence_number, caught_up_outputs.reports[index].sequence_number) << "report " << index;
    }
    EXPECT_EQ(caught_up_outputs.reports.back().repeat, ReportIsRepeat::yes);
    EXPECT_EQ(caught_up_book.size(), 0U);
}

// A halt met during a catch-up halts the engine catching up, as it halted the engine that applied it live.
TEST_F(MatchingEngineStateMachineTest, AHaltAppliedDuringACatchUpHalts) {
    machine_.apply_technical_event(technical_event(true, trading_day), 1, 0, trading_day, CommandSource::catch_up);
    EXPECT_TRUE(machine_.halted());
}

TEST_F(MatchingEngineStateMachineTest, ACatchUpRefusesAnOverLongClOrdIdAsAPossibleRepeatAndPublishes) {
    const std::string too_long(fix_order_limits::max_cl_ord_id_length + 1, 'X');
    machine_.apply_new_order(new_order(too_long), 6, taken_at, trading_day, member, CommandSource::catch_up);

    ASSERT_EQ(outputs_.reports.size(), 1U);
    EXPECT_EQ(outputs_.reports[0].exec_type, pubsub_itc_fw_app::ExecType::Rejected);
    EXPECT_EQ(outputs_.reports[0].repeat, ReportIsRepeat::yes);
    EXPECT_EQ(book_.published(), 6);
}

TEST_F(MatchingEngineStateMachineTest, ACatchUpCancelOfAnOpenOrderIsReportedAsAPossibleRepeat) {
    machine_.apply_new_order(new_order("ORD-1"), 1, taken_at, trading_day, member, CommandSource::catch_up);
    machine_.apply_cancel(cancel_of("ORD-1", "CXL-1"), 2, taken_at, trading_day, member, CommandSource::catch_up);

    ASSERT_EQ(outputs_.reports.size(), 2U);
    EXPECT_EQ(outputs_.reports[1].exec_type, pubsub_itc_fw_app::ExecType::Canceled);
    EXPECT_EQ(outputs_.reports[1].order_id, order_id_of(1));
    EXPECT_EQ(outputs_.reports[1].repeat, ReportIsRepeat::yes);
    EXPECT_EQ(book_.size(), 0U);
}

// A catch-up can deliver records the engine has already acted on live. They are not applied again: no second report,
// no refusal as a duplicate, and the published position does not move back.
TEST_F(MatchingEngineStateMachineTest, ACatchUpDoesNotApplyAgainACommandAlreadyActedOn) {
    machine_.apply_new_order(new_order("ORD-1"), 5, taken_at, trading_day, member, CommandSource::live);
    machine_.apply_new_order(new_order("ORD-2"), 6, taken_at, trading_day, member, CommandSource::live);
    machine_.apply_cancel(cancel_of("ORD-1", "CXL-1"), 7, taken_at, trading_day, member, CommandSource::live);
    outputs_.reports.clear();
    outputs_.outcomes.clear();

    machine_.apply_new_order(new_order("ORD-1"), 5, taken_at, trading_day, member, CommandSource::catch_up);
    machine_.apply_new_order(new_order("ORD-2"), 6, taken_at, trading_day, member, CommandSource::catch_up);
    machine_.apply_cancel(cancel_of("ORD-1", "CXL-1"), 7, taken_at, trading_day, member, CommandSource::catch_up);
    EXPECT_TRUE(outputs_.reports.empty()) << "a record already acted on produces no report";
    EXPECT_TRUE(outputs_.outcomes.empty());
    EXPECT_EQ(book_.size(), 1U);
    EXPECT_EQ(book_.published(), 7);

    machine_.apply_new_order(new_order("ORD-3"), 8, taken_at, trading_day, member, CommandSource::catch_up);
    ASSERT_EQ(outputs_.reports.size(), 1U) << "a record above what was acted on is applied";
    EXPECT_EQ(outputs_.reports[0].exec_type, pubsub_itc_fw_app::ExecType::New);
    EXPECT_EQ(book_.published(), 8);
}

// A catch-up cut short, by a lost connection or a count that did not match, is asked for again, and the answer can bring
// records an earlier, incomplete catch-up applied. They are not applied again: applied twice, an order on the book would be
// refused as a duplicate and a cancel already done refused, each with a report to the member (BUG-0212).
TEST_F(MatchingEngineStateMachineTest, ACatchUpDoesNotApplyAgainACommandAnEarlierCatchUpApplied) {
    machine_.apply_new_order(new_order("ORD-1"), 5, taken_at, trading_day, member, CommandSource::catch_up);
    machine_.apply_new_order(new_order("ORD-2"), 6, taken_at, trading_day, member, CommandSource::catch_up);
    machine_.apply_cancel(cancel_of("ORD-1", "CXL-1"), 7, taken_at, trading_day, member, CommandSource::catch_up);
    ASSERT_EQ(outputs_.reports.size(), 3U);
    outputs_.reports.clear();
    outputs_.outcomes.clear();

    machine_.apply_new_order(new_order("ORD-1"), 5, taken_at, trading_day, member, CommandSource::catch_up);
    machine_.apply_new_order(new_order("ORD-2"), 6, taken_at, trading_day, member, CommandSource::catch_up);
    machine_.apply_cancel(cancel_of("ORD-1", "CXL-1"), 7, taken_at, trading_day, member, CommandSource::catch_up);
    EXPECT_TRUE(outputs_.reports.empty()) << "a record an earlier catch-up applied produces no report";
    EXPECT_TRUE(outputs_.outcomes.empty());
    EXPECT_EQ(book_.size(), 1U);
    EXPECT_TRUE(book_.contains(OrderKey::make(member, "ORD-2")));
    EXPECT_EQ(book_.published(), 7);
    EXPECT_EQ(machine_.highest_applied(), 7);
}

TEST_F(MatchingEngineStateMachineTest, ACatchUpRefusesADuplicateClOrdIdAsALiveOrderIs) {
    machine_.apply_new_order(new_order("ORD-1"), 1, taken_at, trading_day, member, CommandSource::catch_up);
    machine_.apply_new_order(new_order("ORD-1"), 2, taken_at, trading_day, member, CommandSource::catch_up);

    ASSERT_EQ(outputs_.reports.size(), 2U);
    EXPECT_EQ(outputs_.reports[1].ord_rej_reason, pubsub_itc_fw_app::OrdRejReason::DuplicateOrder);
    EXPECT_EQ(outputs_.reports[1].repeat, ReportIsRepeat::yes);
    EXPECT_EQ(book_.size(), 1U);
    EXPECT_EQ(book_.published(), 2);
}

TEST_F(MatchingEngineStateMachineTest, ACatchUpRefusesACancelOfAnOrderNotOnTheBookAsALiveCancelIs) {
    machine_.apply_cancel(cancel_of("ORD-9", "CXL-1"), 4, taken_at, trading_day, member, CommandSource::catch_up);

    ASSERT_EQ(outputs_.reports.size(), 1U);
    EXPECT_EQ(outputs_.reports[0].ord_rej_reason, pubsub_itc_fw_app::OrdRejReason::UnknownOrder);
    EXPECT_EQ(outputs_.reports[0].repeat, ReportIsRepeat::yes);
    EXPECT_EQ(book_.published(), 4);
}

// The same commands, applied live by one state machine and from a catch-up by another, give the same reports,
// differing only in being marked as possible repeats, and the same book. An order's terms -- its time in force and
// its expiry -- are held and reported alike, so that a cancel after a catch-up describes the order as one after live
// trading does.
TEST_F(MatchingEngineStateMachineTest, TheSameCommandsLiveAndFromACatchUpGiveTheSameReportsAndBook) {
    OrderBook caught_up_book;
    caught_up_book.open(dir_ + "/caught_up.region", region_capacity, map_capacity);
    RecordingOutputs caught_up_outputs;
    MatchingEngineStateMachine caught_up{caught_up_book, second_identifiers_, caught_up_outputs, logger_};

    pubsub_itc_fw_app::NewOrderSingleView good_till_date = new_order("GTD-1", "300");
    good_till_date.has_time_in_force = true;
    good_till_date.time_in_force = pubsub_itc_fw_app::TimeInForce::GoodTillDate;
    good_till_date.has_expire_time = true;
    good_till_date.expire_time = taken_at + 86'400'000'000'000;

    const auto apply_all = [&](MatchingEngineStateMachine& machine, CommandSource source) {
        machine.apply_new_order(good_till_date, 1, taken_at, trading_day, member, source);
        machine.apply_new_order(new_order("ORD-2"), 2, taken_at + 1, trading_day, member, source);
        machine.apply_new_order(new_order("ORD-2"), 3, taken_at + 2, trading_day, member, source);
        machine.apply_cancel(cancel_of("ORD-9", "CXL-9"), 4, taken_at + 3, trading_day, member, source);
        machine.apply_cancel(cancel_of("GTD-1", "CXL-1"), 5, taken_at + 4, trading_day, member, source);
        machine.apply_new_order(new_order("ORD-3"), 6, taken_at + 5, trading_day, other_member, source);
    };
    apply_all(machine_, CommandSource::live);
    apply_all(caught_up, CommandSource::catch_up);

    ASSERT_EQ(outputs_.reports.size(), caught_up_outputs.reports.size());
    for (size_t index = 0; index < outputs_.reports.size(); ++index) {
        const RecordedReport& live_report = outputs_.reports[index];
        const RecordedReport& caught_up_report = caught_up_outputs.reports[index];
        EXPECT_EQ(live_report.order_id, caught_up_report.order_id) << "report " << index;
        EXPECT_EQ(live_report.exec_id, caught_up_report.exec_id) << "report " << index;
        EXPECT_EQ(live_report.exec_type, caught_up_report.exec_type) << "report " << index;
        EXPECT_EQ(live_report.ord_status, caught_up_report.ord_status) << "report " << index;
        EXPECT_EQ(live_report.cl_ord_id, caught_up_report.cl_ord_id) << "report " << index;
        EXPECT_EQ(live_report.orig_cl_ord_id, caught_up_report.orig_cl_ord_id) << "report " << index;
        EXPECT_EQ(live_report.symbol, caught_up_report.symbol) << "report " << index;
        EXPECT_EQ(live_report.order_qty, caught_up_report.order_qty) << "report " << index;
        EXPECT_EQ(live_report.price, caught_up_report.price) << "report " << index;
        EXPECT_EQ(live_report.has_time_in_force, caught_up_report.has_time_in_force) << "report " << index;
        EXPECT_EQ(live_report.time_in_force, caught_up_report.time_in_force) << "report " << index;
        EXPECT_EQ(live_report.has_expire_time, caught_up_report.has_expire_time) << "report " << index;
        EXPECT_EQ(live_report.expire_time, caught_up_report.expire_time) << "report " << index;
        EXPECT_EQ(live_report.leaves_qty, caught_up_report.leaves_qty) << "report " << index;
        EXPECT_EQ(live_report.ord_rej_reason, caught_up_report.ord_rej_reason) << "report " << index;
        EXPECT_EQ(live_report.text, caught_up_report.text) << "report " << index;
        EXPECT_EQ(live_report.transact_time, caught_up_report.transact_time) << "report " << index;
        EXPECT_EQ(live_report.sequence_number, caught_up_report.sequence_number) << "report " << index;
        EXPECT_EQ(live_report.repeat, ReportIsRepeat::no) << "report " << index;
        EXPECT_EQ(caught_up_report.repeat, ReportIsRepeat::yes) << "report " << index;
    }
    // The cancel of the good-till-date order reports its terms, in both.
    EXPECT_TRUE(caught_up_outputs.reports[4].has_time_in_force);
    EXPECT_TRUE(caught_up_outputs.reports[4].has_expire_time);

    EXPECT_EQ(book_.size(), caught_up_book.size());
    EXPECT_EQ(book_.published(), caught_up_book.published());
    for (const char* cl_ord_id : {"ORD-2", "ORD-3"}) {
        const fix_common::SessionIdentity& owner = std::string_view(cl_ord_id) == "ORD-3" ? other_member : member;
        const OrderEntry* live_entry = book_.find(OrderKey::make(owner, cl_ord_id));
        const OrderEntry* caught_up_entry = caught_up_book.find(OrderKey::make(owner, cl_ord_id));
        ASSERT_NE(live_entry, nullptr) << cl_ord_id;
        ASSERT_NE(caught_up_entry, nullptr) << cl_ord_id;
        // Field by field rather than byte by byte: the bytes between fields are not guaranteed to be the same.
        EXPECT_EQ(live_entry->placed_at_seq_no, caught_up_entry->placed_at_seq_no) << cl_ord_id;
        EXPECT_EQ(live_entry->side, caught_up_entry->side) << cl_ord_id;
        EXPECT_EQ(live_entry->ord_type, caught_up_entry->ord_type) << cl_ord_id;
        EXPECT_EQ(live_entry->has_time_in_force, caught_up_entry->has_time_in_force) << cl_ord_id;
        EXPECT_EQ(live_entry->time_in_force, caught_up_entry->time_in_force) << cl_ord_id;
        EXPECT_EQ(live_entry->has_expire_time, caught_up_entry->has_expire_time) << cl_ord_id;
        EXPECT_EQ(live_entry->expire_time, caught_up_entry->expire_time) << cl_ord_id;
        EXPECT_EQ(live_entry->has_price, caught_up_entry->has_price) << cl_ord_id;
        EXPECT_EQ(live_entry->get_symbol(), caught_up_entry->get_symbol()) << cl_ord_id;
        EXPECT_EQ(live_entry->get_order_qty(), caught_up_entry->get_order_qty()) << cl_ord_id;
        EXPECT_EQ(live_entry->get_price(), caught_up_entry->get_price()) << cl_ord_id;
        EXPECT_EQ(live_entry->get_cl_ord_id(), caught_up_entry->get_cl_ord_id()) << cl_ord_id;
        EXPECT_EQ(live_entry->session.comp_id_view(), caught_up_entry->session.comp_id_view()) << cl_ord_id;
    }
}

// ---- the whole book ---------------------------------------------------------------------

// A CancelBook command, written for a promotion, cancels the orders placed at or before its position, in the order they
// were placed, and keeps those placed after it (decision 7 of docs/availability/deterministic_matching_engine.md).
TEST_F(MatchingEngineStateMachineTest, ACancelBookCommandCancelsTheOrdersPlacedAtOrBeforeItsPositionAndKeepsTheRest) {
    machine_.apply_new_order(new_order("ORD-B"), 2, taken_at, trading_day, other_member, CommandSource::live);
    machine_.apply_new_order(new_order("ORD-A"), 3, taken_at, trading_day, member, CommandSource::live);
    machine_.apply_new_order(new_order("ORD-C"), 5, taken_at, trading_day, member, CommandSource::live);
    outputs_.reports.clear();

    const MatchingEngineStateMachine::BookCancelledByCommand result = machine_.apply_cancel_book(3, 6, taken_at + 7, trading_day, CommandSource::live);

    EXPECT_TRUE(result.applied);
    EXPECT_EQ(result.open_orders, 3);
    EXPECT_EQ(result.reports_sent, 2);
    EXPECT_EQ(result.orders_kept, 1);
    ASSERT_EQ(outputs_.reports.size(), 2U);
    EXPECT_EQ(outputs_.reports[0].cl_ord_id, "ORD-B") << "in the order the orders were placed";
    EXPECT_EQ(outputs_.reports[0].order_id, order_id_of(2));
    EXPECT_EQ(outputs_.reports[0].exec_id, exec_id_of(6, 0)) << "named by the command's sequence number and the report's place";
    EXPECT_EQ(outputs_.reports[0].comp_id, "MEMBER-B");
    EXPECT_EQ(outputs_.reports[1].cl_ord_id, "ORD-A");
    EXPECT_EQ(outputs_.reports[1].exec_id, exec_id_of(6, 1));
    for (const RecordedReport& report : outputs_.reports) {
        EXPECT_EQ(report.exec_type, pubsub_itc_fw_app::ExecType::Canceled);
        EXPECT_EQ(report.transact_time, taken_at + 7) << "the time the command carries";
        EXPECT_EQ(report.repeat, ReportIsRepeat::no);
    }
    EXPECT_TRUE(book_.contains(OrderKey::make(member, "ORD-C"))) << "placed after the command's position, so kept";
    EXPECT_EQ(book_.size(), 1U);
    EXPECT_EQ(book_.published(), 6);
    EXPECT_TRUE(book_.consistency_problem().empty());
}

// Whether two engines sent the same reports, in the same order, with the same ExecIDs.
void expect_the_same_reports(const std::vector<RecordedReport>& one_call, const std::vector<RecordedReport>& in_pieces) {
    ASSERT_EQ(one_call.size(), in_pieces.size());
    for (size_t index = 0; index < one_call.size(); ++index) {
        EXPECT_EQ(one_call[index].exec_id, in_pieces[index].exec_id) << "report " << index;
        EXPECT_EQ(one_call[index].cl_ord_id, in_pieces[index].cl_ord_id) << "report " << index;
        EXPECT_EQ(one_call[index].sequence_number, in_pieces[index].sequence_number) << "report " << index;
        EXPECT_EQ(one_call[index].exec_type, in_pieces[index].exec_type) << "report " << index;
    }
}

// The first and only command of a session's cancel: every order placed by then, and more allowed than any test places.
MatchingEngineStateMachine::SessionCancel whole_cancel(const fix_common::SessionIdentity& session, int64_t sequence_number) {
    return MatchingEngineStateMachine::SessionCancel{session, sequence_number, 1000};
}

// CancelSessionOrders cancels every order of the one session, in the order they were placed, except its GoodTillCancel
// and GoodTillDate orders, which the member placed to outlive its connection; another session's orders stay. Each is
// reported as CancelBook's are, and as an outcome of Cancelled named by the order's own ClOrdID.
TEST_F(MatchingEngineStateMachineTest, ACancelSessionOrdersCommandCancelsTheSessionsOrdersExceptThoseMeantToOutliveIt) {
    // The fixture's region holds four orders.
    pubsub_itc_fw_app::NewOrderSingleView good_till_cancel = new_order("ORD-GTC");
    good_till_cancel.has_time_in_force = true;
    good_till_cancel.time_in_force = pubsub_itc_fw_app::TimeInForce::GoodTillCancel;
    pubsub_itc_fw_app::NewOrderSingleView good_till_date = new_order("ORD-GTD");
    good_till_date.has_time_in_force = true;
    good_till_date.time_in_force = pubsub_itc_fw_app::TimeInForce::GoodTillDate;
    machine_.apply_new_order(good_till_cancel, 2, taken_at, trading_day, member, CommandSource::live);
    machine_.apply_new_order(new_order("ORD-A"), 3, taken_at, trading_day, member, CommandSource::live);
    machine_.apply_new_order(new_order("ORD-B"), 4, taken_at, trading_day, other_member, CommandSource::live);
    machine_.apply_new_order(good_till_date, 5, taken_at, trading_day, member, CommandSource::live);
    ASSERT_EQ(outputs_.accepted, 4);
    outputs_.reports.clear();
    outputs_.outcomes.clear();

    const MatchingEngineStateMachine::SessionOrdersCancelled result =
        machine_.apply_cancel_session_orders(whole_cancel(member, 7), 7, taken_at + 9, trading_day, CommandSource::live);

    EXPECT_TRUE(result.applied);
    EXPECT_EQ(result.orders_cancelled, 1);
    ASSERT_EQ(outputs_.reports.size(), 1U);
    const RecordedReport& report = outputs_.reports[0];
    EXPECT_EQ(report.cl_ord_id, "ORD-A");
    EXPECT_EQ(report.exec_id, exec_id_of(7, 0)) << "named by the command's sequence number and the report's place";
    EXPECT_EQ(report.exec_type, pubsub_itc_fw_app::ExecType::Canceled);
    EXPECT_EQ(report.sequence_number, 0) << "it answers no member's command";
    EXPECT_EQ(report.produced_by, 7) << "it was produced by applying command 7, and is compared under it (BUG-0263)";
    EXPECT_EQ(report.comp_id, "MEMBER-A");
    EXPECT_EQ(report.transact_time, taken_at + 9);
    EXPECT_EQ(report.repeat, ReportIsRepeat::no);
    ASSERT_EQ(outputs_.outcomes.size(), 1U);
    EXPECT_EQ(outputs_.outcomes[0].outcome, pubsub_itc_fw_app::OrderOutcomeKind::Cancelled);
    EXPECT_EQ(outputs_.outcomes[0].cl_ord_id, "ORD-A");
    EXPECT_TRUE(book_.contains(OrderKey::make(other_member, "ORD-B"))) << "another session's order stays";
    EXPECT_TRUE(book_.contains(OrderKey::make(member, "ORD-GTC"))) << "a GoodTillCancel order outlives the connection";
    EXPECT_TRUE(book_.contains(OrderKey::make(member, "ORD-GTD"))) << "a GoodTillDate order outlives the connection";
    EXPECT_FALSE(book_.contains(OrderKey::make(member, "ORD-A")));
    EXPECT_EQ(book_.published(), 7);
    EXPECT_TRUE(book_.consistency_problem().empty());
}

// A session's cancel written as several commands, with other commands applied in between: each cancels at most the number it
// allows, oldest first; an order the member cancels itself in between is passed over, one it places after the first command
// stays; and a process that applied none of the earlier commands cancels the same orders from the later ones.
TEST_F(MatchingEngineStateMachineTest, ASessionsOrdersAreCancelledByAsManyCommandsAsItTakes) {
    OrderBook restarted_book;
    ASSERT_FALSE(restarted_book.open(dir_ + "/restarted.region", region_capacity, map_capacity));
    RecordingOutputs restarted_outputs;
    MatchingEngineStateMachine restarted{restarted_book, second_identifiers_, restarted_outputs, logger_};
    const auto command = [](int64_t first) { return MatchingEngineStateMachine::SessionCancel{member, first, 1}; };
    // What the first process did up to the second command, done in the other by commands of its own, so that nothing is left
    // from a first command in its memory.
    for (const char* name : {"ORD-A", "ORD-B", "ORD-C"}) {
        const int64_t seq_no = 2 + (name[4] - 'A');
        machine_.apply_new_order(new_order(name), seq_no, taken_at, trading_day, member, CommandSource::live);
        if (seq_no != 2) {
            restarted.apply_new_order(new_order(name), seq_no, taken_at, trading_day, member, CommandSource::live);
        }
    }
    const MatchingEngineStateMachine::SessionOrdersCancelled first =
        machine_.apply_cancel_session_orders(command(5), 5, taken_at, trading_day, CommandSource::live);
    EXPECT_EQ(first.orders_cancelled, 1);
    EXPECT_FALSE(first.none_left);
    EXPECT_FALSE(book_.contains(OrderKey::make(member, "ORD-A")));

    // Placed after the first command, in the slot ORD-A left.
    for (MatchingEngineStateMachine* machine : {&machine_, &restarted}) {
        machine->apply_new_order(new_order("ORD-D"), 6, taken_at, trading_day, member, CommandSource::live);
        machine->apply_cancel(cancel_of("ORD-B", "CXL-B"), 7, taken_at, trading_day, member, CommandSource::live);
    }
    outputs_.reports.clear();
    restarted_outputs.reports.clear();
    const MatchingEngineStateMachine::SessionOrdersCancelled second =
        machine_.apply_cancel_session_orders(command(5), 8, taken_at, trading_day, CommandSource::live);
    EXPECT_EQ(second.orders_cancelled, 1);
    EXPECT_FALSE(second.none_left) << "it cancelled as many as it might have";
    EXPECT_EQ(restarted.apply_cancel_session_orders(command(5), 8, taken_at, trading_day, CommandSource::live).orders_cancelled, 1);
    ASSERT_EQ(outputs_.reports.size(), 1U);
    EXPECT_EQ(outputs_.reports[0].cl_ord_id, "ORD-C") << "ORD-B was cancelled by the member";
    expect_the_same_reports(outputs_.reports, restarted_outputs.reports);

    const MatchingEngineStateMachine::SessionOrdersCancelled last =
        machine_.apply_cancel_session_orders(command(5), 9, taken_at, trading_day, CommandSource::live);
    EXPECT_EQ(last.orders_cancelled, 0);
    EXPECT_TRUE(last.none_left);
    EXPECT_EQ(last.cancelled_in_all, 2);
    EXPECT_TRUE(restarted.apply_cancel_session_orders(command(5), 9, taken_at, trading_day, CommandSource::live).none_left);
    EXPECT_TRUE(book_.contains(OrderKey::make(member, "ORD-D"))) << "placed after the first command";
    EXPECT_TRUE(restarted_book.contains(OrderKey::make(member, "ORD-D")));
    EXPECT_TRUE(book_.consistency_problem().empty());
}

// The same command met again in a catch-up is not applied again, and one met only in a catch-up cancels the same orders,
// with its reports marked as possible repeats.
TEST_F(MatchingEngineStateMachineTest, ACancelSessionOrdersCommandIsAppliedOnceAndFromACatchUpAsARepeat) {
    machine_.apply_new_order(new_order("ORD-A"), 2, taken_at, trading_day, member, CommandSource::live);
    ASSERT_TRUE(machine_.apply_cancel_session_orders(whole_cancel(member, 3), 3, taken_at, trading_day, CommandSource::live).applied);
    EXPECT_FALSE(machine_.apply_cancel_session_orders(whole_cancel(member, 3), 3, taken_at, trading_day, CommandSource::catch_up).applied);

    OrderBook caught_up_book;
    ASSERT_FALSE(caught_up_book.open(dir_ + "/caught_up_session.region", region_capacity, map_capacity));
    RecordingOutputs caught_up_outputs;
    MatchingEngineStateMachine caught_up{caught_up_book, second_identifiers_, caught_up_outputs, logger_};
    caught_up.apply_new_order(new_order("ORD-A"), 2, taken_at, trading_day, member, CommandSource::catch_up);
    caught_up_outputs.reports.clear();
    const MatchingEngineStateMachine::SessionOrdersCancelled result =
        caught_up.apply_cancel_session_orders(whole_cancel(member, 3), 3, taken_at, trading_day, CommandSource::catch_up);
    EXPECT_EQ(result.orders_cancelled, 1);
    ASSERT_EQ(caught_up_outputs.reports.size(), 1U);
    EXPECT_EQ(caught_up_outputs.reports[0].repeat, ReportIsRepeat::yes);
}

// The same command delivered by a catch-up to an engine that applied it live is not applied again, and one that meets it
// only in a catch-up, as a restarted engine does, cancels the same orders with the same reports, marked as possible
// repeats (BUG-0199).
TEST_F(MatchingEngineStateMachineTest, ACancelBookCommandIsAppliedOnceAndAlikeLiveAndFromACatchUp) {
    OrderBook caught_up_book;
    caught_up_book.open(dir_ + "/caught_up.region", region_capacity, map_capacity);
    RecordingOutputs caught_up_outputs;
    MatchingEngineStateMachine caught_up{caught_up_book, second_identifiers_, caught_up_outputs, logger_};

    for (MatchingEngineStateMachine* machine : {&machine_, &caught_up}) {
        const CommandSource source = machine == &machine_ ? CommandSource::live : CommandSource::catch_up;
        machine->apply_new_order(new_order("ORD-1"), 1, taken_at, trading_day, member, source);
        machine->apply_new_order(new_order("ORD-2"), 2, taken_at, trading_day, member, source);
        EXPECT_TRUE(machine->apply_cancel_book(2, 3, taken_at, trading_day, source).applied);
    }
    EXPECT_FALSE(machine_.apply_cancel_book(2, 3, taken_at, trading_day, CommandSource::catch_up).applied) << "applied once, by its sequence number";

    ASSERT_EQ(outputs_.reports.size(), caught_up_outputs.reports.size());
    for (size_t index = 0; index < outputs_.reports.size(); ++index) {
        EXPECT_EQ(outputs_.reports[index].exec_id, caught_up_outputs.reports[index].exec_id) << "report " << index;
        EXPECT_EQ(outputs_.reports[index].exec_type, caught_up_outputs.reports[index].exec_type) << "report " << index;
    }
    EXPECT_EQ(caught_up_outputs.reports.back().repeat, ReportIsRepeat::yes);
    EXPECT_EQ(book_.size(), 0U);
    EXPECT_EQ(caught_up_book.size(), 0U);
}

// Cancelled in the order the orders were placed, so that an engine that built its book live and one that built it from
// a catch-up in a different order of arrival into the map send the same cancels in the same order.
TEST_F(MatchingEngineStateMachineTest, ACancelOfEveryOrderReportsThemInTheOrderTheyWerePlaced) {
    machine_.apply_new_order(new_order("ORD-C"), 3, taken_at, trading_day, member, CommandSource::live);
    machine_.apply_new_order(new_order("ORD-A"), 4, taken_at, trading_day, other_member, CommandSource::live);
    machine_.apply_new_order(new_order("ORD-B"), 5, taken_at, trading_day, member, CommandSource::live);
    machine_.apply_new_order(new_order("ORD-D"), 6, taken_at, trading_day, other_member, CommandSource::live);
    machine_.apply_cancel(cancel_of("ORD-A", "CXL-A"), 7, taken_at, trading_day, other_member, CommandSource::live);
    outputs_.reports.clear();

    static_cast<void>(machine_.apply_cancel_book(std::numeric_limits<int64_t>::max(), 8, taken_at, trading_day, CommandSource::live));

    std::vector<std::string> order_ids;
    order_ids.reserve(outputs_.reports.size());
    for (const RecordedReport& report : outputs_.reports) {
        order_ids.push_back(report.order_id);
    }
    EXPECT_EQ(order_ids, (std::vector<std::string>{order_id_of(3), order_id_of(5), order_id_of(6)}));
    EXPECT_EQ(outputs_.reports[0].cl_ord_id, "ORD-C");
}

// The OrderID and the ExecID are made from the sequence number, so an engine that applies an order live and one that
// applies it while catching up, each with its own copy of the secret, give it the same identifiers.
TEST_F(MatchingEngineStateMachineTest, AnOrderHasTheSameOrderIdLiveAndFromACatchUp) {
    OrderBook second_book;
    second_book.open(dir_ + "/second.region", region_capacity, map_capacity);
    RecordingOutputs second_outputs;
    MatchingEngineStateMachine second{second_book, second_identifiers_, second_outputs, logger_};

    machine_.apply_new_order(new_order("ORD-1"), 17, taken_at, trading_day, member, CommandSource::live);
    second.apply_new_order(new_order("ORD-1"), 17, taken_at, trading_day, member, CommandSource::catch_up);

    ASSERT_EQ(outputs_.reports.size(), 1U);
    ASSERT_EQ(second_outputs.reports.size(), 1U);
    EXPECT_EQ(outputs_.reports[0].order_id, order_id_of(17));
    EXPECT_EQ(second_outputs.reports[0].order_id, order_id_of(17));
    EXPECT_EQ(outputs_.reports[0].exec_id, second_outputs.reports[0].exec_id) << "and its report the same ExecID";
    EXPECT_EQ(book_.find(OrderKey::make(member, "ORD-1"))->placed_at_seq_no, 17);
}

// ---- the same commands, the same results --------------------------------------------------

// ---- voided commands --------------------------------------------------------------------

fix_common::VoidedRange voiding(int64_t void_seq_no, int64_t first, int64_t last, bool new_orders_only,
                                pubsub_itc_fw_app::VoidReason reason = pubsub_itc_fw_app::VoidReason::EngineDiedApplying) {
    return fix_common::VoidedRange{void_seq_no, first, last, new_orders_only, reason};
}

pubsub_itc_fw_app::VoidCommandsView void_commands(int64_t first, int64_t last, bool new_orders_only) {
    pubsub_itc_fw_app::VoidCommandsView view{};
    view.first_seq_no = first;
    view.last_seq_no = last;
    view.new_orders_only = new_orders_only;
    view.reason = pubsub_itc_fw_app::VoidReason::EngineDiedApplying;
    return view;
}

// A void the engine was told of before it reached the order: the order is answered with a rejection and never placed.
TEST_F(MatchingEngineStateMachineTest, AVoidedNewOrderIsRejectedAndNotPlaced) {
    EXPECT_EQ(machine_.learn_void(voiding(9, 2, 2, false)), MatchingEngineStateMachine::VoidLearned::before_its_commands);
    machine_.apply_new_order(new_order("ORD-1"), 1, taken_at, trading_day, member, CommandSource::live);
    machine_.apply_new_order(new_order("ORD-2"), 2, taken_at, trading_day, member, CommandSource::live);

    ASSERT_EQ(outputs_.reports.size(), 2U);
    const RecordedReport& refusal = outputs_.reports[1];
    EXPECT_EQ(refusal.exec_type, pubsub_itc_fw_app::ExecType::Rejected);
    EXPECT_EQ(refusal.cl_ord_id, "ORD-2");
    EXPECT_EQ(refusal.exec_id, exec_id_of(2, 0)) << "named from the voided order's own position, so every engine names it alike";
    EXPECT_EQ(refusal.sequence_number, 2) << "the rejection answers the voided command";
    EXPECT_EQ(refusal.ord_rej_reason, pubsub_itc_fw_app::OrdRejReason::Other);
    EXPECT_EQ(refusal.text, "Venue could not process the order: the matching engines stopped while applying it");
    EXPECT_FALSE(book_.contains(OrderKey::make(member, "ORD-2")));
    EXPECT_EQ(outputs_.outcomes.back().outcome, pubsub_itc_fw_app::OrderOutcomeKind::RefusedVoided);
    EXPECT_EQ(outputs_.accepted, 1);
}

// An order held when trading halted is refused as closed to business, as an order is while trading is halted.
TEST_F(MatchingEngineStateMachineTest, AnOrderVoidedBecauseTradingHaltedIsRefusedAsClosed) {
    static_cast<void>(machine_.learn_void(voiding(9, 1, 3, true, pubsub_itc_fw_app::VoidReason::HeldWhenTradingHalted)));
    machine_.apply_new_order(new_order("ORD-1"), 1, taken_at, trading_day, member, CommandSource::live);

    ASSERT_EQ(outputs_.reports.size(), 1U);
    EXPECT_EQ(outputs_.reports[0].ord_rej_reason, pubsub_itc_fw_app::OrdRejReason::ExchangeClosed);
    EXPECT_EQ(outputs_.reports[0].text, "Trading halted while the order was waiting to be matched");
}

// A voided cancel is refused, telling the member that the order it named is still open.
TEST_F(MatchingEngineStateMachineTest, AVoidedCancelIsRefusedAndTheOrderStaysOpen) {
    machine_.apply_new_order(new_order("ORD-1"), 1, taken_at, trading_day, member, CommandSource::live);
    static_cast<void>(machine_.learn_void(voiding(9, 2, 2, false)));
    machine_.apply_cancel(cancel_of("ORD-1", "CXL-1"), 2, taken_at, trading_day, member, CommandSource::live);

    ASSERT_EQ(outputs_.reports.size(), 2U);
    const RecordedReport& refusal = outputs_.reports[1];
    EXPECT_EQ(refusal.exec_type, pubsub_itc_fw_app::ExecType::Rejected);
    EXPECT_EQ(refusal.orig_cl_ord_id, "ORD-1") << "carried, so that the gateways send it as an OrderCancelReject";
    EXPECT_EQ(refusal.ord_status, pubsub_itc_fw_app::OrdStatus::New) << "the order it named is still open";
    EXPECT_EQ(refusal.order_id, order_id_of(1));
    EXPECT_TRUE(book_.contains(OrderKey::make(member, "ORD-1")));
    EXPECT_EQ(outputs_.outcomes.back().outcome, pubsub_itc_fw_app::OrderOutcomeKind::CancelRefusedVoided);
}

// A void of new orders only leaves a cancel among them to be carried out: applied late, it still does what was asked.
TEST_F(MatchingEngineStateMachineTest, AVoidOfNewOrdersOnlyCarriesOutTheCancelsAmongThem) {
    machine_.apply_new_order(new_order("ORD-1"), 1, taken_at, trading_day, member, CommandSource::live);
    static_cast<void>(machine_.learn_void(voiding(9, 2, 3, true, pubsub_itc_fw_app::VoidReason::HeldWhenTradingHalted)));
    machine_.apply_cancel(cancel_of("ORD-1", "CXL-1"), 2, taken_at, trading_day, member, CommandSource::live);
    machine_.apply_new_order(new_order("ORD-2"), 3, taken_at, trading_day, member, CommandSource::live);

    ASSERT_EQ(outputs_.reports.size(), 3U);
    EXPECT_EQ(outputs_.reports[1].exec_type, pubsub_itc_fw_app::ExecType::Canceled);
    EXPECT_EQ(outputs_.reports[2].exec_type, pubsub_itc_fw_app::ExecType::Rejected);
}

// Told of a void after applying a command it names, an engine cannot undo it, and says so.
TEST_F(MatchingEngineStateMachineTest, AVoidLearnedAfterApplyingACommandItNamesIsSaidToBeLearnedTooLate) {
    machine_.apply_new_order(new_order("ORD-1"), 1, taken_at, trading_day, member, CommandSource::live);
    machine_.apply_new_order(new_order("ORD-2"), 2, taken_at, trading_day, member, CommandSource::live);

    EXPECT_EQ(machine_.learn_void(voiding(9, 2, 2, false)), MatchingEngineStateMachine::VoidLearned::after_applying_some);
    EXPECT_EQ(machine_.learn_void(voiding(9, 2, 2, false)), MatchingEngineStateMachine::VoidLearned::already_known);
    EXPECT_EQ(machine_.learn_void(voiding(12, 3, 4, false)), MatchingEngineStateMachine::VoidLearned::before_its_commands);
    EXPECT_EQ(book_.voids_known_through(), 12) << "the latest void it was told of is kept in the region";
}

// The VoidCommands record changes nothing for an engine told in time, and is found to be news by one that was not.
TEST_F(MatchingEngineStateMachineTest, TheVoidCommandsRecordSaysWhetherTheEngineWasToldInTime) {
    static_cast<void>(machine_.learn_void(voiding(3, 1, 1, false)));
    machine_.apply_new_order(new_order("ORD-1"), 1, taken_at, trading_day, member, CommandSource::live);
    machine_.apply_new_order(new_order("ORD-2"), 2, taken_at, trading_day, member, CommandSource::live);
    outputs_.reports.clear();

    const MatchingEngineStateMachine::VoidCommandsApplied in_time = machine_.apply_void_commands(void_commands(1, 1, false), 3, CommandSource::live);
    EXPECT_TRUE(in_time.applied);
    EXPECT_FALSE(in_time.learned_too_late);
    EXPECT_TRUE(outputs_.reports.empty()) << "the record itself answers nothing";
    EXPECT_EQ(book_.published(), 3);

    const MatchingEngineStateMachine::VoidCommandsApplied too_late = machine_.apply_void_commands(void_commands(2, 2, false), 4, CommandSource::live);
    EXPECT_TRUE(too_late.applied);
    EXPECT_TRUE(too_late.learned_too_late) << "ORD-2 was applied before the engine learned of its void";
}

// An engine restarting from its region knows which voids an earlier process with the region was told of, so a void it
// acted on before it died is not taken for one learned too late.
TEST_F(MatchingEngineStateMachineTest, AVoidAnEarlierProcessWasToldOfIsNotNewToTheNext) {
    static_cast<void>(machine_.learn_void(voiding(9, 2, 2, false)));
    machine_.apply_new_order(new_order("ORD-1"), 1, taken_at, trading_day, member, CommandSource::live);
    machine_.apply_new_order(new_order("ORD-2"), 2, taken_at, trading_day, member, CommandSource::live);
    machine_.apply_new_order(new_order("ORD-3"), 3, taken_at, trading_day, member, CommandSource::live);

    OrderBook reopened;
    reopened.open(region_as_a_dead_process_left_it(), region_capacity, map_capacity);
    static_cast<void>(reopened.recover());
    RecordingOutputs second_outputs;
    MatchingEngineStateMachine restarted{reopened, second_identifiers_, second_outputs, logger_};
    restarted.note_caught_up_to(reopened.published());

    EXPECT_EQ(restarted.learn_void(voiding(9, 2, 2, false)), MatchingEngineStateMachine::VoidLearned::already_known);
    EXPECT_EQ(restarted.learn_void(voiding(11, 3, 3, false)), MatchingEngineStateMachine::VoidLearned::after_applying_some);
}

// Two state machines given the same commands produce the same reports. A deterministic engine depends on this
// holding for every command, across restarts and changes of leader; here it is checked for the simplest case,
// one sequence of commands applied live to two fresh books.
TEST_F(MatchingEngineStateMachineTest, TwoStateMachinesGivenTheSameCommandsProduceTheSameReports) {
    OrderBook second_book;
    second_book.open(dir_ + "/second.region", region_capacity, map_capacity);
    RecordingOutputs second_outputs;
    MatchingEngineStateMachine second{second_book, second_identifiers_, second_outputs, logger_};

    for (MatchingEngineStateMachine* machine : {&machine_, &second}) {
        machine->apply_new_order(new_order("ORD-1"), 1, taken_at, trading_day, member, CommandSource::live);
        machine->apply_new_order(new_order("ORD-1"), 2, taken_at, trading_day, member, CommandSource::live);
        machine->apply_new_order(new_order("ORD-2"), 3, taken_at, trading_day, other_member, CommandSource::live);
        machine->apply_cancel(cancel_of("ORD-1", "CXL-1"), 4, taken_at, trading_day, member, CommandSource::live);
        machine->apply_cancel(cancel_of("ORD-1", "CXL-2"), 5, taken_at, trading_day, member, CommandSource::live);
    }

    ASSERT_EQ(outputs_.reports.size(), second_outputs.reports.size());
    for (size_t index = 0; index < outputs_.reports.size(); ++index) {
        const RecordedReport& first_report = outputs_.reports[index];
        const RecordedReport& second_report = second_outputs.reports[index];
        EXPECT_EQ(first_report.order_id, second_report.order_id) << "report " << index;
        EXPECT_EQ(first_report.exec_id, second_report.exec_id) << "report " << index;
        EXPECT_EQ(first_report.exec_type, second_report.exec_type) << "report " << index;
        EXPECT_EQ(first_report.cl_ord_id, second_report.cl_ord_id) << "report " << index;
        EXPECT_EQ(first_report.transact_time, second_report.transact_time) << "report " << index;
    }
}

// ---- A command that cancels many orders, carried out in pieces (docs/availability/pacing_the_engines_reports.md, section 7)

// Fills @p machine's book, the fixture's region of four orders, with four orders placed at sequence numbers 2 to 5, two
// for each of @p first_member and @p other, in an order the map does not keep.
void place_four_orders(MatchingEngineStateMachine& machine, const fix_common::SessionIdentity& first_member, const fix_common::SessionIdentity& other) {
    machine.apply_new_order(new_order("ORD-C"), 2, taken_at, trading_day, first_member, CommandSource::live);
    machine.apply_new_order(new_order("ORD-A"), 3, taken_at, trading_day, other, CommandSource::live);
    machine.apply_new_order(new_order("ORD-B"), 4, taken_at, trading_day, first_member, CommandSource::live);
    machine.apply_new_order(new_order("ORD-D"), 5, taken_at, trading_day, other, CommandSource::live);
}

// Carries out every remaining piece of @p machine's cancel, counting the pieces, and returns what the command did.
MatchingEngineStateMachine::CancelFinished finish_in_pieces(MatchingEngineStateMachine& machine, OrderBook& book, int64_t sequence_number, int& pieces) {
    while (true) {
        EXPECT_NE(book.published(), sequence_number) << "the book is published only once the last piece is done";
        std::optional<MatchingEngineStateMachine::CancelFinished> finished = machine.continue_cancel();
        ++pieces;
        if (finished.has_value()) {
            EXPECT_FALSE(machine.cancel_under_way());
            return *finished;
        }
        EXPECT_TRUE(machine.cancel_under_way());
    }
}

// The close cancels the same orders, in the same order and with the same ExecIDs, whether in one call or one order at a
// time, and publishes the book to its sequence number only once the last piece is done.
TEST_F(MatchingEngineStateMachineTest, TheCloseCarriedOutInPiecesSendsTheSameReportsAsInOneCall) {
    OrderBook pieces_book;
    pieces_book.open(dir_ + "/close_in_pieces.region", region_capacity, map_capacity);
    RecordingOutputs pieces_outputs;
    MatchingEngineStateMachine pieces{pieces_book, second_identifiers_, pieces_outputs, logger_};
    pieces.set_orders_per_piece(1);
    place_four_orders(machine_, member, other_member);
    place_four_orders(pieces, member, other_member);
    outputs_.reports.clear();
    pieces_outputs.reports.clear();

    const MatchingEngineStateMachine::TechnicalEventApplied one_call =
        machine_.apply_technical_event(entering(pubsub_itc_fw_app::TradingPhase::Closed), 6, taken_at + 9, trading_day, CommandSource::live);
    ASSERT_TRUE(one_call.finished) << "four orders are fewer than a piece";
    ASSERT_EQ(one_call.orders_cancelled, 4);

    const MatchingEngineStateMachine::TechnicalEventApplied first =
        pieces.apply_technical_event(entering(pubsub_itc_fw_app::TradingPhase::Closed), 6, taken_at + 9, trading_day, CommandSource::live);
    EXPECT_TRUE(first.applied);
    EXPECT_FALSE(first.finished);
    EXPECT_EQ(pieces_outputs.reports.size(), 1U) << "one order a piece";
    int continued = 0;
    const MatchingEngineStateMachine::CancelFinished finished = finish_in_pieces(pieces, pieces_book, 6, continued);
    EXPECT_EQ(continued, 3);
    EXPECT_EQ(finished.command, MatchingEngineStateMachine::CancelFinished::Command::close);
    EXPECT_EQ(finished.technical_event.orders_cancelled, 4);
    EXPECT_EQ(pieces_book.published(), 6);
    EXPECT_EQ(pieces_book.size(), 0U);
    EXPECT_TRUE(pieces_book.consistency_problem().empty());
    expect_the_same_reports(outputs_.reports, pieces_outputs.reports);
}

// CancelSessionOrders in pieces: the same reports, and the same outcome named by each order's ClOrdID, as in one call,
// and the other member's orders stay.
TEST_F(MatchingEngineStateMachineTest, ACancelOfASessionsOrdersCarriedOutInPiecesSendsTheSameReportsAsInOneCall) {
    OrderBook pieces_book;
    pieces_book.open(dir_ + "/session_in_pieces.region", region_capacity, map_capacity);
    RecordingOutputs pieces_outputs;
    MatchingEngineStateMachine pieces{pieces_book, second_identifiers_, pieces_outputs, logger_};
    pieces.set_orders_per_piece(1);
    place_four_orders(machine_, member, other_member);
    place_four_orders(pieces, member, other_member);
    outputs_.reports.clear();
    outputs_.outcomes.clear();
    pieces_outputs.reports.clear();
    pieces_outputs.outcomes.clear();

    ASSERT_EQ(machine_.apply_cancel_session_orders(whole_cancel(member, 6), 6, taken_at, trading_day, CommandSource::live).orders_cancelled, 2);
    const MatchingEngineStateMachine::SessionOrdersCancelled first =
        pieces.apply_cancel_session_orders(whole_cancel(member, 6), 6, taken_at, trading_day, CommandSource::live);
    EXPECT_TRUE(first.applied);
    EXPECT_FALSE(first.finished);
    int continued = 0;
    const MatchingEngineStateMachine::CancelFinished finished = finish_in_pieces(pieces, pieces_book, 6, continued);
    EXPECT_EQ(continued, 1);
    EXPECT_EQ(finished.session.orders_cancelled, 2);
    expect_the_same_reports(outputs_.reports, pieces_outputs.reports);
    ASSERT_EQ(pieces_outputs.outcomes.size(), 2U);
    EXPECT_EQ(pieces_outputs.outcomes[0].cl_ord_id, "ORD-C");
    EXPECT_EQ(pieces_outputs.outcomes[1].cl_ord_id, "ORD-B");
    EXPECT_TRUE(pieces_book.contains(OrderKey::make(other_member, "ORD-A")));
    EXPECT_TRUE(pieces_book.contains(OrderKey::make(other_member, "ORD-D")));
    EXPECT_EQ(pieces_book.published(), 6);
}

// CancelBook in pieces: the same reports as in one call, and the orders placed after its position kept.
TEST_F(MatchingEngineStateMachineTest, ACancelBookCarriedOutInPiecesSendsTheSameReportsAsInOneCall) {
    OrderBook pieces_book;
    pieces_book.open(dir_ + "/book_in_pieces.region", region_capacity, map_capacity);
    RecordingOutputs pieces_outputs;
    MatchingEngineStateMachine pieces{pieces_book, second_identifiers_, pieces_outputs, logger_};
    pieces.set_orders_per_piece(2);
    place_four_orders(machine_, member, other_member);
    place_four_orders(pieces, member, other_member);
    outputs_.reports.clear();
    pieces_outputs.reports.clear();

    const MatchingEngineStateMachine::BookCancelledByCommand one_call = machine_.apply_cancel_book(4, 6, taken_at, trading_day, CommandSource::live);
    ASSERT_EQ(one_call.reports_sent, 3);
    const MatchingEngineStateMachine::BookCancelledByCommand first = pieces.apply_cancel_book(4, 6, taken_at, trading_day, CommandSource::live);
    EXPECT_FALSE(first.finished);
    int continued = 0;
    const MatchingEngineStateMachine::CancelFinished finished = finish_in_pieces(pieces, pieces_book, 6, continued);
    EXPECT_EQ(continued, 1) << "three orders, two a piece";
    EXPECT_EQ(finished.book.reports_sent, 3);
    EXPECT_EQ(finished.book.open_orders, 4);
    EXPECT_EQ(finished.book.orders_kept, 1);
    EXPECT_TRUE(pieces_book.contains(OrderKey::make(other_member, "ORD-D"))) << "placed after the command's position";
    expect_the_same_reports(outputs_.reports, pieces_outputs.reports);
}

// While a cancel has pieces still to carry out, no other command may be applied: the caller must hold them.
TEST_F(MatchingEngineStateMachineTest, NoCommandIsAppliedWhileACancelHasPiecesLeft) {
    machine_.set_orders_per_piece(1);
    place_four_orders(machine_, member, other_member);
    ASSERT_FALSE(machine_.apply_cancel_book(5, 6, taken_at, trading_day, CommandSource::live).finished);
    EXPECT_THROW(machine_.apply_new_order(new_order("ORD-E"), 7, taken_at, trading_day, member, CommandSource::live), pubsub_itc_fw::PreconditionAssertion);
    EXPECT_THROW(static_cast<void>(machine_.apply_cancel_session_orders(whole_cancel(member, 7), 7, taken_at, trading_day, CommandSource::live)),
                 pubsub_itc_fw::PreconditionAssertion);
    int continued = 0;
    static_cast<void>(finish_in_pieces(machine_, book_, 6, continued));
    EXPECT_THROW(static_cast<void>(machine_.continue_cancel()), pubsub_itc_fw::PreconditionAssertion) << "nothing is under way";
    machine_.apply_new_order(new_order("ORD-E"), 7, taken_at, trading_day, member, CommandSource::live);
    EXPECT_TRUE(book_.contains(OrderKey::make(member, "ORD-E")));
}

// A member's command the engine could not decode is answered with a refusal and counts as acted on, so that the engine
// goes on to the next command rather than passing over it unanswered (docs/bug_list.md, BUG-0326).
UnreadableCommand order_too_large_to_decode() {
    UnreadableCommand command{};
    command.kind = UnreadableCommand::Kind::new_order;
    command.cause = UnreadableCommand::Cause::too_many_group_entries;
    command.cl_ord_id = "ORD-1";
    command.symbol = "VOD.L";
    command.side = pubsub_itc_fw_app::Side::Sell;
    command.order_qty = "250";
    return command;
}

TEST_F(MatchingEngineStateMachineTest, RefusesAnOrderTooLargeToDecodeAndGoesOnToTheNext) {
    machine_.refuse_unreadable_command(order_too_large_to_decode(), 1, taken_at, trading_day, member, CommandSource::live);

    ASSERT_EQ(outputs_.reports.size(), 1U);
    const RecordedReport& refusal = outputs_.reports[0];
    EXPECT_EQ(refusal.exec_type, pubsub_itc_fw_app::ExecType::Rejected);
    EXPECT_EQ(refusal.ord_status, pubsub_itc_fw_app::OrdStatus::Rejected);
    EXPECT_EQ(refusal.ord_rej_reason, pubsub_itc_fw_app::OrdRejReason::Other);
    EXPECT_EQ(refusal.text, "Venue could not process the order: it has more repeating group entries than the venue can hold");
    EXPECT_EQ(refusal.cl_ord_id, "ORD-1");
    EXPECT_EQ(refusal.symbol, "VOD.L");
    EXPECT_EQ(refusal.side, pubsub_itc_fw_app::Side::Sell);
    EXPECT_EQ(refusal.order_qty, "250");
    EXPECT_TRUE(refusal.orig_cl_ord_id.empty()) << "a refused new order is sent as an ExecutionReport, not an OrderCancelReject";
    EXPECT_EQ(refusal.exec_id, exec_id_of(1, 0)) << "made from the sequence number alone, so that both engines refuse it alike";
    EXPECT_EQ(refusal.transact_time, taken_at);
    EXPECT_EQ(refusal.comp_id, "MEMBER-A");
    EXPECT_EQ(refusal.repeat, ReportIsRepeat::no);
    EXPECT_EQ(book_.size(), 0U);
    EXPECT_EQ(machine_.highest_applied(), 1) << "the command was acted on, by refusing it";
    logger_.flush();
    EXPECT_TRUE(std::any_of(log_.begin(), log_.end(), [](const std::string& line) {
        return line.find("NOS seq=1") != std::string::npos && line.find("could not be decoded") != std::string::npos;
    }));

    machine_.apply_new_order(new_order("ORD-2"), 2, taken_at, trading_day, member, CommandSource::live);
    ASSERT_EQ(outputs_.reports.size(), 2U);
    EXPECT_EQ(outputs_.reports[1].exec_type, pubsub_itc_fw_app::ExecType::New);
    EXPECT_EQ(book_.size(), 1U);
}

TEST_F(MatchingEngineStateMachineTest, RefusesADamagedOrderWithOnlyTheClOrdIdOfItsEnvelope) {
    UnreadableCommand command{};
    command.kind = UnreadableCommand::Kind::new_order;
    command.cause = UnreadableCommand::Cause::damaged;
    command.cl_ord_id = "ORD-1";
    machine_.refuse_unreadable_command(command, 1, taken_at, trading_day, member, CommandSource::live);

    ASSERT_EQ(outputs_.reports.size(), 1U);
    const RecordedReport& refusal = outputs_.reports[0];
    EXPECT_EQ(refusal.text, "Venue could not read the order");
    EXPECT_EQ(refusal.cl_ord_id, "ORD-1");
    EXPECT_EQ(refusal.symbol, "[N/A]");
    EXPECT_EQ(refusal.side, pubsub_itc_fw_app::Side::Undisclosed);
    EXPECT_TRUE(refusal.order_qty.empty());
    EXPECT_EQ(machine_.highest_applied(), 1);
}

TEST_F(MatchingEngineStateMachineTest, RefusesAnOrderWithNoClOrdIdWithoutOne) {
    UnreadableCommand command{};
    command.kind = UnreadableCommand::Kind::new_order;
    command.cause = UnreadableCommand::Cause::damaged;
    machine_.refuse_unreadable_command(command, 1, taken_at, trading_day, member, CommandSource::live);

    ASSERT_EQ(outputs_.reports.size(), 1U);
    EXPECT_FALSE(outputs_.reports[0].has_cl_ord_id);
}

TEST_F(MatchingEngineStateMachineTest, RefusesADamagedCancelAsAnOrderCancelRejectAndLeavesTheOrder) {
    machine_.apply_new_order(new_order("ORD-1"), 1, taken_at, trading_day, member, CommandSource::live);
    UnreadableCommand command{};
    command.kind = UnreadableCommand::Kind::cancel;
    command.cause = UnreadableCommand::Cause::damaged;
    command.cl_ord_id = "CXL-1";
    command.orig_cl_ord_id = "ORD-1";
    machine_.refuse_unreadable_command(command, 2, taken_at, trading_day, member, CommandSource::live);

    ASSERT_EQ(outputs_.reports.size(), 2U);
    const RecordedReport& refusal = outputs_.reports[1];
    EXPECT_EQ(refusal.exec_type, pubsub_itc_fw_app::ExecType::Rejected);
    EXPECT_EQ(refusal.text, "Venue could not read the cancel. The order is unchanged");
    EXPECT_EQ(refusal.cl_ord_id, "CXL-1");
    EXPECT_EQ(refusal.orig_cl_ord_id, "ORD-1");
    EXPECT_TRUE(book_.contains(OrderKey::make(member, "ORD-1")));
    EXPECT_EQ(machine_.highest_applied(), 2);
}

TEST_F(MatchingEngineStateMachineTest, ACancelWhoseEnvelopeNamesNoOrderIsStillRefusedAsAnOrderCancelReject) {
    UnreadableCommand command{};
    command.kind = UnreadableCommand::Kind::cancel;
    command.cause = UnreadableCommand::Cause::damaged;
    machine_.refuse_unreadable_command(command, 1, taken_at, trading_day, member, CommandSource::live);

    ASSERT_EQ(outputs_.reports.size(), 1U);
    EXPECT_EQ(outputs_.reports[0].orig_cl_ord_id, "NONE") << "an OrderCancelReject must name an order";
}

TEST_F(MatchingEngineStateMachineTest, ACatchUpRefusesAnUnreadableCommandOnceAsAPossibleRepeatAndPublishes) {
    machine_.refuse_unreadable_command(order_too_large_to_decode(), 8, taken_at, trading_day, member, CommandSource::catch_up);

    ASSERT_EQ(outputs_.reports.size(), 1U);
    EXPECT_EQ(outputs_.reports[0].repeat, ReportIsRepeat::yes);
    EXPECT_EQ(book_.published(), 8);
    EXPECT_EQ(machine_.highest_applied(), 8);

    machine_.refuse_unreadable_command(order_too_large_to_decode(), 8, taken_at, trading_day, member, CommandSource::catch_up);
    EXPECT_EQ(outputs_.reports.size(), 1U) << "a command already acted on is not refused again";
}

TEST_F(MatchingEngineStateMachineTest, ALiveRefusalOfAnUnreadableCommandIsNotPublished) {
    machine_.refuse_unreadable_command(order_too_large_to_decode(), 3, taken_at, trading_day, member, CommandSource::live);

    EXPECT_EQ(book_.published(), 0) << "a refusal changes nothing, and is left above the published position, as every live refusal is";
}

TEST_F(MatchingEngineStateMachineTest, PassesOverAnUnreadableVenueCommandAndGoesOnToTheNext) {
    machine_.pass_over_unreadable_command(1, pubsub_itc_fw_app::CancelBook::message_pdu_id, CommandSource::live);

    EXPECT_TRUE(outputs_.reports.empty()) << "no member sent it, so nobody is refused";
    EXPECT_EQ(machine_.highest_applied(), 1);
    logger_.flush();
    EXPECT_TRUE(std::any_of(log_.begin(), log_.end(), [](const std::string& line) {
        return line.find("own command seq=1") != std::string::npos && line.find("passed over") != std::string::npos;
    }));

    machine_.apply_new_order(new_order("ORD-1"), 2, taken_at, trading_day, member, CommandSource::live);
    ASSERT_EQ(outputs_.reports.size(), 1U);
    EXPECT_EQ(outputs_.reports[0].exec_type, pubsub_itc_fw_app::ExecType::New);
}

TEST_F(MatchingEngineStateMachineTest, ACatchUpPassesOverAnUnreadableVenueCommandAndPublishes) {
    machine_.pass_over_unreadable_command(5, pubsub_itc_fw_app::CancelBook::message_pdu_id, CommandSource::catch_up);

    EXPECT_EQ(book_.published(), 5);
    EXPECT_EQ(machine_.highest_applied(), 5);
}

} // un-named namespace

} // namespaces

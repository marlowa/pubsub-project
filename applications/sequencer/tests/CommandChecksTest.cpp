// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <vector>

#include <gtest/gtest.h>

#include <fix_orders.hpp>
#include <leader_follower.hpp>
#include <pubsub_itc_fw/CommandIdentityInterface.hpp>
#include <pubsub_itc_fw/ConnectionID.hpp>
#include <pubsub_itc_fw/FwLogLevel.hpp>
#include <pubsub_itc_fw/QuillLogger.hpp>
#include <pubsub_itc_fw/ReplicatedWal.hpp>

#include "CommandChecks.hpp"
#include "GatewayIds.hpp"
#include "SequencerCommandIdentity.hpp"

namespace sequencer::tests {

namespace {

using Outcome = CommandChecks::Outcome;
using std::chrono::seconds;

// The WAL as CommandChecks sees it: the identities of the commands it holds, and which of them a report answers.
struct RecordingLinks : public CommandChecksLinksInterface {
    [[nodiscard]] pubsub_itc_fw::CommandLookup look_up_command(std::string_view identity, int64_t first_sent_no_earlier_than) override {
        searched_from.push_back(first_sent_no_earlier_than);
        const auto found = held.find(std::string(identity));
        if (found != held.end()) {
            return pubsub_itc_fw::CommandLookup{pubsub_itc_fw::CommandInWal{found->second, std::nullopt}, false};
        }
        return pubsub_itc_fw::CommandLookup{std::nullopt, record_full};
    }
    bool answer_from_wal(const pubsub_itc_fw_app::WalRecordView& /*inbound*/, const pubsub_itc_fw::CommandInWal& command) override {
        answered.push_back(command.record_id);
        return report_held;
    }
    void refuse(const pubsub_itc_fw::ConnectionID& came_by, const pubsub_itc_fw_app::WalRecordView& /*inbound*/, int64_t first_seq_no) override {
        refused_on.push_back(came_by.get_value());
        refused_first.push_back(first_seq_no);
    }
    [[nodiscard]] bool order_has_cancel(std::string_view order_identity) override {
        return orders_with_a_cancel.count(std::string(order_identity)) != 0;
    }
    void refuse_second_cancel(const pubsub_itc_fw::ConnectionID& came_by, const pubsub_itc_fw_app::WalRecordView& inbound) override {
        second_cancels_refused_on.push_back(came_by.get_value());
        second_cancels_refused.emplace_back(inbound.cl_ord_id);
    }
    void refuse_record_full(const pubsub_itc_fw::ConnectionID& came_by, const pubsub_itc_fw_app::WalRecordView& /*inbound*/) override {
        refused_record_full_on.push_back(came_by.get_value());
    }
    int64_t discard_command_search() override {
        ++searches_discarded;
        return 0;
    }
    [[nodiscard]] pubsub_itc_fw::ReplicatedWal::CommandCheckCounts command_check_counts() const override {
        return {};
    }

    // Holds the command from @p comp_id with @p cl_ord_id, arriving by the FIX gateway, as record @p record_id.
    void hold(const std::string& comp_id, const std::string& cl_ord_id, int64_t record_id) {
        std::array<char, pubsub_itc_fw::CommandIdentityInterface::max_identity_size> buffer{};
        const size_t size = write_command_identity(comp_id, gateway_ids::fix_order_gateway, cl_ord_id, buffer.data(), buffer.size());
        held[std::string(buffer.data(), size)] = record_id;
    }

    // Marks the order from @p comp_id with @p cl_ord_id, arriving by the FIX gateway, as having a cancel in the WAL.
    void give_a_cancel(const std::string& comp_id, const std::string& cl_ord_id) {
        std::array<char, pubsub_itc_fw::CommandIdentityInterface::max_identity_size> buffer{};
        const size_t size = write_command_identity(comp_id, gateway_ids::fix_order_gateway, cl_ord_id, buffer.data(), buffer.size());
        orders_with_a_cancel.insert(std::string(buffer.data(), size));
    }

    std::map<std::string, int64_t> held;
    std::set<std::string> orders_with_a_cancel;
    // Whether the record of command identifiers is full, so that a command it does not hold cannot be settled.
    bool record_full{false};
    std::vector<int> refused_record_full_on;
    std::vector<int> second_cancels_refused_on;
    std::vector<std::string> second_cancels_refused;
    bool report_held{true};
    std::vector<int64_t> searched_from;
    std::vector<int64_t> answered;
    std::vector<int> refused_on;
    std::vector<int64_t> refused_first;
    int searches_discarded{0};
};

class CommandChecksTest : public ::testing::Test {
  protected:
    void SetUp() override {
        checks_ = std::make_unique<CommandChecks>(links_, logger_);
    }

    // Whether a command is sent for the first time, or sent again by its gateway after a change of leader.
    enum class Sending { first_time, sent_again };

    static pubsub_itc_fw_app::WalRecordView command(std::string_view comp_id, std::string_view cl_ord_id, Sending sending) {
        pubsub_itc_fw_app::WalRecordView view{};
        view.has_sender_comp_id = !comp_id.empty();
        view.sender_comp_id = comp_id;
        view.has_cl_ord_id = !cl_ord_id.empty();
        view.cl_ord_id = cl_ord_id;
        view.has_origin_gateway_id = true;
        view.origin_gateway_id = gateway_ids::fix_order_gateway;
        view.has_sent_again = true;
        view.sent_again = sending == Sending::sent_again;
        view.has_gateway_ingress_ns = true;
        view.gateway_ingress_ns = 5000;
        return view;
    }

    static pubsub_itc_fw_app::WalRecordView cancel(std::string_view comp_id, std::string_view cl_ord_id, std::string_view orig_cl_ord_id, Sending sending) {
        pubsub_itc_fw_app::WalRecordView view = command(comp_id, cl_ord_id, sending);
        view.pdu_id = static_cast<int16_t>(pubsub_itc_fw_app::PduId::PduIdTag::OrderCancelRequest);
        view.has_orig_cl_ord_id = true;
        view.orig_cl_ord_id = orig_cl_ord_id;
        return view;
    }

    Outcome check_cancel(std::string_view comp_id, std::string_view cl_ord_id, std::string_view orig_cl_ord_id, Sending sending) {
        return checks_->check(came_by_, cancel(comp_id, cl_ord_id, orig_cl_ord_id, sending), start_);
    }

    Outcome check(std::string_view comp_id, std::string_view cl_ord_id, Sending sending, CommandChecks::Clock::duration after = seconds{0}) {
        return checks_->check(came_by_, command(comp_id, cl_ord_id, sending), start_ + after);
    }

    bool logged(const std::string& text) {
        logger_.flush();
        for (const std::string& line : log_) {
            if (line.find(text) != std::string::npos) {
                return true;
            }
        }
        return false;
    }

    std::vector<std::string> log_;
    pubsub_itc_fw::QuillLogger logger_{pubsub_itc_fw::FwLogLevel::Info, [this](const std::string& line) { log_.push_back(line); }};
    RecordingLinks links_;
    std::unique_ptr<CommandChecks> checks_;
    const pubsub_itc_fw::ConnectionID came_by_{41};
    const CommandChecks::Clock::time_point start_ = CommandChecks::Clock::now();
};

} // namespaces

TEST_F(CommandChecksTest, ACommandTheWalDoesNotHoldIsSequenced) {
    EXPECT_EQ(check("MEMBER1", "A1", Sending::first_time), Outcome::sequence_it);
    EXPECT_EQ(checks_->sent_again_sequenced(), 0) << "only a command sent again is counted";
    EXPECT_EQ(links_.searched_from, (std::vector<int64_t>{std::numeric_limits<int64_t>::min()})) << "a ClOrdID may be reused from any time today";
}

TEST_F(CommandChecksTest, ACommandSentAgainThatTheWalDoesNotHoldIsSequencedAndCounted) {
    EXPECT_EQ(check("MEMBER1", "A1", Sending::sent_again), Outcome::sequence_it);
    EXPECT_EQ(checks_->sent_again_sequenced(), 1);
    EXPECT_EQ(links_.searched_from, (std::vector<int64_t>{5000})) << "a command sent again was first sent no earlier than its gateway received it";
}

TEST_F(CommandChecksTest, ACommandThatReusesAClOrdIdIsRefusedOnTheConnectionItCameBy) {
    links_.hold("MEMBER1", "A1", 7);
    EXPECT_EQ(check("MEMBER1", "A1", Sending::first_time), Outcome::not_sequenced);
    EXPECT_EQ(links_.refused_on, (std::vector<int>{41}));
    EXPECT_EQ(links_.refused_first, (std::vector<int64_t>{7}));
    EXPECT_TRUE(links_.answered.empty());
    EXPECT_EQ(checks_->refused_reused_identifier(), 1);
    EXPECT_TRUE(logged("refusing comp_id='MEMBER1' ClOrdID=A1"));
}

TEST_F(CommandChecksTest, TheSameClOrdIdFromAnotherMemberIsAnotherCommand) {
    links_.hold("MEMBER1", "A1", 7);
    EXPECT_EQ(check("MEMBER2", "A1", Sending::first_time), Outcome::sequence_it);
    EXPECT_TRUE(links_.refused_on.empty());
}

TEST_F(CommandChecksTest, TheSameClOrdIdByTheOtherGatewayIsAnotherCommand) {
    links_.hold("MEMBER1", "A1", 7);
    pubsub_itc_fw_app::WalRecordView by_binary = command("MEMBER1", "A1", Sending::first_time);
    by_binary.origin_gateway_id = gateway_ids::binary_order_gateway;
    EXPECT_EQ(checks_->check(came_by_, by_binary, start_), Outcome::sequence_it);
    EXPECT_TRUE(links_.refused_on.empty());
}

TEST_F(CommandChecksTest, ACommandSentAgainThatTheWalHoldsIsAnsweredFromTheWal) {
    links_.hold("MEMBER1", "A1", 7);
    EXPECT_EQ(check("MEMBER1", "A1", Sending::sent_again), Outcome::not_sequenced);
    EXPECT_EQ(links_.answered, (std::vector<int64_t>{7}));
    EXPECT_TRUE(links_.refused_on.empty()) << "sent again is not a reuse";
    EXPECT_EQ(checks_->sent_again_already_in_wal(), 1);
    EXPECT_EQ(checks_->answered_from_wal(), 1);
}

TEST_F(CommandChecksTest, ACommandSentAgainWithNoReportInTheWalIsPassedOverForTheEngineToAnswer) {
    links_.hold("MEMBER1", "A1", 7);
    links_.report_held = false;
    EXPECT_EQ(check("MEMBER1", "A1", Sending::sent_again), Outcome::not_sequenced);
    EXPECT_EQ(checks_->sent_again_already_in_wal(), 1);
    EXPECT_EQ(checks_->answered_from_wal(), 0);
}

TEST_F(CommandChecksTest, ACommandThatDoesNotSayWhoseItIsIsSequencedUncheckedAndLoggedOnce) {
    EXPECT_EQ(check("", "A1", Sending::first_time), Outcome::sequence_it);
    EXPECT_EQ(check("MEMBER1", "", Sending::first_time), Outcome::sequence_it);
    EXPECT_EQ(checks_->unchecked_without_identity(), 2);
    EXPECT_TRUE(links_.searched_from.empty()) << "nothing to look for";
    logger_.flush();
    int errors = 0;
    for (const std::string& line : log_) {
        errors += line.find("cannot be checked against the WAL") != std::string::npos ? 1 : 0;
    }
    EXPECT_EQ(errors, 1);
}

TEST_F(CommandChecksTest, TheSummaryIsLoggedAMinuteAfterTheLastCommandSentAgainOrRefused) {
    links_.hold("MEMBER1", "A1", 7);
    check("MEMBER1", "A1", Sending::first_time);
    checks_->tick(start_ + CommandChecks::summary_idle_limit - seconds{1});
    EXPECT_EQ(links_.searches_discarded, 0);
    checks_->tick(start_ + CommandChecks::summary_idle_limit);
    EXPECT_EQ(links_.searches_discarded, 1);
    EXPECT_TRUE(logged("since the last summary of checks"));
    EXPECT_EQ(checks_->refused_reused_identifier(), 0) << "the counts start again";
    checks_->tick(start_ + 2 * CommandChecks::summary_idle_limit);
    EXPECT_EQ(links_.searches_discarded, 1) << "nothing checked since";
}

TEST_F(CommandChecksTest, AnOrdinaryCommandDoesNotStartTheWaitForASummary) {
    check("MEMBER1", "A1", Sending::first_time);
    checks_->tick(start_ + CommandChecks::summary_idle_limit);
    EXPECT_EQ(links_.searches_discarded, 0);
}

TEST_F(CommandChecksTest, EachCommandSentAgainPutsTheSummaryOff) {
    check("MEMBER1", "A1", Sending::sent_again);
    check("MEMBER1", "A2", Sending::sent_again, seconds{30});
    checks_->tick(start_ + CommandChecks::summary_idle_limit);
    EXPECT_EQ(links_.searches_discarded, 0);
    checks_->tick(start_ + seconds{30} + CommandChecks::summary_idle_limit);
    EXPECT_EQ(links_.searches_discarded, 1);
}

TEST_F(CommandChecksTest, StoppingLeadingLogsTheSummaryIfAnythingWasChecked) {
    checks_->stopped_leading();
    EXPECT_EQ(links_.searches_discarded, 0);
    check("MEMBER1", "A1", Sending::sent_again);
    checks_->stopped_leading();
    EXPECT_EQ(links_.searches_discarded, 1);
    EXPECT_TRUE(logged("this instance has stopped leading"));
}

// docs/availability/the_record_of_commands_never_stops_trading.md, section 3.2: an order can be cancelled once, so a
// cancel for an order that already has one is refused without being sequenced, and takes no entry.
TEST_F(CommandChecksTest, ACancelForAnOrderThatAlreadyHasACancelIsRefusedAndNotSequenced) {
    links_.give_a_cancel("MEMBER1", "A1");
    EXPECT_EQ(check_cancel("MEMBER1", "C2", "A1", Sending::first_time), Outcome::not_sequenced);
    EXPECT_EQ(links_.second_cancels_refused, (std::vector<std::string>{"C2"}));
    EXPECT_EQ(links_.second_cancels_refused_on, (std::vector<int>{came_by_.get_value()}));
    EXPECT_TRUE(links_.refused_on.empty()) << "not refused as a ClOrdID used again";
    EXPECT_EQ(checks_->refused_second_cancel(), 1);
}

TEST_F(CommandChecksTest, AFirstCancelForAnOrderIsSequenced) {
    EXPECT_EQ(check_cancel("MEMBER1", "C1", "A1", Sending::first_time), Outcome::sequence_it);
    EXPECT_TRUE(links_.second_cancels_refused.empty());
}

// Another member's order with the same ClOrdID is another order: its cancel says nothing about this member's.
TEST_F(CommandChecksTest, ACancelIsCheckedAgainstTheOrderOfItsOwnMember) {
    links_.give_a_cancel("MEMBER2", "A1");
    EXPECT_EQ(check_cancel("MEMBER1", "C1", "A1", Sending::first_time), Outcome::sequence_it);
    EXPECT_TRUE(links_.second_cancels_refused.empty());
}

// The first cancel sent again after a change of leader is found by its own ClOrdID and answered, not refused as a second.
TEST_F(CommandChecksTest, TheFirstCancelSentAgainIsAnsweredNotRefusedAsASecondCancel) {
    links_.hold("MEMBER1", "C1", 7);
    links_.give_a_cancel("MEMBER1", "A1");
    EXPECT_EQ(check_cancel("MEMBER1", "C1", "A1", Sending::sent_again), Outcome::not_sequenced);
    EXPECT_EQ(links_.answered, (std::vector<int64_t>{7}));
    EXPECT_TRUE(links_.second_cancels_refused.empty());
}

// A cancel whose own ClOrdID was used before is refused for that, whatever its order.
TEST_F(CommandChecksTest, ACancelReusingAClOrdIDIsRefusedForThatFirst) {
    links_.hold("MEMBER1", "C1", 7);
    links_.give_a_cancel("MEMBER1", "A1");
    EXPECT_EQ(check_cancel("MEMBER1", "C1", "A1", Sending::first_time), Outcome::not_sequenced);
    EXPECT_EQ(links_.refused_first, (std::vector<int64_t>{7}));
    EXPECT_TRUE(links_.second_cancels_refused.empty());
}

// A new order is never taken for a cancel, whatever the WAL holds.
TEST_F(CommandChecksTest, ANewOrderIsNeverRefusedAsASecondCancel) {
    links_.give_a_cancel("MEMBER1", "A1");
    EXPECT_EQ(check("MEMBER1", "A2", Sending::first_time), Outcome::sequence_it);
    EXPECT_TRUE(links_.second_cancels_refused.empty());
}

// docs/availability/the_record_of_commands_never_stops_trading.md, section 7: once the record is full, a command it does
// not hold is refused, never searched for and never sequenced.
TEST_F(CommandChecksTest, ACommandAFullRecordCannotSettleIsRefusedAndNotSequenced) {
    links_.record_full = true;
    EXPECT_EQ(check("MEMBER1", "A1", Sending::first_time), Outcome::not_sequenced);
    EXPECT_EQ(check_cancel("MEMBER1", "C1", "A0", Sending::first_time), Outcome::not_sequenced);
    EXPECT_EQ(links_.refused_record_full_on, (std::vector<int>{came_by_.get_value(), came_by_.get_value()}));
    EXPECT_EQ(checks_->refused_record_full(), 2);
}

// A command a full record does hold is still settled, and one sent again is answered as before.
TEST_F(CommandChecksTest, ACommandAFullRecordHoldsIsStillSettled) {
    links_.record_full = true;
    links_.hold("MEMBER1", "A1", 7);
    EXPECT_EQ(check("MEMBER1", "A1", Sending::sent_again), Outcome::not_sequenced);
    EXPECT_EQ(links_.answered, (std::vector<int64_t>{7}));
    EXPECT_TRUE(links_.refused_record_full_on.empty());
}

} // namespaces

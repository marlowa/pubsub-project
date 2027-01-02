// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <random>
#include <string>
#include <utility>
#include <vector>

#include <gtest/gtest.h>

#include <matching_engine_test_events.hpp>
#include <pubsub_itc_fw/ConnectionID.hpp>
#include <pubsub_itc_fw/FwLogLevel.hpp>
#include <pubsub_itc_fw/QuillLogger.hpp>
#include <venue_messages.hpp>

#include "EngineReportSending.hpp"
#include "GatewayIds.hpp"
#include "HeldEngineReport.hpp"
#include "NumberedReports.hpp"
#include "SessionIdentity.hpp"

namespace matching_engine::tests {

namespace {

using Sequencer = EngineReportSending::Sequencer;

// What EngineReportSending asks the thread to do, copied, because the envelope is valid only during the call.
struct RecordingLinks : public EngineReportSendingLinksInterface {
    struct Sent {
        int connection{0};
        int64_t seq_no{0};
        std::string payload;
        int32_t epoch{0};
        int64_t number{0};
        bool poss_resend{false};
        bool has_gateway_ingress_ns{false};
        int64_t gateway_ingress_ns{0};
        std::string comp_id;
        int64_t produced_by{0};
    };
    void send_report(const pubsub_itc_fw::ConnectionID& connection, int64_t seq_no, const pubsub_itc_fw_app::WalRecord& envelope) override {
        sent.push_back(Sent{connection.get_value(), seq_no, std::string(reinterpret_cast<const char*>(envelope.payload.data), envelope.payload.size),
                            envelope.report_engine_epoch, envelope.report_number, envelope.poss_resend, envelope.has_gateway_ingress_ns,
                            envelope.gateway_ingress_ns, std::string(envelope.sender_comp_id), envelope.produced_by_seq_no});
    }
    void reports_lost(ReportsSequencer sequencer, const NumberedReports::Position& received, const NumberedReports::Position& lost) override {
        lost_reports.push_back(Lost{sequencer, received.number, lost.number});
    }
    void reports_held(int64_t count) override {
        held_events.push_back(count);
    }
    void reports_released(pubsub_itc_fw_app::ReleaseReason reason, int64_t count) override {
        released_events.emplace_back(reason, count);
    }
    void reports_discarded(int64_t count) override {
        discarded_events.push_back(count);
    }
    // The payloads sent on @p connection, in the order sent.
    [[nodiscard]] std::vector<std::string> sent_on(int connection) const {
        std::vector<std::string> payloads;
        for (const Sent& one : sent) {
            if (one.connection == connection) {
                payloads.push_back(one.payload);
            }
        }
        return payloads;
    }
    struct Lost {
        ReportsSequencer sequencer;
        int64_t received{0};
        int64_t lost{0};
    };
    std::vector<Lost> lost_reports;
    std::vector<Sent> sent;
    std::vector<int64_t> held_events;
    std::vector<std::pair<pubsub_itc_fw_app::ReleaseReason, int64_t>> released_events;
    std::vector<int64_t> discarded_events;
};

class EngineReportSendingTest : public ::testing::Test {
  protected:
    void SetUp() override {
        sending_ = std::make_unique<EngineReportSending>(true, links_, logger_, kept_bytes, bytes_at_once);
    }

    // Sends a report whose bytes are @p text, answering command @p seq_no and produced by applying @p produced_by, which is
    // @p seq_no itself when it is not given.
    bool send(const std::string& text, int64_t seq_no = 1, int32_t epoch = 7, bool holding_until_entitled = false, bool poss_resend = false,
              int64_t produced_by = -1) {
        const EngineReportSending::Report report{
            reinterpret_cast<const uint8_t*>(text.data()), text.size(), seq_no, produced_by < 0 ? seq_no : produced_by, &session_, poss_resend, false, 0};
        return sending_->send(report, epoch, holding_until_entitled);
    }

    // Connects to @p sequencer as @p connection, and has it say that the last report it received is number @p received
    // under epoch 7.
    void connect(Sequencer sequencer, const pubsub_itc_fw::ConnectionID& connection, int64_t received = 0) {
        sending_->connection_established(sequencer, connection);
        sending_->received_through(sequencer, NumberedReports::Position{received == 0 ? 0 : 7, received});
    }

    void connect_both() {
        connect(Sequencer::primary, primary_);
        connect(Sequencer::secondary, secondary_);
    }

    // The numbers sent on @p connection, in the order sent.
    [[nodiscard]] std::vector<int64_t> numbers_on(int connection) const {
        std::vector<int64_t> numbers;
        for (const RecordingLinks::Sent& one : links_.sent) {
            if (one.connection == connection) {
                numbers.push_back(one.number);
            }
        }
        return numbers;
    }

    std::vector<std::string> log_;
    pubsub_itc_fw::QuillLogger logger_{pubsub_itc_fw::FwLogLevel::Info, [this](const std::string& line) { log_.push_back(line); }};
    RecordingLinks links_;
    static constexpr int64_t kept_bytes = 64 * 1024 * 1024;
    static constexpr int64_t bytes_at_once = 16 * 1024 * 1024;
    std::unique_ptr<EngineReportSending> sending_;
    const fix_common::SessionIdentity session_ = fix_common::SessionIdentity::make("MEMBER", gateway_ids::fix_order_gateway);
    const pubsub_itc_fw::ConnectionID primary_{11};
    const pubsub_itc_fw::ConnectionID secondary_{12};
};

} // namespaces

TEST_F(EngineReportSendingTest, AReportIsSentToBothSequencersNumberedFromOneUnderItsEpoch) {
    connect_both();
    ASSERT_TRUE(send("report-1"));
    ASSERT_TRUE(send("report-2"));
    EXPECT_EQ(links_.sent_on(11), (std::vector<std::string>{"report-1", "report-2"}));
    EXPECT_EQ(links_.sent_on(12), (std::vector<std::string>{"report-1", "report-2"}));
    EXPECT_EQ(links_.sent[0].number, 1);
    EXPECT_EQ(links_.sent[1].number, 1) << "the same number on each connection";
    EXPECT_EQ(links_.sent[2].number, 2);
    EXPECT_EQ(links_.sent[0].epoch, 7);
    EXPECT_EQ(links_.sent[0].comp_id, "MEMBER");
}

TEST_F(EngineReportSendingTest, ANewEpochNumbersFromOneAgain) {
    connect_both();
    ASSERT_TRUE(send("report-1", 1, 7));
    ASSERT_TRUE(send("report-2", 2, 7));
    ASSERT_TRUE(send("report-3", 3, 8));
    EXPECT_EQ(links_.sent.back().number, 1);
    EXPECT_EQ(links_.sent.back().epoch, 8);
}

TEST_F(EngineReportSendingTest, TheMarkOfAPossibleRepeatAndTheGatewaysTimeAreCarried) {
    connect_both();
    const std::string text = "report";
    const EngineReportSending::Report report{reinterpret_cast<const uint8_t*>(text.data()), text.size(), 5, 5, &session_, true, true, 123'456'789};
    ASSERT_TRUE(sending_->send(report, 7, false));
    EXPECT_TRUE(links_.sent[0].poss_resend);
    EXPECT_TRUE(links_.sent[0].has_gateway_ingress_ns);
    EXPECT_EQ(links_.sent[0].gateway_ingress_ns, 123'456'789);
    EXPECT_EQ(links_.sent[0].seq_no, 5);
}

// A cancel of a session's orders, produced by applying command 11, answers no member's command: it is sent with 0 in the
// transport header and 11 on its envelope, whether it is sent at once or held and sent later (docs/bug_list.md, BUG-0263).
TEST_F(EngineReportSendingTest, TheCommandThatProducedAReportIsCarriedWhetherItIsSentAtOnceOrHeld) {
    connect_both();
    ASSERT_TRUE(send("cancel-sent-at-once", 0, 7, false, false, 11));
    EXPECT_FALSE(send("cancel-held", 0, 7, true, false, 12));
    sending_->release_now_serving(7);
    ASSERT_EQ(links_.sent.size(), 4U);
    for (const auto& one : links_.sent) {
        EXPECT_EQ(one.seq_no, 0) << one.payload;
        EXPECT_EQ(one.produced_by, one.payload == "cancel-sent-at-once" ? 11 : 12) << one.payload;
    }
}

TEST_F(EngineReportSendingTest, ReportsAreHeldUntilTheEngineServesAndThenSentNumberedUnderTheEpochThen) {
    connect_both();
    EXPECT_FALSE(send("report-1", 1, 7, true));
    EXPECT_FALSE(send("report-2", 2, 7, true));
    EXPECT_TRUE(links_.sent.empty());
    connect(Sequencer::primary, primary_);
    EXPECT_TRUE(links_.sent.empty()) << "a connection made does not release reports held until the engine knows whether it serves";
    sending_->release_now_serving(9);
    EXPECT_EQ(links_.sent_on(11), (std::vector<std::string>{"report-1", "report-2"}));
    EXPECT_EQ(links_.sent_on(12), (std::vector<std::string>{"report-1", "report-2"}));
    EXPECT_EQ(links_.sent[0].epoch, 9);
    ASSERT_EQ(links_.released_events.size(), 1U);
    EXPECT_EQ(links_.released_events[0].first, pubsub_itc_fw_app::ReleaseReason::NowServes);
    EXPECT_EQ(links_.released_events[0].second, 2);
    EXPECT_EQ(sending_->held(), 0U);
}

TEST_F(EngineReportSendingTest, ReportsWaitingForOneSequencerAreNotCountedAsWaitingForTheOther) {
    EXPECT_FALSE(send("report-1", 1));
    EXPECT_FALSE(send("report-2", 2));
    EXPECT_EQ(sending_->held(), 2U);
    connect(Sequencer::primary, primary_);
    EXPECT_EQ(links_.sent_on(11), (std::vector<std::string>{"report-1", "report-2"}));
    EXPECT_EQ(sending_->held(), 0U) << "each has been sent to one sequencer";
    EXPECT_EQ(sending_->held_not_sent_to(Sequencer::primary), 0U);
    EXPECT_EQ(sending_->held_not_sent_to(Sequencer::secondary), 0U) << "it is not connected, so they wait for it and not for the engine";
}

TEST_F(EngineReportSendingTest, ReportsHeldUntilTheEngineServesAreDiscardedWhenItFollows) {
    connect_both();
    EXPECT_FALSE(send("report-1", 1, 7, true));
    sending_->discard("this instance follows");
    EXPECT_EQ(links_.discarded_events, (std::vector<int64_t>{1}));
    sending_->release_now_serving(7);
    EXPECT_TRUE(links_.sent.empty());
}

TEST_F(EngineReportSendingTest, WithNoConnectionReportsAreHeldAndTheStartIsSaidOnce) {
    EXPECT_FALSE(send("report-1"));
    EXPECT_FALSE(send("report-2"));
    EXPECT_EQ(links_.held_events, (std::vector<int64_t>{1})) << "said once, counting the report that began it";
    EXPECT_EQ(sending_->held(), 2U);
}

TEST_F(EngineReportSendingTest, NothingIsSentOnANewConnectionUntilTheSequencerSaysWhatItReceived) {
    EXPECT_FALSE(send("report-1"));
    sending_->connection_established(Sequencer::primary, primary_);
    EXPECT_FALSE(send("report-2"));
    EXPECT_TRUE(links_.sent.empty());
    EXPECT_EQ(sending_->held_not_sent_to(Sequencer::primary), 0U) << "they wait for the sequencer's answer, not for the engine";
    sending_->received_through(Sequencer::primary, NumberedReports::Position{});
    EXPECT_EQ(links_.sent_on(11), (std::vector<std::string>{"report-1", "report-2"}));
    ASSERT_EQ(links_.released_events.size(), 1U);
    EXPECT_EQ(links_.released_events[0].first, pubsub_itc_fw_app::ReleaseReason::ConnectionMade);
    EXPECT_EQ(links_.released_events[0].second, 2);
}

// The reports on their way when a connection closes, and those produced while it is down, are sent when it is made again: each
// once, in order, with its own number, and not marked as a possible repeat (docs/bug_list.md, BUG-0412).
TEST_F(EngineReportSendingTest, WhatTheSequencerDidNotReceiveIsSentAgainAndNothingElse) {
    connect_both();
    for (int64_t command = 1; command <= 5; ++command) {
        ASSERT_TRUE(send("report-" + std::to_string(command), command));
    }
    sending_->connection_lost(Sequencer::primary);
    EXPECT_TRUE(send("report-6", 6)) << "sent to the other sequencer";
    links_.sent.clear();
    connect(Sequencer::primary, pubsub_itc_fw::ConnectionID{21}, 3);
    ASSERT_TRUE(send("report-7", 7));
    EXPECT_EQ(links_.sent_on(21), (std::vector<std::string>{"report-4", "report-5", "report-6", "report-7"}));
    EXPECT_EQ(numbers_on(21), (std::vector<int64_t>{4, 5, 6, 7}));
    EXPECT_EQ(links_.sent_on(12), (std::vector<std::string>{"report-7"})) << "the sequencer whose connection stayed up is sent nothing twice";
    for (const RecordingLinks::Sent& one : links_.sent) {
        EXPECT_FALSE(one.poss_resend) << one.payload;
    }
    EXPECT_TRUE(links_.lost_reports.empty());
}

TEST_F(EngineReportSendingTest, ManyReportsAreSentAFewThousandAtATimeAndANewOneWaitsBehindThem) {
    connect(Sequencer::secondary, secondary_);
    constexpr int64_t count = 2 * EngineReportSending::reports_at_once + 10;
    for (int64_t command = 1; command <= count; ++command) {
        ASSERT_TRUE(send("report", command));
    }
    connect(Sequencer::primary, primary_);
    EXPECT_EQ(static_cast<int64_t>(numbers_on(11).size()), EngineReportSending::reports_at_once);
    EXPECT_EQ(static_cast<int64_t>(sending_->held_not_sent_to(Sequencer::primary)), count - EngineReportSending::reports_at_once);
    ASSERT_TRUE(send("a-new-one", count + 1));
    EXPECT_EQ(static_cast<int64_t>(numbers_on(11).size()), EngineReportSending::reports_at_once) << "the new one overtook those that wait";
    sending_->connection_written(primary_);
    sending_->connection_written(primary_);
    const std::vector<int64_t> numbers = numbers_on(11);
    ASSERT_EQ(static_cast<int64_t>(numbers.size()), count + 1);
    for (int64_t index = 0; index < count + 1; ++index) {
        ASSERT_EQ(numbers[static_cast<size_t>(index)], index + 1);
    }
    ASSERT_TRUE(send("at-once", count + 2));
    EXPECT_EQ(links_.sent_on(11).back(), "at-once");
}

TEST_F(EngineReportSendingTest, FewerKeptReportsAreSentAtATimeWhenTheyAreLarge) {
    connect(Sequencer::secondary, secondary_);
    const std::string large(1024 * 1024, 'x');
    constexpr int64_t at_once = bytes_at_once / (1024 * 1024);
    constexpr int64_t count = 2 * at_once + 3;
    for (int64_t command = 1; command <= count; ++command) {
        ASSERT_TRUE(send(large, command));
    }
    connect(Sequencer::primary, primary_);
    EXPECT_EQ(static_cast<int64_t>(numbers_on(11).size()), at_once);
    sending_->connection_written(primary_);
    EXPECT_EQ(static_cast<int64_t>(numbers_on(11).size()), 2 * at_once);
    sending_->connection_written(primary_);
    EXPECT_EQ(static_cast<int64_t>(numbers_on(11).size()), count);
}

TEST_F(EngineReportSendingTest, WhatCanNoLongerBeSentIsSaid) {
    connect_both();
    ASSERT_TRUE(send("report"));
    sending_->connection_lost(Sequencer::primary);
    for (int64_t index = 0; index < EngineReportSending::numbered_report_capacity + 4; ++index) {
        ASSERT_TRUE(send("report"));
    }
    connect(Sequencer::primary, pubsub_itc_fw::ConnectionID{21}, 1);
    ASSERT_EQ(links_.lost_reports.size(), 1U);
    EXPECT_EQ(links_.lost_reports[0].sequencer, Sequencer::primary);
    EXPECT_EQ(links_.lost_reports[0].received, 1);
    EXPECT_EQ(links_.lost_reports[0].lost, 5);
    EXPECT_EQ(numbers_on(21).front(), 6);
}

TEST_F(EngineReportSendingTest, AReportOverwrittenAfterTheSequencerReceivedItIsNoLoss) {
    connect_both();
    for (int64_t index = 0; index < EngineReportSending::numbered_report_capacity + 5; ++index) {
        ASSERT_TRUE(send("report"));
    }
    sending_->connection_lost(Sequencer::primary);
    connect(Sequencer::primary, pubsub_itc_fw::ConnectionID{21}, 5);
    EXPECT_TRUE(links_.lost_reports.empty());
}

TEST_F(EngineReportSendingTest, AnEngineThatFollowsForgetsTheReportsItSentWhileItLed) {
    connect_both();
    ASSERT_TRUE(send("sent-while-leading"));
    sending_->connection_lost(Sequencer::primary);
    sending_->discard("this instance follows");
    connect(Sequencer::primary, pubsub_itc_fw::ConnectionID{21});
    EXPECT_TRUE(links_.sent_on(21).empty()) << "the engine that leads now sends what the WAL lacks";
    ASSERT_TRUE(send("leading-again", 9, 8));
    EXPECT_EQ(links_.sent_on(21), (std::vector<std::string>{"leading-again"}));
}

TEST_F(EngineReportSendingTest, ReportsOfALaterLeadershipAreSentWhateverTheEarlierOneSent) {
    ASSERT_FALSE(send("report-1", 1, 8));
    connect(Sequencer::primary, primary_, 500);
    EXPECT_EQ(links_.sent_on(11), (std::vector<std::string>{"report-1"})) << "number 500 was under epoch 7";
}

// With high availability off an engine started again numbers from 1 under the same epoch. What the sequencer says when the
// engine first connects to it is of the process before; what it says after that is of this one.
TEST_F(EngineReportSendingTest, WithHighAvailabilityOffTheNumbersOfTheProcessBeforeArePassedOver) {
    sending_ = std::make_unique<EngineReportSending>(false, links_, logger_, kept_bytes, bytes_at_once);
    EXPECT_FALSE(send("report-1"));
    EXPECT_FALSE(send("report-2"));
    connect(Sequencer::primary, primary_, 500);
    EXPECT_EQ(links_.sent_on(11), (std::vector<std::string>{"report-1", "report-2"}));
    sending_->connection_lost(Sequencer::primary);
    connect(Sequencer::primary, pubsub_itc_fw::ConnectionID{21}, 1);
    EXPECT_EQ(links_.sent_on(21), (std::vector<std::string>{"report-2"}));
}

// Connections close at random moments, with some of what was sent on them not received, and reports are produced throughout.
// Each sequencer must receive every report once, in order.
TEST_F(EngineReportSendingTest, WhateverMomentsTheConnectionsCloseEachReportIsReceivedOnceAndInOrder) {
    for (uint32_t seed = 1; seed <= 200; ++seed) {
        std::mt19937 random(seed);
        links_.sent.clear();
        sending_ = std::make_unique<EngineReportSending>(true, links_, logger_, kept_bytes, bytes_at_once);
        struct Receiver {
            Sequencer sequencer;
            int connection{0}; // 0 while there is none
            bool answered{false};
            std::vector<int64_t> received{};
        };
        std::array<Receiver, 2> receivers{Receiver{Sequencer::primary}, Receiver{Sequencer::secondary}};
        int next_connection = 100;
        // Hands each sequencer what was sent on its connection, but for a last part, which is on its way still or lost.
        const auto deliver = [&](Receiver& receiver, size_t left_out) {
            std::vector<int64_t> on_it = numbers_on(receiver.connection);
            on_it.resize(on_it.size() - std::min(on_it.size(), left_out));
            // What it already took from this connection stands at the front.
            const int64_t last = receiver.received.empty() ? 0 : receiver.received.back();
            for (const int64_t number : on_it) {
                if (number > last) {
                    receiver.received.push_back(number);
                }
            }
        };
        int64_t produced = 0;
        for (int step = 0; step < 300; ++step) {
            Receiver& receiver = receivers.at(random() % 2);
            const uint32_t choice = random() % 10;
            if (choice < 6) {
                static_cast<void>(send("report", ++produced));
            } else if (receiver.connection == 0) {
                receiver.connection = ++next_connection;
                receiver.answered = false;
                sending_->connection_established(receiver.sequencer, pubsub_itc_fw::ConnectionID{receiver.connection});
            } else if (!receiver.answered) {
                receiver.answered = true;
                const int64_t last = receiver.received.empty() ? 0 : receiver.received.back();
                sending_->received_through(receiver.sequencer, NumberedReports::Position{last == 0 ? 0 : 7, last});
            } else {
                deliver(receiver, random() % 5);
                receiver.connection = 0;
                sending_->connection_lost(receiver.sequencer);
            }
        }
        for (Receiver& receiver : receivers) {
            if (receiver.connection == 0) {
                receiver.connection = ++next_connection;
                sending_->connection_established(receiver.sequencer, pubsub_itc_fw::ConnectionID{receiver.connection});
            }
            const int64_t last = receiver.received.empty() ? 0 : receiver.received.back();
            sending_->received_through(receiver.sequencer, NumberedReports::Position{last == 0 ? 0 : 7, last});
            deliver(receiver, 0);
            ASSERT_EQ(static_cast<int64_t>(receiver.received.size()), produced) << "seed " << seed;
            for (int64_t index = 0; index < produced; ++index) {
                ASSERT_EQ(receiver.received[static_cast<size_t>(index)], index + 1) << "seed " << seed;
            }
        }
    }
}

TEST_F(EngineReportSendingTest, PastTheLimitWhileHoldingUntilTheEngineServesReportsAreSent) {
    connect_both();
    for (size_t index = 0; index < EngineReportSending::max_held_reports; ++index) {
        ASSERT_FALSE(send("held", 1, 7, true));
    }
    EXPECT_TRUE(send("over-the-limit", 2, 7, true));
    EXPECT_EQ(links_.sent_on(11), (std::vector<std::string>{"over-the-limit"}));
    EXPECT_EQ(sending_->held(), EngineReportSending::max_held_reports);
}

TEST_F(EngineReportSendingTest, ReportsKeptWhileFollowingAreSentWhenTheEngineTakesTheLead) {
    const std::array<uint8_t, 4> bytes{'k', 'e', 'p', 't'};
    HeldEngineReport kept;
    kept.bytes = bytes.data();
    kept.size = bytes.size();
    kept.seq_no = 4;
    kept.session = session_;
    kept.poss_resend = true;
    sending_->hold(kept);
    connect_both();
    EXPECT_TRUE(links_.sent.empty());
    sending_->send_held(7);
    EXPECT_EQ(links_.sent_on(11), (std::vector<std::string>{"kept"}));
    EXPECT_EQ(links_.sent_on(12), (std::vector<std::string>{"kept"}));
    EXPECT_TRUE(links_.sent[0].poss_resend);
    EXPECT_TRUE(links_.released_events.empty()) << "said nothing";
}

} // namespaces

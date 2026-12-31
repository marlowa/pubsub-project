// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <optional>

#include <gtest/gtest.h>

#include <pubsub_itc_fw/ConnectionID.hpp>

#include "EngineReportPosition.hpp"
#include "ReportsFromEngines.hpp"

namespace sequencer::tests {

namespace {

constexpr bool high_availability_on = true;
constexpr bool high_availability_off = false;
const pubsub_itc_fw::ConnectionID first{11};
const pubsub_itc_fw::ConnectionID second{12};
const pubsub_itc_fw::ConnectionID other_engines{13};

void expect_position(const EngineReportPosition& position, int epoch, int number) {
    EXPECT_EQ(position.epoch, epoch);
    EXPECT_EQ(position.number, number);
}

} // namespaces

TEST(ReportsFromEnginesTest, TheAnswerIsTheLastReportThatArrived) {
    ReportsFromEngines reports(high_availability_on);
    expect_position(reports.engine_asks(1, first, std::nullopt), 0, 0);
    reports.received(EngineReportPosition{7, 1});
    reports.received(EngineReportPosition{7, 2});
    reports.received(std::nullopt);
    expect_position(reports.engine_asks(1, second, EngineReportPosition{7, 1}), 7, 2);
}

TEST(ReportsFromEnginesTest, OnceAnEngineAsksOnANewConnectionNothingIsTakenFromItsEarlierOne) {
    ReportsFromEngines reports(high_availability_on);
    EXPECT_FALSE(reports.taken_from(first)) << "no engine has asked on it";
    static_cast<void>(reports.engine_asks(1, first, std::nullopt));
    static_cast<void>(reports.engine_asks(2, other_engines, std::nullopt));
    EXPECT_TRUE(reports.taken_from(first));
    static_cast<void>(reports.engine_asks(1, second, std::nullopt));
    EXPECT_FALSE(reports.taken_from(first));
    EXPECT_TRUE(reports.taken_from(second));
    EXPECT_TRUE(reports.taken_from(other_engines)) << "the other engine's connection is not touched";
}

TEST(ReportsFromEnginesTest, ASequencerStartedAgainAnswersFromItsWal) {
    ReportsFromEngines reports(high_availability_on);
    expect_position(reports.engine_asks(1, first, EngineReportPosition{7, 40}), 7, 40);
}

TEST(ReportsFromEnginesTest, AFollowerThatMissedReportsTheLeaderPutInTheWalIsNotSentThoseAgain) {
    ReportsFromEngines reports(high_availability_on);
    reports.received(EngineReportPosition{7, 10});
    expect_position(reports.engine_asks(1, first, EngineReportPosition{7, 40}), 7, 40);
}

TEST(ReportsFromEnginesTest, ALateReportOfAnEarlierLeadershipChangesNothing) {
    ReportsFromEngines reports(high_availability_on);
    reports.received(EngineReportPosition{8, 3});
    reports.received(EngineReportPosition{7, 900});
    expect_position(reports.engine_asks(1, first, std::nullopt), 8, 3);
}

// An engine started again with high availability off numbers from 1 under the same epoch, so its own low numbers count, and
// not the higher ones of the process before it, which are in the WAL.
TEST(ReportsFromEnginesTest, WithHighAvailabilityOffTheNumbersOfTheProcessBeforeAreForgotten) {
    ReportsFromEngines reports(high_availability_off);
    reports.received(EngineReportPosition{0, 500});
    reports.received(EngineReportPosition{0, 1});
    reports.received(EngineReportPosition{0, 2});
    expect_position(reports.engine_asks(1, first, EngineReportPosition{0, 500}), 0, 2);
}

} // namespaces

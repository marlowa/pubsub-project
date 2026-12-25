// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <system_error>

#include <gtest/gtest.h>

#include "SessionNumbers.hpp"

namespace drop_copy_gateway {

namespace {

class SessionNumbersTest : public ::testing::Test {
  protected:
    void SetUp() override {
        path_ = std::string(::testing::TempDir()) + "session_numbers_test." + ::testing::UnitTest::GetInstance()->current_test_info()->name();
        std::error_code not_there; // the file need not exist
        std::filesystem::remove(path_, not_there);
    }
    void TearDown() override {
        std::error_code not_there; // the file need not exist
        std::filesystem::remove(path_, not_there);
    }
    void write_file(const std::string& text) const {
        std::ofstream file(path_);
        file << text;
    }
    std::string path_;
};

} // namespaces

// The first start of the day creates the file, and numbering starts at 1 in both directions.
TEST_F(SessionNumbersTest, AFileCreatedAtTheStartOfTheDayStartsAtOne) {
    SessionNumbers numbers;
    const auto [opened, error] = numbers.open(path_, SessionNumbers::WhenMissing::Create);
    ASSERT_TRUE(opened) << error;
    EXPECT_EQ(numbers.next_outbound(), 1);
    EXPECT_EQ(numbers.expected_inbound(), 1);
    EXPECT_EQ(numbers.position(), 0);
    EXPECT_EQ(numbers.last_report_record(), 0);
}

// A file missing after the day has started has been lost, and is refused rather than started again at 1.
TEST_F(SessionNumbersTest, AMissingFileIsRefusedOnceTheDayHasStarted) {
    SessionNumbers numbers;
    const auto [opened, error] = numbers.open(path_, SessionNumbers::WhenMissing::Refuse);
    EXPECT_FALSE(opened);
    EXPECT_NE(error.find("missing"), std::string::npos) << error;
}

// What is written is what a service started again reads back: the next numbers, the position, and which record each
// outbound number carried.
TEST_F(SessionNumbersTest, AServiceStartedAgainCarriesOnWhereItWas) {
    {
        SessionNumbers numbers;
        ASSERT_TRUE(std::get<0>(numbers.open(path_, SessionNumbers::WhenMissing::Create)));
        ASSERT_TRUE(numbers.note_sent(0));  // the Logon, on 1
        ASSERT_TRUE(numbers.note_sent(17)); // a report from record 17, on 2
        ASSERT_TRUE(numbers.note_sent(0));  // a heartbeat, on 3
        ASSERT_TRUE(numbers.note_sent(23)); // a report from record 23, on 4
        ASSERT_TRUE(numbers.note_expected_inbound(6));
        ASSERT_TRUE(numbers.note_position(40));
    }
    SessionNumbers again;
    const auto [opened, error] = again.open(path_, SessionNumbers::WhenMissing::Refuse);
    ASSERT_TRUE(opened) << error;
    EXPECT_EQ(again.next_outbound(), 5);
    EXPECT_EQ(again.expected_inbound(), 6);
    EXPECT_EQ(again.position(), 40);
    EXPECT_EQ(again.last_report_record(), 23);
    EXPECT_EQ(again.record_of_outbound(1), 0);
    EXPECT_EQ(again.record_of_outbound(2), 17);
    EXPECT_EQ(again.record_of_outbound(3), 0);
    EXPECT_EQ(again.record_of_outbound(4), 23);
    EXPECT_EQ(again.record_of_outbound(5), 0);
}

// A position no further than the one written down already writes nothing, so a page of records the session had looked
// at before costs no line.
TEST_F(SessionNumbersTest, APositionAlreadyReachedIsNotWrittenAgain) {
    SessionNumbers numbers;
    ASSERT_TRUE(std::get<0>(numbers.open(path_, SessionNumbers::WhenMissing::Create)));
    ASSERT_TRUE(numbers.note_position(10));
    ASSERT_TRUE(numbers.note_position(10));
    ASSERT_TRUE(numbers.note_position(9));
    std::ifstream file(path_);
    const std::string text((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
    EXPECT_EQ(text, "P 10\n");
}

// A reset at the client's request starts both directions at 1 again, and forgets which records the old numbers
// carried, but not how far through the topic the session has looked: the reports already sent are not sent again.
TEST_F(SessionNumbersTest, AResetStartsBothDirectionsAgainButKeepsThePosition) {
    {
        SessionNumbers numbers;
        ASSERT_TRUE(std::get<0>(numbers.open(path_, SessionNumbers::WhenMissing::Create)));
        ASSERT_TRUE(numbers.note_sent(5));
        ASSERT_TRUE(numbers.note_expected_inbound(3));
        ASSERT_TRUE(numbers.note_reset());
        EXPECT_EQ(numbers.next_outbound(), 1);
        EXPECT_EQ(numbers.expected_inbound(), 1);
        EXPECT_EQ(numbers.record_of_outbound(1), 0);
        EXPECT_EQ(numbers.last_report_record(), 5);
    }
    SessionNumbers again;
    ASSERT_TRUE(std::get<0>(again.open(path_, SessionNumbers::WhenMissing::Refuse)));
    EXPECT_EQ(again.next_outbound(), 1);
    EXPECT_EQ(again.expected_inbound(), 1);
    EXPECT_EQ(again.position(), 5);
    EXPECT_EQ(again.last_report_record(), 5);
}

// A line that cannot be read is refused, with the line named, rather than guessed at.
TEST_F(SessionNumbersTest, ADamagedLineIsRefusedAndNamed) {
    write_file("O 1 0\nO 2 x\n");
    SessionNumbers numbers;
    const auto [opened, error] = numbers.open(path_, SessionNumbers::WhenMissing::Refuse);
    EXPECT_FALSE(opened);
    EXPECT_NE(error.find("line 2"), std::string::npos) << error;
}

// Outbound numbers out of order mean lines have been lost or mixed, and are refused too.
TEST_F(SessionNumbersTest, OutboundNumbersOutOfOrderAreRefused) {
    write_file("O 1 0\nO 3 0\n");
    SessionNumbers numbers;
    EXPECT_FALSE(std::get<0>(numbers.open(path_, SessionNumbers::WhenMissing::Refuse)));
}

// A line cut short by the machine failing mid-write is refused like any other damaged line.
TEST_F(SessionNumbersTest, ALineCutShortIsRefused) {
    write_file("O 1 0\nO 2");
    SessionNumbers numbers;
    EXPECT_FALSE(std::get<0>(numbers.open(path_, SessionNumbers::WhenMissing::Refuse)));
}

} // namespaces

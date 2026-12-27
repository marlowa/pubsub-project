// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

/**
 * @file ReplicatedWalCommandTest.cpp
 * @brief Tests of the replicated WAL's check of whether it already holds a command
 *        (docs/availability/one_check_against_sequencing_twice.md, section 3.2), with one instance running alone.
 */

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include <unistd.h>

#include <gtest/gtest.h>

#include <pubsub_itc_fw/ConnectionID.hpp>
#include <pubsub_itc_fw/FwLogLevel.hpp>
#include <pubsub_itc_fw/LeaseLinksInterface.hpp>
#include <pubsub_itc_fw/LoggedCommandIdentifiers.hpp>
#include <pubsub_itc_fw/QuillLogger.hpp>
#include <pubsub_itc_fw/RecentAnswers.hpp>
#include <pubsub_itc_fw/ReplicatedWal.hpp>
#include <pubsub_itc_fw/WalCursor.hpp>
#include <pubsub_itc_fw/WalEntryContents.hpp>
#include <pubsub_itc_fw/WalPosition.hpp>
#include <pubsub_itc_fw/tests_common/LockedMemoryForTests.hpp>
#include <pubsub_itc_fw/tests_common/ScratchDirectory.hpp>
#include <pubsub_itc_fw/tests_common/ThreadSanitizerBuild.hpp>

#include <lease_messages.hpp>
#include <replication_messages.hpp>

#include "TestCommandIdentity.hpp"

namespace pubsub_itc_fw::tests {

namespace {

using Clock = std::chrono::steady_clock;

constexpr size_t small_segments = 4096;
constexpr int64_t the_whole_wal = std::numeric_limits<int64_t>::min();

// The number of the record find_command() names, or nothing.
std::optional<int64_t> record_of(const std::optional<CommandInWal>& found) {
    return found.has_value() ? std::optional<int64_t>{found->record_id} : std::nullopt;
}

// The number of the record a cursor finds at @p position.
int64_t record_at(const std::string& directory, WalPosition position) {
    WalCursor cursor;
    cursor.open(directory, position, WalCursor::ReadAhead::pages_read_only);
    int64_t record_id = 0;
    const uint8_t* payload = nullptr;
    size_t size = 0;
    return cursor.read_next(record_id, payload, size) ? record_id : 0;
}

// Running alone, the instance sends its peer nothing and asks no voter anything.
struct NoPeer : public ReplicationLinksInterface {
    [[nodiscard]] bool peer_connected() const override {
        return false;
    }
    void send_record_to_peer(const ReplicatedRecord& /*record*/) override {}
    void send_ack_to_peer(const ConnectionID& /*on*/, const WalAck& /*ack*/) override {}
    void send_position_request_to_peer(const LogPositionRequest& /*request*/) override {}
    void send_position_reply_to_peer(const LogPositionReply& /*reply*/) override {}
};

struct NoVoters : public LeaseLinksInterface {
    void send_request_to_peer(const LeaseRequest& /*request*/) override {}
    void send_request_to_third_voter(const LeaseRequest& /*request*/) override {}
    void send_grant(const ConnectionID& /*connection_id*/, const LeaseGrant& /*grant*/) override {}
    void send_refusal(const ConnectionID& /*connection_id*/, const LeaseRefusal& /*refusal*/) override {}
};

struct CheckEvents : public ReplicatedWalEventsInterface {
    int checking_reports{0};
    void role_changed(ReplicaRole /*from*/, ReplicaRole /*to*/, int32_t /*epoch*/) override {}
    void committed_through(int64_t /*seq_no*/) override {}
    void written_as_follower(int64_t /*seq_no*/, const WalEntryContents& /*entry*/) override {}
    void discarded_after(int64_t /*seq_no*/) override {}
    void granted_lease_to_peer(Clock::time_point /*at*/) override {}
    void read_at_open(int64_t /*seq_no*/, const WalEntryContents& /*entry*/) override {}
    void checking_for_commands_already_held(int64_t /*last_seq_no*/) override {
        ++checking_reports;
    }
    int not_held_reports{0};
    int not_held_error{0};
    void identifiers_not_held_in_memory(int error, size_t /*bytes*/) override {
        ++not_held_reports;
        not_held_error = error;
    }
};

class ReplicatedWalCommandTest : public ::testing::Test {
  protected:
    void SetUp() override {
        dir_ = tests_common::make_scratch_directory("replicated_wal_command_test");
    }

    void TearDown() override {
        wal_.reset();
        std::filesystem::remove_all(dir_);
    }

    // Opens an instance running alone, which leads at once, keeping a record of commands with room for
    // @p capacity, its numbers made by @p number_of.
    void open(size_t capacity = 1000, LoggedCommandIdentifiers::NumberFunction number_of = &LoggedCommandIdentifiers::identifier, bool hold_in_memory = false) {
        ReplicatedWalConfiguration configuration;
        configuration.owner_name = "TestReplica";
        configuration.wal_directory = dir_;
        configuration.wal_segment_size = small_segments;
        configuration.ha_enabled = false;
        configuration.instance_id = 1;
        configuration.command_identity = &identity_;
        configuration.identifiers_reserved = capacity;
        configuration.command_number = number_of;
        configuration.hold_identifiers_in_memory = hold_in_memory;
        wal_ = std::make_unique<ReplicatedWal>(configuration, logger_, peer_, voters_, events_);
        static_cast<void>(wal_->open(now_));
        ASSERT_EQ(wal_->role(), ReplicaRole::leader);
    }

    // Builds the record of commands from the WAL as it stands, and waits until it is taken over.
    void build_record() {
        wal_->start_building_record_of_commands();
        const auto deadline = Clock::now() + std::chrono::seconds{10};
        while (wal_->record_of_commands() == nullptr) {
            ASSERT_LT(Clock::now(), deadline) << "the record of commands was not built";
            std::this_thread::sleep_for(std::chrono::milliseconds{1});
            wal_->take_record_of_commands_if_built();
        }
    }

    void write(const std::string& identity, int16_t pdu_id = test_command_pdu_id) {
        const std::vector<uint8_t> bytes = test_command_bytes(identity);
        static_cast<void>(wal_->append(pdu_id, bytes.data(), bytes.size(), ++wall_time_ns_, now_));
    }

    std::string dir_;
    std::vector<std::string> log_;
    QuillLogger logger_{FwLogLevel::Info, [this](const std::string& line) { log_.push_back(line); }};
    NoPeer peer_;
    NoVoters voters_;
    CheckEvents events_;
    TestCommandIdentity identity_;
    Clock::time_point now_{};
    int64_t wall_time_ns_{0};
    std::unique_ptr<ReplicatedWal> wal_;
};

} // namespaces

TEST_F(ReplicatedWalCommandTest, ARecordToBeHeldInMemoryIsLockedAndTheOwnerIsToldNothing) {
    if (pubsub_itc_fw::tests_common::built_with_thread_sanitizer) {
        GTEST_SKIP() << pubsub_itc_fw::tests_common::thread_sanitizer_ignores_memory_locking;
    }
    const size_t before = tests_common::locked_kilobytes();
    open(100'000, &LoggedCommandIdentifiers::identifier, true);
    build_record();
    EXPECT_EQ(events_.not_held_reports, 0);
    EXPECT_GE(tests_common::locked_kilobytes() - before, LoggedCommandIdentifiers::table_bytes_for(100'000) / 1024);
    logger_.flush();
    EXPECT_TRUE(std::any_of(log_.begin(), log_.end(), [](const std::string& line) { return line.find("is locked into memory") != std::string::npos; }));
    wal_.reset();
    EXPECT_EQ(tests_common::locked_kilobytes(), before) << "closing the WAL must unlock the record's table";
}

TEST_F(ReplicatedWalCommandTest, ARecordThatCannotBeLockedIsLoggedAtCriticalAndTheOwnerIsToldOnce) {
    if (pubsub_itc_fw::tests_common::built_with_thread_sanitizer) {
        GTEST_SKIP() << pubsub_itc_fw::tests_common::thread_sanitizer_ignores_memory_locking;
    }
    if (::geteuid() == 0) {
        GTEST_SKIP() << "root may lock memory whatever its limit, so a lowered limit cannot make locking fail";
    }
    const tests_common::LockedMemoryLimitLowered limit(64 * 1024);
    open(100'000, &LoggedCommandIdentifiers::identifier, true);
    build_record();
    EXPECT_EQ(events_.not_held_reports, 1);
    EXPECT_EQ(events_.not_held_error, ENOMEM);
    logger_.flush();
    EXPECT_TRUE(
        std::any_of(log_.begin(), log_.end(), [](const std::string& line) { return line.find("could not be locked into memory") != std::string::npos; }));
    // The record still works, unlocked: a command written is still proved.
    write("MEMBER/order-1");
    EXPECT_TRUE(wal_->holds_command("MEMBER/order-1", the_whole_wal));
    wal_->on_lease_tick(now_);
    EXPECT_EQ(events_.not_held_reports, 1) << "told once, not on every tick";
}

TEST_F(ReplicatedWalCommandTest, ARecordNotToBeHeldInMemoryIsNotLocked) {
    const size_t before = tests_common::locked_kilobytes();
    open(100'000);
    build_record();
    EXPECT_EQ(tests_common::locked_kilobytes(), before);
    EXPECT_EQ(events_.not_held_reports, 0);
}

TEST_F(ReplicatedWalCommandTest, ALeaseTickTakesOverARecordOnceItIsBuilt) {
    open();
    wal_->start_building_record_of_commands();
    const auto deadline = Clock::now() + std::chrono::seconds{10};
    while (wal_->record_of_commands() == nullptr) {
        ASSERT_LT(Clock::now(), deadline) << "a lease tick never took the record over";
        std::this_thread::sleep_for(std::chrono::milliseconds{1});
        wal_->on_lease_tick(now_);
    }
}

TEST_F(ReplicatedWalCommandTest, ACommandWrittenIsProvedByReadingItsOneRecordAndOneNeverWrittenIsNotHeld) {
    open();
    build_record();
    write("MEMBER/order-1");
    write("MEMBER/order-2");
    EXPECT_TRUE(wal_->holds_command("MEMBER/order-1", the_whole_wal));
    EXPECT_FALSE(wal_->holds_command("MEMBER/order-3", the_whole_wal));
    EXPECT_EQ(wal_->command_check_counts().proved_by_reading, 1);
    EXPECT_EQ(wal_->command_check_counts().not_held_by_number, 1);
    EXPECT_EQ(wal_->command_check_counts().searched, 0);
    EXPECT_FALSE(wal_->command_search_in_use());
}

// Every command, in every segment, including one written at the start of a new segment because it did not fit
// in the rest of the last, is found at the position the WAL noted as it wrote it.
TEST_F(ReplicatedWalCommandTest, EveryCommandWrittenAcrossManySegmentsIsProvedByReadingWithoutASearch) {
    open();
    build_record();
    for (int number = 1; number <= 400; ++number) {
        write("MEMBER/order-" + std::to_string(number));
    }
    ASSERT_GT(wal_->wal().segments_on_disk().size(), 3U) << "the WAL should span several segments for this to test anything";
    for (int number = 1; number <= 400; ++number) {
        ASSERT_TRUE(wal_->holds_command("MEMBER/order-" + std::to_string(number), the_whole_wal)) << number;
    }
    EXPECT_EQ(wal_->command_check_counts().proved_by_reading, 400);
    EXPECT_EQ(wal_->command_check_counts().searched, 0);
}

// The commands already in the WAL when it is opened are read into the record by the building thread, with
// their positions.
TEST_F(ReplicatedWalCommandTest, CommandsInTheWalWhenItIsOpenedAreProvedByReading) {
    open();
    for (int number = 1; number <= 100; ++number) {
        write("MEMBER/order-" + std::to_string(number));
    }
    wal_.reset();
    open();
    build_record();
    for (int number = 1; number <= 100; ++number) {
        ASSERT_TRUE(wal_->holds_command("MEMBER/order-" + std::to_string(number), the_whole_wal)) << number;
    }
    EXPECT_EQ(wal_->command_check_counts().proved_by_reading, 100);
    EXPECT_EQ(wal_->command_check_counts().searched, 0);
}

// Two commands with the same number: the record keeps the first one's position, so a check of the second reads
// the first, finds a different command, and searches the WAL, which finds it.
TEST_F(ReplicatedWalCommandTest, OfTwoCommandsWithTheSameNumberBothAreFound) {
    open(1000, [](std::string_view /*identity*/) -> uint64_t { return 7; });
    build_record();
    write("MEMBER/first");
    write("MEMBER/second");
    EXPECT_TRUE(wal_->holds_command("MEMBER/first", the_whole_wal));
    EXPECT_TRUE(wal_->holds_command("MEMBER/second", the_whole_wal));
    EXPECT_FALSE(wal_->holds_command("MEMBER/third", the_whole_wal)) << "a third with the same number was never written";
    EXPECT_EQ(wal_->command_check_counts().proved_by_reading, 1);
    EXPECT_EQ(wal_->command_check_counts().other_command_at_position, 2);
    EXPECT_EQ(wal_->command_check_counts().searched, 2);
    const std::optional<CommandInWal> first = wal_->find_command("MEMBER/first", the_whole_wal);
    const std::optional<CommandInWal> second = wal_->find_command("MEMBER/second", the_whole_wal);
    EXPECT_EQ(record_of(first), std::optional<int64_t>{1}) << "proved by reading its record";
    EXPECT_TRUE(first.has_value() && first->position.has_value()) << "proved by reading the record at its position, so the position is known";
    EXPECT_EQ(record_of(second), std::optional<int64_t>{2}) << "found by the search";
    EXPECT_TRUE(second.has_value() && !second->position.has_value()) << "found by the search, which does not keep positions";
}

TEST_F(ReplicatedWalCommandTest, TheRecordHoldingACommandIsNamed) {
    open();
    build_record();
    write("MEMBER/order-1");
    write("MEMBER/order-2");
    write("MEMBER/order-3");
    const std::optional<CommandInWal> second = wal_->find_command("MEMBER/order-2", the_whole_wal);
    EXPECT_EQ(record_of(second), std::optional<int64_t>{2});
    EXPECT_EQ(record_of(wal_->find_command("MEMBER/order-3", the_whole_wal)), std::optional<int64_t>{3});
    EXPECT_EQ(record_of(wal_->find_command("MEMBER/order-4", the_whole_wal)), std::nullopt);
    EXPECT_EQ(wal_->command_check_counts().searched, 0);
    if (!second.has_value() || !second->position.has_value()) {
        FAIL() << "the command found holds no position";
    }
    EXPECT_EQ(record_at(dir_, *second->position), 2) << "the position given is where the command's record starts";
}

// docs/availability/the_record_of_commands_never_stops_trading.md, section 7: a full record never falls back on searching
// the WAL, which would hold up the thread that sequences orders; it says it cannot settle the command, and the leader
// refuses it.
TEST_F(ReplicatedWalCommandTest, AFullRecordNeverSearchesAndSaysItCannotSettleACommandItDoesNotHold) {
    open(1);
    build_record();
    write("MEMBER/order-1");
    write("MEMBER/order-2");
    ASSERT_TRUE(wal_->record_of_commands()->full());
    const CommandLookup held = wal_->look_up_command("MEMBER/order-1", the_whole_wal);
    EXPECT_EQ(record_of(held.found), std::optional<int64_t>{1});
    EXPECT_FALSE(held.record_full);
    const CommandLookup after_it_filled = wal_->look_up_command("MEMBER/order-2", the_whole_wal);
    EXPECT_FALSE(after_it_filled.found.has_value()) << "written after the record filled, and not searched for";
    EXPECT_TRUE(after_it_filled.record_full);
    EXPECT_TRUE(wal_->look_up_command("MEMBER/order-3", the_whole_wal).record_full);
    EXPECT_EQ(wal_->command_check_counts().searched, 0);
    EXPECT_EQ(wal_->command_check_counts().not_settled_record_full, 2);
}

TEST_F(ReplicatedWalCommandTest, BeforeTheRecordIsBuiltTheWalIsSearched) {
    open();
    write("MEMBER/order-1");
    EXPECT_TRUE(wal_->holds_command("MEMBER/order-1", the_whole_wal));
    EXPECT_FALSE(wal_->holds_command("MEMBER/order-2", the_whole_wal));
    EXPECT_EQ(wal_->command_check_counts().searched, 2);
    EXPECT_TRUE(wal_->command_search_in_use());
    EXPECT_GT(wal_->discard_command_search(), 0);
    EXPECT_FALSE(wal_->command_search_in_use());
}

// A command written while the record is being built is noted and added when the record is taken over.
TEST_F(ReplicatedWalCommandTest, ACommandWrittenWhileTheRecordIsBuiltIsAddedWhenItIsTakenOver) {
    open();
    wal_->start_building_record_of_commands();
    write("MEMBER/order-1");
    const auto deadline = Clock::now() + std::chrono::seconds{10};
    while (wal_->record_of_commands() == nullptr) {
        ASSERT_LT(Clock::now(), deadline);
        std::this_thread::sleep_for(std::chrono::milliseconds{1});
        wal_->take_record_of_commands_if_built();
    }
    EXPECT_TRUE(wal_->holds_command("MEMBER/order-1", the_whole_wal));
    EXPECT_EQ(wal_->command_check_counts().proved_by_reading, 1);
}

TEST_F(ReplicatedWalCommandTest, ARecordThatIsNotACommandIsNotHeld) {
    open();
    build_record();
    write("MEMBER/order-1", test_other_pdu_id);
    EXPECT_FALSE(wal_->holds_command("MEMBER/order-1", the_whole_wal));
}

// The leader says once in each leadership that it is checking for commands already held, and not for a
// command the record rules out.
TEST_F(ReplicatedWalCommandTest, CheckingForCommandsAlreadyHeldIsReportedOnceAndOnlyForAPossibleMatch) {
    open();
    build_record();
    write("MEMBER/order-1");
    EXPECT_FALSE(wal_->holds_command("MEMBER/never", the_whole_wal));
    EXPECT_EQ(events_.checking_reports, 0);
    EXPECT_TRUE(wal_->holds_command("MEMBER/order-1", the_whole_wal));
    EXPECT_TRUE(wal_->holds_command("MEMBER/order-1", the_whole_wal));
    EXPECT_EQ(events_.checking_reports, 1);
}

TEST_F(ReplicatedWalCommandTest, WithoutACommandIdentityNothingIsHeld) {
    ReplicatedWalConfiguration configuration;
    configuration.owner_name = "TestReplica";
    configuration.wal_directory = dir_;
    configuration.wal_segment_size = small_segments;
    configuration.ha_enabled = false;
    configuration.instance_id = 1;
    wal_ = std::make_unique<ReplicatedWal>(configuration, logger_, peer_, voters_, events_);
    static_cast<void>(wal_->open(now_));
    write("MEMBER/order-1");
    EXPECT_FALSE(wal_->holds_command("MEMBER/order-1", the_whole_wal));
}

} // namespaces

namespace pubsub_itc_fw::tests {

// The WAL notes where the first answer to each command is as it writes it, so that the answer to a command sent again is
// read from that one place (BUG-0260).
TEST_F(ReplicatedWalCommandTest, TheFirstAnswerToACommandIsFoundWhereTheWalWroteIt) {
    open();
    const std::vector<uint8_t> command = test_command_bytes("MEMBER/order-1");
    const int64_t command_seq_no = wal_->append(test_command_pdu_id, command.data(), command.size(), ++wall_time_ns_, now_);
    write("MEMBER/order-2");
    EXPECT_EQ(wal_->first_answer_to(command_seq_no).kind, RecentAnswers::Kind::none_yet);

    const std::vector<uint8_t> answer = test_answer_bytes(command_seq_no);
    const int64_t answer_seq_no = wal_->append(test_answer_pdu_id, answer.data(), answer.size(), ++wall_time_ns_, now_);
    const std::vector<uint8_t> second_answer = test_answer_bytes(command_seq_no);
    static_cast<void>(wal_->append(test_answer_pdu_id, second_answer.data(), second_answer.size(), ++wall_time_ns_, now_));

    const RecentAnswers::Lookup found = wal_->first_answer_to(command_seq_no);
    ASSERT_EQ(found.kind, RecentAnswers::Kind::found);
    EXPECT_EQ(found.answer_seq_no, answer_seq_no) << "the first answer";
    WalCursor cursor;
    cursor.open(dir_, found.position, WalCursor::ReadAhead::pages_read_only);
    int64_t record_id = 0;
    const uint8_t* payload = nullptr;
    size_t size = 0;
    ASSERT_TRUE(cursor.read_next(record_id, payload, size));
    EXPECT_EQ(record_id, answer_seq_no) << "the position noted is where the answer starts";
}

// Commands already in the WAL when it is opened were written before the WAL began noting answers, so only a search can
// find theirs.
TEST_F(ReplicatedWalCommandTest, TheAnswerToACommandWrittenBeforeTheWalWasOpenedIsNotKnown) {
    open();
    const std::vector<uint8_t> command = test_command_bytes("MEMBER/order-1");
    const int64_t command_seq_no = wal_->append(test_command_pdu_id, command.data(), command.size(), ++wall_time_ns_, now_);
    wal_.reset();
    open();
    EXPECT_EQ(wal_->first_answer_to(command_seq_no).kind, RecentAnswers::Kind::not_known);
}

} // namespaces

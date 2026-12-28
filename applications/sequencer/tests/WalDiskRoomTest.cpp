// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <gtest/gtest.h>

#include "WalDiskRoom.hpp"

namespace sequencer::tests {

namespace {

using Room = WalDiskRoom::Room;

} // un-named namespace

TEST(WalDiskRoomTest, NothingIsJudgedUntilEnoughCommandsAreRecorded) {
    WalDiskRoom::DayFigures figures;
    figures.free_bytes = 0;
    figures.wal_bytes = 1'000'000'000;
    figures.commands_recorded = WalDiskRoom::commands_before_judging - 1;
    figures.command_capacity = 1'000'000;
    EXPECT_EQ(WalDiskRoom::judge(figures).room, Room::not_judged) << "a disk with no free space at all is not judged on so few commands";
}

TEST(WalDiskRoomTest, TheRestOfTheDayIsCostedAtWhatEachCommandHasCostSoFar) {
    // 20,000 commands have written 20 MB, so 1,000 bytes each; 80,000 more can be taken, so 80 MB more.
    WalDiskRoom::DayFigures figures;
    figures.free_bytes = 80'000'000;
    figures.wal_bytes = 20'000'000;
    figures.commands_recorded = 20'000;
    figures.command_capacity = 100'000;
    const WalDiskRoom::Judgement judgement = WalDiskRoom::judge(figures);
    EXPECT_EQ(judgement.bytes_for_each_command, 1000);
    EXPECT_EQ(judgement.bytes_needed, 80'000'000);
    EXPECT_EQ(judgement.room, Room::enough) << "exactly the room needed is enough";
}

TEST(WalDiskRoomTest, LessFreeSpaceThanTheRestOfTheDayNeedsIsShort) {
    WalDiskRoom::DayFigures figures;
    figures.free_bytes = 79'999'999;
    figures.wal_bytes = 20'000'000;
    figures.commands_recorded = 20'000;
    figures.command_capacity = 100'000;
    EXPECT_EQ(WalDiskRoom::judge(figures).room, Room::short_of_room);
}

TEST(WalDiskRoomTest, AFullRecordOfCommandsNeedsNoMoreRoom) {
    WalDiskRoom::DayFigures figures;
    figures.free_bytes = 0;
    figures.wal_bytes = 20'000'000;
    figures.commands_recorded = 100'000;
    figures.command_capacity = 100'000;
    const WalDiskRoom::Judgement judgement = WalDiskRoom::judge(figures);
    EXPECT_EQ(judgement.bytes_needed, 0);
    EXPECT_EQ(judgement.room, Room::enough);
}

TEST(WalDiskRoomTest, AtStartUpTheWholeConfiguredDayIsCostedAtTheConfiguredFigure) {
    // 100,000 commands at 800 bytes each is 80 MB for the day.
    WalDiskRoom::StartUpFigures figures;
    figures.free_bytes = 80'000'000;
    figures.wal_bytes = 0;
    figures.command_capacity = 100'000;
    figures.bytes_for_each_command = 800;
    const WalDiskRoom::Judgement enough = WalDiskRoom::judge_at_start_up(figures);
    EXPECT_EQ(enough.bytes_needed, 80'000'000);
    EXPECT_EQ(enough.room, Room::enough);
    figures.free_bytes = 79'999'999;
    EXPECT_EQ(WalDiskRoom::judge_at_start_up(figures).room, Room::short_of_room);
}

TEST(WalDiskRoomTest, AtStartUpWhatTheWalAlreadyHoldsCountsTowardTheDay) {
    // Started again part way through the day with 30 MB of it already in the WAL: 50 MB more is needed.
    WalDiskRoom::StartUpFigures figures;
    figures.free_bytes = 50'000'000;
    figures.wal_bytes = 30'000'000;
    figures.command_capacity = 100'000;
    figures.bytes_for_each_command = 800;
    const WalDiskRoom::Judgement judgement = WalDiskRoom::judge_at_start_up(figures);
    EXPECT_EQ(judgement.bytes_needed, 50'000'000);
    EXPECT_EQ(judgement.room, Room::enough);
    figures.free_bytes = 0;
    figures.wal_bytes = 90'000'000;
    EXPECT_EQ(WalDiskRoom::judge_at_start_up(figures).bytes_needed, 0) << "a WAL past the figure needs no more";
}

TEST(WalDiskRoomTest, OnlyAChangeOfAnswerIsReported) {
    WalDiskRoom room;
    EXPECT_FALSE(room.changed_to(Room::not_judged));
    EXPECT_FALSE(room.changed_to(Room::enough)) << "a disk with room enough from the start is not worth a log line";
    EXPECT_FALSE(room.changed_to(Room::enough));
    EXPECT_TRUE(room.changed_to(Room::short_of_room));
    EXPECT_FALSE(room.changed_to(Room::short_of_room)) << "said once, not on every check";
    EXPECT_TRUE(room.changed_to(Room::enough));
}

TEST(WalDiskRoomTest, ADiskShortFromTheFirstJudgementIsReported) {
    WalDiskRoom room;
    EXPECT_TRUE(room.changed_to(Room::short_of_room));
}

} // namespaces

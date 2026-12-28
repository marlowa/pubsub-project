// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <gtest/gtest.h>

#include "WalDiskRoom.hpp"

namespace sequencer::tests {

namespace {

using Room = WalDiskRoom::Room;

} // un-named namespace

TEST(WalDiskRoomTest, NothingIsJudgedUntilEnoughCommandsAreRecorded) {
    const WalDiskRoom::Judgement judgement = WalDiskRoom::judge(0, 1'000'000'000, WalDiskRoom::commands_before_judging - 1, 1'000'000);
    EXPECT_EQ(judgement.room, Room::not_judged) << "a disk with no free space at all is not judged on so few commands";
}

TEST(WalDiskRoomTest, TheRestOfTheDayIsCostedAtWhatEachCommandHasCostSoFar) {
    // 20,000 commands have written 20 MB, so 1,000 bytes each; 80,000 more can be taken, so 80 MB more.
    const WalDiskRoom::Judgement judgement = WalDiskRoom::judge(80'000'000, 20'000'000, 20'000, 100'000);
    EXPECT_EQ(judgement.bytes_for_each_command, 1000);
    EXPECT_EQ(judgement.bytes_needed, 80'000'000);
    EXPECT_EQ(judgement.room, Room::enough) << "exactly the room needed is enough";
}

TEST(WalDiskRoomTest, LessFreeSpaceThanTheRestOfTheDayNeedsIsShort) {
    const WalDiskRoom::Judgement judgement = WalDiskRoom::judge(79'999'999, 20'000'000, 20'000, 100'000);
    EXPECT_EQ(judgement.room, Room::short_of_room);
}

TEST(WalDiskRoomTest, AFullRecordOfCommandsNeedsNoMoreRoom) {
    const WalDiskRoom::Judgement judgement = WalDiskRoom::judge(0, 20'000'000, 100'000, 100'000);
    EXPECT_EQ(judgement.bytes_needed, 0);
    EXPECT_EQ(judgement.room, Room::enough);
}

TEST(WalDiskRoomTest, AtStartUpTheWholeConfiguredDayIsCostedAtTheConfiguredFigure) {
    // 100,000 commands at 800 bytes each is 80 MB for the day.
    const WalDiskRoom::Judgement enough = WalDiskRoom::judge_at_start_up(80'000'000, 0, 100'000, 800);
    EXPECT_EQ(enough.bytes_needed, 80'000'000);
    EXPECT_EQ(enough.room, Room::enough);
    EXPECT_EQ(WalDiskRoom::judge_at_start_up(79'999'999, 0, 100'000, 800).room, Room::short_of_room);
}

TEST(WalDiskRoomTest, AtStartUpWhatTheWalAlreadyHoldsCountsTowardTheDay) {
    // Started again part way through the day with 30 MB of it already in the WAL: 50 MB more is needed.
    const WalDiskRoom::Judgement judgement = WalDiskRoom::judge_at_start_up(50'000'000, 30'000'000, 100'000, 800);
    EXPECT_EQ(judgement.bytes_needed, 50'000'000);
    EXPECT_EQ(judgement.room, Room::enough);
    EXPECT_EQ(WalDiskRoom::judge_at_start_up(0, 90'000'000, 100'000, 800).bytes_needed, 0) << "a WAL past the figure needs no more";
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

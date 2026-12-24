// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <gtest/gtest.h>

#include <fix_codec/fix_dictionary.hpp>

#include <FixMessage.hpp>
#include <InboundSequence.hpp>

namespace fix_session {

// A message numbered as expected is in sequence.
TEST(InboundSequenceTest, TheNumberExpectedIsInSequence) {
    ParsedFixMessage message;
    message.set(Tag::MsgSeqNum, "5");
    EXPECT_EQ(classify_inbound_sequence(5, message), InboundSequence::InSequence);
}

// A number above the one expected means the far side skipped numbers.
TEST(InboundSequenceTest, ANumberAboveTheOneExpectedIsAGap) {
    ParsedFixMessage message;
    message.set(Tag::MsgSeqNum, "9");
    EXPECT_EQ(classify_inbound_sequence(5, message), InboundSequence::Gap);
}

// A number below the one expected, marked as possibly sent before, is a message already processed.
TEST(InboundSequenceTest, ANumberBelowTheOneExpectedMarkedPossDupIsADuplicate) {
    ParsedFixMessage message;
    message.set(Tag::MsgSeqNum, "3");
    message.set(Tag::PossDupFlag, "Y");
    EXPECT_EQ(classify_inbound_sequence(5, message), InboundSequence::Duplicate);
}

// A number below the one expected with no mark means the far side has gone backwards.
TEST(InboundSequenceTest, ANumberBelowTheOneExpectedNotMarkedIsTooLow) {
    ParsedFixMessage message;
    message.set(Tag::MsgSeqNum, "3");
    EXPECT_EQ(classify_inbound_sequence(5, message), InboundSequence::TooLow);
    message.set(Tag::PossDupFlag, "N");
    EXPECT_EQ(classify_inbound_sequence(5, message), InboundSequence::TooLow);
}

// A message with no MsgSeqNum, or one that is not a positive number, cannot be placed.
TEST(InboundSequenceTest, AMessageWithNoReadableNumberIsUnnumbered) {
    const ParsedFixMessage missing;
    EXPECT_EQ(classify_inbound_sequence(5, missing), InboundSequence::Unnumbered);
    ParsedFixMessage not_a_number;
    not_a_number.set(Tag::MsgSeqNum, "five");
    EXPECT_EQ(classify_inbound_sequence(5, not_a_number), InboundSequence::Unnumbered);
    ParsedFixMessage zero;
    zero.set(Tag::MsgSeqNum, "0");
    EXPECT_EQ(classify_inbound_sequence(5, zero), InboundSequence::Unnumbered);
    ParsedFixMessage negative;
    negative.set(Tag::MsgSeqNum, "-2");
    EXPECT_EQ(classify_inbound_sequence(5, negative), InboundSequence::Unnumbered);
}

// The numbers a SequenceReset carries are read, and an unreadable one gives 0.
TEST(InboundSequenceTest, TheNumbersOfASequenceResetAreRead) {
    ParsedFixMessage message;
    message.set(Tag::MsgSeqNum, "12");
    message.set(Tag::NewSeqNo, "20");
    EXPECT_EQ(inbound_seq_num_of(message), 12);
    EXPECT_EQ(new_seq_no_of(message), 20);

    ParsedFixMessage unreadable;
    unreadable.set(Tag::NewSeqNo, "twenty");
    EXPECT_EQ(new_seq_no_of(unreadable), 0);
}

// A SequenceReset is a gap fill only when it says so.
TEST(InboundSequenceTest, ASequenceResetIsAGapFillOnlyWhenItSaysSo) {
    ParsedFixMessage gap_fill;
    gap_fill.set(Tag::GapFillFlag, "Y");
    EXPECT_TRUE(is_gap_fill(gap_fill));
    ParsedFixMessage lower_case;
    lower_case.set(Tag::GapFillFlag, "y");
    EXPECT_TRUE(is_gap_fill(lower_case));
    ParsedFixMessage reset;
    reset.set(Tag::GapFillFlag, "N");
    EXPECT_FALSE(is_gap_fill(reset));
    const ParsedFixMessage no_flag;
    EXPECT_FALSE(is_gap_fill(no_flag));
}

} // namespaces

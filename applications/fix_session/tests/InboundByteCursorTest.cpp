// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <cstdint>
#include <string>

#include <gtest/gtest.h>

#include <InboundByteCursor.hpp>

namespace fix_session {

namespace {

const uint8_t* bytes_of(const std::string& text) {
    return reinterpret_cast<const uint8_t*>(text.data());
}

} // namespaces

// The first event's bytes are all new.
TEST(InboundByteCursorTest, EveryByteOfTheFirstEventIsNew) {
    const std::string window = "abcdef";
    InboundByteCursor cursor;
    const InboundByteCursor::NewBytes fresh = cursor.on_event(bytes_of(window), window.size(), 0);
    EXPECT_FALSE(fresh.inconsistent);
    EXPECT_EQ(fresh.size, 6U);
    EXPECT_EQ(fresh.data, bytes_of(window));
}

// An event that still begins with bytes already asked to be committed, because the reactor has not yet applied the
// commit, gives only the bytes after them.
TEST(InboundByteCursorTest, BytesAlreadyAskedToBeCommittedAreNotGivenAgain) {
    const std::string first = "abcd";
    InboundByteCursor cursor;
    static_cast<void>(cursor.on_event(bytes_of(first), first.size(), 0));
    cursor.note_committed(4);

    // The commit has not landed: the tail is still at 0, and the event holds the old four bytes and two new ones.
    const std::string second = "abcdef";
    const InboundByteCursor::NewBytes fresh = cursor.on_event(bytes_of(second), second.size(), 0);
    EXPECT_FALSE(fresh.inconsistent);
    EXPECT_EQ(fresh.size, 2U);
    EXPECT_EQ(std::string(reinterpret_cast<const char*>(fresh.data), fresh.size), "ef");
}

// Once the commit has landed the tail has moved, and the new bytes are found at the start of the event.
TEST(InboundByteCursorTest, AfterTheCommitLandsTheNewBytesStartTheEvent) {
    const std::string first = "abcd";
    InboundByteCursor cursor;
    static_cast<void>(cursor.on_event(bytes_of(first), first.size(), 0));
    cursor.note_committed(4);

    const std::string second = "ef";
    const InboundByteCursor::NewBytes fresh = cursor.on_event(bytes_of(second), second.size(), 4);
    EXPECT_FALSE(fresh.inconsistent);
    EXPECT_EQ(fresh.size, 2U);
    EXPECT_EQ(fresh.data, bytes_of(second));
}

// Bytes left uncommitted, part of a message not yet complete, are given again with what follows them.
TEST(InboundByteCursorTest, AnIncompleteMessageIsGivenAgainWithWhatFollows) {
    const std::string first = "abcd";
    InboundByteCursor cursor;
    static_cast<void>(cursor.on_event(bytes_of(first), first.size(), 0));
    cursor.note_committed(2);

    const std::string second = "cdef";
    const InboundByteCursor::NewBytes fresh = cursor.on_event(bytes_of(second), second.size(), 2);
    EXPECT_FALSE(fresh.inconsistent);
    EXPECT_EQ(std::string(reinterpret_cast<const char*>(fresh.data), fresh.size), "cdef");
}

// An event that brings nothing new gives nothing.
TEST(InboundByteCursorTest, AnEventWithNothingNewGivesNothing) {
    const std::string first = "abcd";
    InboundByteCursor cursor;
    static_cast<void>(cursor.on_event(bytes_of(first), first.size(), 0));
    cursor.note_committed(4);
    const InboundByteCursor::NewBytes fresh = cursor.on_event(bytes_of(first), first.size(), 0);
    EXPECT_FALSE(fresh.inconsistent);
    EXPECT_EQ(fresh.size, 0U);
}

// A tail beyond what has been committed contradicts the count, and is reported rather than parsed.
TEST(InboundByteCursorTest, ATailBeyondWhatWasCommittedIsReported) {
    const std::string window = "abcd";
    InboundByteCursor cursor;
    const InboundByteCursor::NewBytes fresh = cursor.on_event(bytes_of(window), window.size(), 10);
    EXPECT_TRUE(fresh.inconsistent);
}

} // namespaces

// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

package com.pubsub.orderevents;

import org.junit.jupiter.api.Test;

import java.nio.charset.StandardCharsets;
import java.util.List;

import static org.junit.jupiter.api.Assertions.assertEquals;
import static org.junit.jupiter.api.Assertions.assertFalse;
import static org.junit.jupiter.api.Assertions.assertTrue;

class StreamCheckTest {

    private static final int TODAY = 20261216;
    private static final int TOMORROW = 20261217;

    private final StreamCheck check = new StreamCheck();

    private StreamCheck.Outcome accept(int tradingDay, long seqNo, String payload) {
        return check.accept(new EventIdentity("venue", tradingDay, seqNo), payload.getBytes(StandardCharsets.UTF_8));
    }

    @Test
    void numbersWithGapsAndIdenticalRepeatsAreRight() {
        assertEquals(StreamCheck.Outcome.NEW, accept(TODAY, 2, "two"));
        assertEquals(StreamCheck.Outcome.NEW, accept(TODAY, 5, "five"));
        assertEquals(StreamCheck.Outcome.REPEAT, accept(TODAY, 2, "two"));
        assertEquals(StreamCheck.Outcome.REPEAT, accept(TODAY, 5, "five"));
        assertEquals(StreamCheck.Outcome.NEW, accept(TODAY, 6, "six"));
        assertEquals(List.of(), check.problems());
        assertEquals(3, check.newEvents());
        assertEquals(2, check.repeats());
    }

    @Test
    void twoEventsExchangedAreReported() {
        accept(TODAY, 1, "one");
        accept(TODAY, 3, "three");
        assertEquals(StreamCheck.Outcome.WRONG, accept(TODAY, 2, "two"));
        assertEquals(List.of("event venue 20261216 2 is out of order: it came for the first time after venue 20261216 3"), check.problems());
    }

    @Test
    void aRepeatThatHasChangedIsReported() {
        accept(TODAY, 1, "one");
        assertEquals(StreamCheck.Outcome.WRONG, accept(TODAY, 1, "altered"));
        assertEquals(List.of("a repeat of event venue 20261216 1 is different from the first copy"), check.problems());
    }

    @Test
    void theNumbersStartAgainOnANewTradingDay() {
        accept(TODAY, 900, "today");
        assertEquals(StreamCheck.Outcome.NEW, accept(TOMORROW, 1, "tomorrow"));
        assertEquals(StreamCheck.Outcome.WRONG, accept(TODAY, 901, "late"));
        assertEquals(1, check.problems().size());
    }

    @Test
    void aSecondRunTakesUpWhereTheFirstStopped() {
        check.resumeAfter(new EventIdentity("venue", TODAY, 10));
        assertEquals(StreamCheck.Outcome.REPEAT, accept(TODAY, 9, "read by the first run"));
        assertEquals(StreamCheck.Outcome.NEW, accept(TODAY, 12, "twelve"));
        assertEquals(StreamCheck.Outcome.WRONG, accept(TODAY, 11, "late"));
        assertEquals(List.of(new EventIdentity("venue", TODAY, 12)), check.lastEvents());
    }

    @Test
    void eachProducerHasNumbersOfItsOwn() {
        accept(TODAY, 900, "ours");
        assertEquals(StreamCheck.Outcome.NEW, check.accept(new EventIdentity("another venue", TODAY, 1), new byte[] {1}));
        assertEquals(List.of(), check.problems());
    }

    @Test
    void anEventThatNeverComesIsReported() {
        final ExpectedEvents expected = new ExpectedEvents(TODAY, List.of("first", "second"));
        expected.seen(TODAY, "first");
        expected.seen(TODAY, "another member's");
        // The same identifier on another day is another report.
        expected.seen(TOMORROW, "second");
        assertFalse(expected.allSeen());
        assertEquals(List.of("there is no event for the execution report second of 20261216"), expected.problems());
        expected.seen(TODAY, "second");
        assertTrue(expected.allSeen());
    }
}

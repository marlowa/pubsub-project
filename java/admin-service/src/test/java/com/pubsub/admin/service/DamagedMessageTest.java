// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

package com.pubsub.admin.service;

import com.pubsub.admin.protocol.VenueMessages;
import org.junit.jupiter.api.Test;

import java.nio.ByteBuffer;
import java.nio.ByteOrder;
import java.util.Arrays;
import java.util.Random;

import static org.junit.jupiter.api.Assertions.assertArrayEquals;
import static org.junit.jupiter.api.Assertions.assertEquals;
import static org.junit.jupiter.api.Assertions.assertNotNull;
import static org.junit.jupiter.api.Assertions.assertNull;

/** What the generated Java decoders do with a damaged message: refuse it, and never throw or make an array of an impossible size. */
class DamagedMessageTest {

    private static final int DAMAGED_MESSAGES = 200_000;

    private static byte[] scheduleOf(int entries) {
        VenueMessages.TradingSchedule schedule = new VenueMessages.TradingSchedule();
        schedule.entries = new VenueMessages.TradingScheduleEntry[entries];
        for (int i = 0; i < entries; i++) {
            schedule.entries[i] = new VenueMessages.TradingScheduleEntry();
            schedule.entries[i].phase = VenueMessages.TradingPhase.values()[0];
        }
        ByteBuffer buffer = ByteBuffer.allocate(VenueMessages.TradingSchedule.encodedSize(schedule));
        VenueMessages.TradingSchedule.encode(schedule, buffer);
        return buffer.array();
    }

    /** Where the count of the entries is: the first byte that differs when there is an entry. */
    private static int countPosition() {
        byte[] none = scheduleOf(0);
        byte[] one = scheduleOf(1);
        int position = 0;
        while (none[position] == one[position]) {
            position++;
        }
        assertEquals(1, one[position]);
        return position;
    }

    @Test
    void aCountThatTheMessageCouldNotHoldIsRefused() {
        byte[] message = scheduleOf(2);
        assertNotNull(VenueMessages.TradingSchedule.decode(ByteBuffer.wrap(message)));
        for (int count : new int[] {-1, Integer.MIN_VALUE, 3, 1_000_000, 2_000_000_000, Integer.MAX_VALUE}) {
            ByteBuffer damaged = ByteBuffer.wrap(message.clone()).order(ByteOrder.LITTLE_ENDIAN);
            damaged.putInt(countPosition(), count);
            assertNull(VenueMessages.TradingSchedule.decode(damaged), "count " + count);
            assertEquals(0, damaged.position());
        }
    }

    /** The seed is fixed, so that a failure can be repeated exactly. Anything a decoder throws fails the test. */
    @Test
    void randomDamageNeverMakesADecoderThrow() {
        Random random = new Random(20261229);
        byte[] message = scheduleOf(5);
        for (int i = 0; i < DAMAGED_MESSAGES; i++) {
            ByteBuffer damaged = ByteBuffer.wrap(Arrays.copyOf(message, 1 + random.nextInt(message.length))).order(ByteOrder.LITTLE_ENDIAN);
            if (damaged.capacity() >= Integer.BYTES) {
                damaged.putInt(random.nextInt(damaged.capacity() - Integer.BYTES + 1), random.nextInt());
            }
            VenueMessages.TradingSchedule.decode(damaged);
            damaged.rewind();
            VenueMessages.FirmSharesForTheDay.decode(damaged);
        }
        assertArrayEquals(scheduleOf(5), message);
    }
}

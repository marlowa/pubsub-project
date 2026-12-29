// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

package com.pubsub.fixtestclient.binary;

import static org.junit.jupiter.api.Assertions.assertArrayEquals;
import static org.junit.jupiter.api.Assertions.assertEquals;
import static org.junit.jupiter.api.Assertions.assertFalse;
import static org.junit.jupiter.api.Assertions.assertNull;
import static org.junit.jupiter.api.Assertions.assertTrue;

import com.pubsub.fixtestclient.protocol.BinarySession;
import com.pubsub.fixtestclient.protocol.FixOrders;
import java.nio.ByteBuffer;
import java.nio.ByteOrder;
import org.junit.jupiter.api.Test;

class FrameTest {

    @Test
    void theReportInAPossibleRepeatIsTakenOutWithItsNumber() {
        byte[] report = {1, 2, 3, 0, -1};
        // A PossibleRepeat is the report's message type, the number of bytes in the report, and the report.
        ByteBuffer payload = ByteBuffer.allocate(Integer.BYTES + Integer.BYTES + report.length).order(ByteOrder.LITTLE_ENDIAN);
        payload.putInt(FixOrders.OrderCancelReject.PDU_ID).putInt(report.length).put(report);
        Frame received = new Frame(BinarySession.PossibleRepeat.PDU_ID, 700, payload.array());
        assertTrue(received.isPossibleRepeat());
        Frame inside = received.reportInside();
        assertEquals(FixOrders.OrderCancelReject.PDU_ID, inside.pduId);
        assertEquals(700, inside.sequenceNumber);
        assertArrayEquals(report, inside.payload);
    }

    @Test
    void aReportOnItsOwnIsNotAPossibleRepeat() {
        assertFalse(new Frame(FixOrders.ExecutionReport.PDU_ID, 700, new byte[] {1}).isPossibleRepeat());
    }

    @Test
    void aPossibleRepeatThatCannotBeDecodedGivesNoReport() {
        assertNull(new Frame(BinarySession.PossibleRepeat.PDU_ID, 700, new byte[] {1, 2}).reportInside());
    }
}

// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0
package com.pubsub.fixtestclient.binary;

import com.pubsub.fixtestclient.protocol.BinarySession;
import java.nio.ByteBuffer;

/** One message received from the binary gateway: its type, its sequence number and its encoded contents. */
final class Frame {
    final int pduId;
    final long sequenceNumber;
    final byte[] payload;

    Frame(int pduId, long sequenceNumber, byte[] payload) {
        this.pduId = pduId;
        this.sequenceNumber = sequenceNumber;
        this.payload = payload;
    }

    /** Whether this message carries a report that the member may have been sent before. */
    boolean isPossibleRepeat() {
        return pduId == BinarySession.PossibleRepeat.PDU_ID;
    }

    /**
     * The report a PossibleRepeat message carries, as if it had been sent on its own. Its sequence number is the message's.
     *
     * @return the report, or null when the message cannot be decoded
     */
    Frame reportInside() {
        BinarySession.PossibleRepeat repeat = BinarySession.PossibleRepeat.decode(ByteBuffer.wrap(payload));
        return repeat == null ? null : new Frame(repeat.report_pdu_id, sequenceNumber, repeat.report);
    }
}

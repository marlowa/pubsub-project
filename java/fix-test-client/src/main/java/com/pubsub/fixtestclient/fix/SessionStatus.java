// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

package com.pubsub.fixtestclient.fix;

import java.time.Instant;

public record SessionStatus(
        boolean connected,
        boolean loggingOn,
        boolean loggedOn,
        String senderCompId,
        String targetCompId,
        String host,
        int port,
        Instant logonTime,
        int startingSeqNum,
        int nextOutgoingSeqNum,
        int nextIncomingSeqNum,
        String lastError,
        int suggestedSeqNum,
        // The state of the trading session the venue last told this member, in words (TradingSessionNames), or empty
        // until it has.
        String tradingSession
) {
    public static SessionStatus disconnected(String lastError) {
        return new SessionStatus(false, false, false, "", "", "", 0, null, 0, 0, 0, lastError, 0, "");
    }

    public static SessionStatus disconnected() {
        return disconnected("");
    }
}

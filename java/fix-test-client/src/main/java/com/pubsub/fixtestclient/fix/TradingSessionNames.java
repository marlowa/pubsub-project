// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

package com.pubsub.fixtestclient.fix;

/**
 * The words the blotter shows for the state of the trading session the venue tells its members: FIX TradSesStatus (340)
 * and the binary gateway's TradingSessionState use the same numbers (applications/fix_common/TradingSession.hpp).
 */
public final class TradingSessionNames {

    private TradingSessionNames() {
    }

    /** The state numbered @p status: halted, open, closed or pre-open, or the number itself for any other. */
    public static String describe(int status) {
        return switch (status) {
            case 1 -> "Halted";
            case 2 -> "Open";
            case 3 -> "Closed";
            case 4 -> "Pre-open";
            default -> "Unknown (" + status + ")";
        };
    }
}

// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

package com.pubsub.fixtestclient.fix;

import static org.junit.jupiter.api.Assertions.assertEquals;

import org.junit.jupiter.api.Test;

class TradingSessionNamesTest {

    /** The four states FIX TradSesStatus (340) and the binary TradingSessionState share, by number. */
    @Test
    void eachStateTheVenueSendsHasItsName() {
        assertEquals("Halted", TradingSessionNames.describe(1));
        assertEquals("Open", TradingSessionNames.describe(2));
        assertEquals("Closed", TradingSessionNames.describe(3));
        assertEquals("Pre-open", TradingSessionNames.describe(4));
    }

    @Test
    void aStateTheVenueDoesNotSendIsShownByItsNumber() {
        assertEquals("Unknown (9)", TradingSessionNames.describe(9));
    }
}

// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

package com.pubsub.fixtestclient.binary;

import static org.junit.jupiter.api.Assertions.assertEquals;

import org.junit.jupiter.api.Test;

class LastReportTest {

    @Test
    void theHighestNumberIsKept() {
        LastReport lastReport = new LastReport();
        lastReport.tradingDayIs(20261228);
        lastReport.received(700);
        lastReport.received(650);
        lastReport.received(0);
        assertEquals(700, lastReport.sequenceNumber());
        assertEquals(20261228, lastReport.tradingDay());
    }

    @Test
    void beingToldTheSameTradingDayAgainKeepsTheNumber() {
        LastReport lastReport = new LastReport();
        lastReport.tradingDayIs(20261228);
        lastReport.received(700);
        lastReport.tradingDayIs(20261228);
        assertEquals(700, lastReport.sequenceNumber());
    }

    @Test
    void anotherTradingDayDropsTheNumber() {
        LastReport lastReport = new LastReport();
        lastReport.tradingDayIs(20261228);
        lastReport.received(700);
        lastReport.tradingDayIs(20261229);
        assertEquals(0, lastReport.sequenceNumber());
    }
}

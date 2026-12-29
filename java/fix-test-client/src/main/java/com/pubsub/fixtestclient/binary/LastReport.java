// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

package com.pubsub.fixtestclient.binary;

/**
 * The last report a comp id has received from the binary gateway, and the trading day it received it on.
 *
 * Each report carries the venue's sequence number for it in the PDU header. The highest is given in the next Logon, and the
 * venue then sends every report after it. A message the gateway makes itself carries zero, and changes nothing. Sequence
 * numbers start again each trading day, so the number is dropped when the day changes.
 */
final class LastReport {

    private long sequenceNumber;
    private int tradingDay;

    /** Notes the trading day the gateway says it is, as YYYYMMDD. */
    synchronized void tradingDayIs(int day) {
        if (day != tradingDay) {
            tradingDay = day;
            sequenceNumber = 0;
        }
    }

    /** Notes a report's sequence number. */
    synchronized void received(long number) {
        sequenceNumber = Math.max(sequenceNumber, number);
    }

    synchronized long sequenceNumber() {
        return sequenceNumber;
    }

    synchronized int tradingDay() {
        return tradingDay;
    }
}

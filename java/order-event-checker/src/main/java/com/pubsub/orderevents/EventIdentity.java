// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

package com.pubsub.orderevents;

/**
 * What identifies an event (docs/pubsub/oar_external_stream.md, section 11). A repeat of an event has the identity of the first copy.
 *
 * @param producerIdentity which venue's recorder published it
 * @param tradingDay       the venue's trading day, as yyyymmdd
 * @param seqNo            the venue's number for the execution report, which starts again at 1 each trading day
 */
public record EventIdentity(String producerIdentity, int tradingDay, long seqNo) {

    /** Whether this event comes later than another of the same producer. The trading day is compared first. */
    public boolean isLaterThan(EventIdentity other) {
        return tradingDay != other.tradingDay ? tradingDay > other.tradingDay : seqNo > other.seqNo;
    }

    @Override
    public String toString() {
        return producerIdentity + " " + tradingDay + " " + seqNo;
    }
}

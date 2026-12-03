// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0
package com.pubsub.admin.model;

/**
 * The trading phase the venue is in, as the latest technical event on the technical_events topic says, for the operator's
 * desktop to show (docs/bug_list.md, BUG-0266). The subscriber's threads set it and the threads serving pages read it, so
 * every access holds the object's lock.
 */
public final class VenuePhase {

    private int tradingDay;
    private String phase;
    private boolean halted;

    /** Records the latest technical event: its trading day, its phase by name, and whether trading is halted. */
    public synchronized void update(int tradingDay, String phase, boolean halted) {
        this.tradingDay = tradingDay;
        this.phase = phase;
        this.halted = halted;
    }

    /**
     * What the desktop shows: the trading day and the phase, with "trading halted" when it is, or that the phase is not
     * yet known when no technical event has arrived.
     */
    public synchronized String describe() {
        if (phase == null) {
            return "Trading phase not yet known";
        }
        return "Trading day " + tradingDay + ": " + phase + (halted ? ", trading halted" : "");
    }
}

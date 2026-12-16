// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

package com.pubsub.orderevents;

import java.util.ArrayList;
import java.util.Collection;
import java.util.LinkedHashSet;
import java.util.List;
import java.util.Set;

/**
 * The execution reports of one trading day that a test knows the venue sent and that each should have an event, by ExecID (tag 17). It
 * is how a missing event is found.
 */
public final class ExpectedEvents {

    private final int tradingDay;
    private final Set<String> notYetSeen;

    /**
     * @param tradingDay the day the reports belong to, because an ExecID is unique only within one
     * @param execIds    the ExecID of each report
     */
    public ExpectedEvents(int tradingDay, Collection<String> execIds) {
        this.tradingDay = tradingDay;
        this.notYetSeen = new LinkedHashSet<>(execIds);
    }

    /** Takes note that an event has come. One that was not expected is no fault: other members' orders have events too. */
    public void seen(int eventTradingDay, String execId) {
        if (eventTradingDay == tradingDay) {
            notYetSeen.remove(execId);
        }
    }

    /** Whether every event expected has come. */
    public boolean allSeen() {
        return notYetSeen.isEmpty();
    }

    /** One problem for each event that has not come. */
    public List<String> problems() {
        final List<String> problems = new ArrayList<>();
        for (final String execId : notYetSeen) {
            problems.add("there is no event for the execution report " + execId + " of " + tradingDay);
        }
        return problems;
    }
}

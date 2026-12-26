// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

package com.pubsub.admin.model;

import java.util.List;

/**
 * A comp id's session settings as the database holds them, which the administration service sends
 * to the authentication service with every password it sets. The authentication service replaces
 * what it held for the comp id with these, so that a comp id created here can log on at once with
 * the settings it was given, and its credentials file always holds them.
 *
 * @param cancelOnDisconnectEnabled whether a lost session's resting orders are cancelled
 * @param cancelOnDisconnectGracePeriodSeconds how long they wait for a reconnect first, or null
 *        when the comp id has no grace period of its own and so takes the gateway's
 * @param throttleLimits the most commands of each kind one session may send in a second
 * @param gatewayTypes the kinds of gateway the comp id may log on to
 */
public record SessionSettings(boolean cancelOnDisconnectEnabled, Integer cancelOnDisconnectGracePeriodSeconds, ThrottleLimits throttleLimits,
                              List<String> gatewayTypes) {

    /** Takes a copy of the gateway types that nothing can change, so that the settings stay as they were made. */
    public SessionSettings {
        gatewayTypes = List.copyOf(gatewayTypes);
    }

    /** The session settings of the comp id in {@code row}, with the kinds of gateway it may log on to. */
    public static SessionSettings of(CompIdRow row, List<String> gatewayTypes) {
        return new SessionSettings(row.cancelOnDisconnectEnabled(), row.cancelOnDisconnectGracePeriodSeconds(), row.throttleLimits(), gatewayTypes);
    }
}

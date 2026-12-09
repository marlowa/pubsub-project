// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

package com.pubsub.fixtestclient.gateway;

/** Which of the venue's gateways a session is using, which decides the engine that speaks to it. */
public enum GatewayKind {

    /** The ASCII FIX 5.0 SP2 gateway, spoken by QuickFIX/J. */
    FIX("FIX"),

    /** The binary gateway, spoken as framed PDUs generated from the same DSL as the C++ side. */
    BINARY("binary"),

    /**
     * The drop copy service: a FIX session that sends no orders and receives a copy of every execution report on the
     * orders of the sessions its configuration names (docs/venue/drop_copy.md).
     */
    DROP_COPY("drop copy");

    private final String displayName;

    GatewayKind(String displayName) {
        this.displayName = displayName;
    }

    public String displayName() {
        return displayName;
    }

    /** Parses a protocol as the configuration names it ("fix", "binary" or "drop_copy"), defaulting to FIX for anything else. */
    public static GatewayKind fromFormValue(String value) {
        if ("binary".equalsIgnoreCase(value)) {
            return BINARY;
        }
        if ("drop_copy".equalsIgnoreCase(value)) {
            return DROP_COPY;
        }
        return FIX;
    }
}

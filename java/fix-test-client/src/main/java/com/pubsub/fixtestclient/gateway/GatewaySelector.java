// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

package com.pubsub.fixtestclient.gateway;

import com.pubsub.fixtestclient.binary.BinaryEngine;
import com.pubsub.fixtestclient.fix.DropCopyEngine;
import com.pubsub.fixtestclient.fix.FixEngine;
import com.pubsub.fixtestclient.fix.SessionStatus;

/**
 * Which of the venue's gateways this client is currently using.
 *
 * The venue offers the same book over ASCII FIX and over the internal binary protocol, and a
 * copy of every report on a firm's orders from its drop copy service. This client holds one
 * session at a time: the logon form chooses a gateway, and everything after that -- the order
 * form, the cancel button, the blotter -- follows whichever is live. That keeps the question
 * "where did this order go?" from ever arising, which a client whose purpose is diagnosis
 * should not make its user work out. A drop copy session sends no orders, so while one is
 * live the Messages page offers none to send.
 *
 * The three engines are genuinely different rather than three configurations of one thing:
 * QuickFIX/J runs a FIX session layer with sequence numbers and heartbeats, the binary
 * engine has a socket and a Logon, and the drop copy engine is a FIX session that only
 * receives. So this selects between them rather than abstracting over their internals, and
 * exposes only what the web handlers actually need in common.
 */
public final class GatewaySelector {

    private final FixEngine fixEngine;
    private final BinaryEngine binaryEngine;
    private final DropCopyEngine dropCopyEngine;

    /**
     * The endpoint this client is using, or about to use.
     *
     * An endpoint rather than a kind of gateway, because the venue runs two instances of each,
     * so a kind does not say where to connect. Holding the endpoint means the answer to "where
     * did this order go?" is a thing the client knows rather than one it reconstructs.
     */
    private volatile GatewayEndpoint active;

    public GatewaySelector(FixEngine fixEngine, BinaryEngine binaryEngine, DropCopyEngine dropCopyEngine, GatewayEndpoint initial) {
        this.fixEngine = fixEngine;
        this.binaryEngine = binaryEngine;
        this.dropCopyEngine = dropCopyEngine;
        this.active = initial;
    }

    public GatewayEndpoint active() {
        return active;
    }

    public GatewayKind activeKind() {
        return active.kind();
    }

    /**
     * Records which endpoint a logon is being attempted against.
     *
     * Refuses to switch while a session is live, rather than silently abandoning it: the
     * caller should log out first, and being told so is better than a leaked connection.
     *
     * @param endpoint the endpoint to make active
     * @return an empty string on success, or the reason it was refused
     */
    public synchronized String setActive(GatewayEndpoint endpoint) {
        if (endpoint.key().equals(active.key())) {
            return "";
        }
        if (isLoggedOn()) {
            return "log out of " + active.label() + " before switching";
        }
        active = endpoint;
        return "";
    }

    public boolean isLoggedOn() {
        return switch (active.kind()) {
            case BINARY -> binaryEngine.isLoggedOn();
            case DROP_COPY -> dropCopyEngine.isLoggedOn();
            case FIX -> fixEngine.isLoggedOn();
        };
    }

    public SessionStatus status() {
        return switch (active.kind()) {
            case BINARY -> binaryEngine.getStatus();
            case DROP_COPY -> dropCopyEngine.getStatus();
            case FIX -> fixEngine.getStatus();
        };
    }

    public FixEngine fix() {
        return fixEngine;
    }

    public BinaryEngine binary() {
        return binaryEngine;
    }

    public DropCopyEngine dropCopy() {
        return dropCopyEngine;
    }

    /** True when the live session is a drop copy session, which sends no orders. */
    public boolean isDropCopyActive() {
        return active.kind() == GatewayKind.DROP_COPY;
    }

    /** True when orders should be built as binary PDUs rather than QuickFIX messages. */
    public boolean isBinaryActive() {
        return active.kind() == GatewayKind.BINARY;
    }
}

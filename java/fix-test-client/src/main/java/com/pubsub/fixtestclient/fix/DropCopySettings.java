// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

package com.pubsub.fixtestclient.fix;

/**
 * Where this client's drop copy session logs on, and as whom.
 *
 * A drop copy session receives a copy of every execution report of the comp ids its firm has, from the venue's drop
 * copy service (docs/venue/drop_copy.md). It sends no orders. This client adds what it receives to the blotter, so that
 * the page shows the orders of every session of the firm, not only its own.
 *
 * @param host         the drop copy service's host
 * @param port         the port it listens on for drop copy clients
 * @param compId       the comp id the session logs on with, configured in the drop copy service as a session
 * @param password     that comp id's password
 * @param targetCompId the venue's comp id, the TargetCompID of each message the session sends
 */
public record DropCopySettings(String host, int port, String compId, String password, String targetCompId) {

    /** Kept out of the text of a record, which may be logged. */
    @Override
    public String toString() {
        return "DropCopySettings[host=" + host + ", port=" + port + ", compId=" + compId + ", targetCompId=" + targetCompId + "]";
    }
}

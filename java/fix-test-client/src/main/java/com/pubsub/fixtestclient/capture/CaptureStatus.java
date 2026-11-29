// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

package com.pubsub.fixtestclient.capture;

public record CaptureStatus(
        boolean active,
        String outputPath,
        long messageCount
) {
    public static CaptureStatus inactive() {
        return new CaptureStatus(false, null, 0);
    }
}

// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

package com.pubsub.fixtestclient;

import com.pubsub.fixtestclient.fix.DropCopySettings;
import com.pubsub.fixtestclient.gateway.GatewayEndpoint;
import com.pubsub.fixtestclient.gateway.GatewayKind;
import org.junit.jupiter.api.Test;
import org.junit.jupiter.api.io.TempDir;

import java.io.IOException;
import java.nio.file.Files;
import java.nio.file.Path;

import static org.junit.jupiter.api.Assertions.assertEquals;
import static org.junit.jupiter.api.Assertions.assertFalse;
import static org.junit.jupiter.api.Assertions.assertTrue;

/** The drop copy service's instances are gateways like any other in the configuration, offered on the logon page. */
class DropCopyConfigTest {

    @TempDir
    Path directory;

    private Config load(String text) throws IOException {
        Path file = directory.resolve("app.toml");
        Files.writeString(file, text);
        return Config.load(file.toString());
    }

    @Test
    void aDropCopyGatewayIsLoadedAsADropCopyEndpointWithNoTls() throws IOException {
        Config config = load("""
                [[gateway]]
                key = "fix-a"
                protocol = "fix"
                host = "localhost"
                port = 9879

                [[gateway]]
                key = "drop-copy-a"
                label = "Drop copy a"
                protocol = "drop_copy"
                host = "localhost"
                port = 9895
                """);
        GatewayEndpoint dropCopy = config.gatewayByKey("drop-copy-a").orElseThrow();
        assertEquals(GatewayKind.DROP_COPY, dropCopy.kind());
        assertEquals("Drop copy a", dropCopy.label());
        assertEquals(9895, dropCopy.port());
        assertFalse(dropCopy.supportsTls());
        assertEquals(GatewayKind.FIX, config.gatewayByKey("fix-a").orElseThrow().kind());
    }

    @Test
    void theProtocolNameIsReadWhateverItsCase() {
        assertEquals(GatewayKind.DROP_COPY, GatewayKind.fromFormValue("DROP_COPY"));
        assertEquals(GatewayKind.BINARY, GatewayKind.fromFormValue("binary"));
        assertEquals(GatewayKind.FIX, GatewayKind.fromFormValue("fix"));
    }

    @Test
    void theTextOfTheSettingsDoesNotHoldThePassword() {
        DropCopySettings settings = new DropCopySettings("localhost", 9895, "DROPCOPY1", "secret", "GATEWAY");
        assertFalse(settings.toString().contains("secret"));
        assertTrue(settings.toString().contains("DROPCOPY1"));
    }
}

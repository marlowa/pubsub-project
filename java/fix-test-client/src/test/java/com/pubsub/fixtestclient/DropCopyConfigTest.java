// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

package com.pubsub.fixtestclient;

import com.moandjiezana.toml.Toml;
import com.pubsub.fixtestclient.fix.DropCopySettings;
import org.junit.jupiter.api.Test;

import static org.junit.jupiter.api.Assertions.assertEquals;
import static org.junit.jupiter.api.Assertions.assertFalse;
import static org.junit.jupiter.api.Assertions.assertThrows;
import static org.junit.jupiter.api.Assertions.assertTrue;

class DropCopyConfigTest {

    @Test
    void noDropCopyTableMeansNoDropCopySession() {
        assertTrue(Config.loadDropCopy(new Toml().read("[fix]\ntarget_comp_id = \"GATEWAY\"\n")).isEmpty());
    }

    @Test
    void anEmptyCompIdMeansNoDropCopySession() {
        assertTrue(Config.loadDropCopy(new Toml().read("[drop_copy]\ncomp_id = \"\"\nhost = \"localhost\"\nport = 9895\n")).isEmpty());
    }

    @Test
    void aCompIdWithHostAndPortGivesTheSession() {
        DropCopySettings settings = Config.loadDropCopy(new Toml().read(
                "[fix]\ntarget_comp_id = \"VENUE\"\n[drop_copy]\ncomp_id = \"DROPCOPY1\"\npassword = \"secret\"\nhost = \"localhost\"\nport = 9895\n"))
                .orElseThrow();
        assertEquals("DROPCOPY1", settings.compId());
        assertEquals("secret", settings.password());
        assertEquals("localhost", settings.host());
        assertEquals(9895, settings.port());
        // The venue's comp id is the trading session's unless [drop_copy] names another.
        assertEquals("VENUE", settings.targetCompId());
    }

    @Test
    void theTextOfTheSettingsDoesNotHoldThePassword() {
        DropCopySettings settings = new DropCopySettings("localhost", 9895, "DROPCOPY1", "secret", "GATEWAY");
        assertFalse(settings.toString().contains("secret"));
        assertTrue(settings.toString().contains("DROPCOPY1"));
    }

    @Test
    void aCompIdWithoutAPortIsRefused() {
        assertThrows(IllegalStateException.class,
                () -> Config.loadDropCopy(new Toml().read("[drop_copy]\ncomp_id = \"DROPCOPY1\"\nhost = \"localhost\"\n")));
    }
}

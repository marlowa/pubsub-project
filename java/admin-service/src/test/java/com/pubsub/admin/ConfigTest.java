// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

package com.pubsub.admin;

import java.io.IOException;
import java.io.InputStream;
import java.util.Properties;
import org.junit.jupiter.api.Test;

import static org.junit.jupiter.api.Assertions.assertEquals;
import static org.junit.jupiter.api.Assertions.assertThrows;
import static org.junit.jupiter.api.Assertions.assertTrue;

class ConfigTest {
    @Test
    void loadReadsThePropertiesFile() {
        Config config = Config.load();

        assertEquals("jdbc:postgresql://localhost:5432/pubsub", config.dbUrl());
        assertEquals("pubsub_app", config.dbUsername());
        assertEquals("pubsub_", config.tablePrefix());
        assertEquals(8080, config.serverPort());
        assertEquals("127.0.0.1", config.authServiceHost());
        assertEquals(7072, config.authServiceAdminPort());
        assertTrue(config.authServiceEnabled());
        assertEquals("PubSub Admin", config.brandName());
        assertEquals("", config.brandLogoUrl());
        assertEquals("", config.brandCssFile());
        assertEquals("admin_users.toml", config.adminUsersFile());
    }

    @Test
    void aMissingSettingIsRefusedByName() throws IOException {
        Properties complete = new Properties();
        try (InputStream stream = ConfigTest.class.getResourceAsStream("/application.properties")) {
            complete.load(stream);
        }
        assertEquals(24, complete.size());
        for (String name : complete.stringPropertyNames()) {
            Properties incomplete = new Properties();
            incomplete.putAll(complete);
            incomplete.remove(name);
            IllegalStateException refusal = assertThrows(IllegalStateException.class, () -> Config.from(incomplete), name);
            assertTrue(refusal.getMessage().endsWith(" " + name), refusal.getMessage());
        }
    }
}

// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

package com.pubsub.orderevents;

import org.junit.jupiter.api.Test;
import org.junit.jupiter.api.io.TempDir;

import java.io.IOException;
import java.nio.file.Files;
import java.nio.file.Path;
import java.util.Map;

import static org.junit.jupiter.api.Assertions.assertEquals;
import static org.junit.jupiter.api.Assertions.assertThrows;
import static org.junit.jupiter.api.Assertions.assertTrue;

/** Loads the configuration file this project deploys, with its variables given values. */
class ViewerConfigurationTest {

    private static final Map<String, String> PASSWORDS = Map.of("PUBSUB_VIEWER_KAFKA_PASSWORD", "one", "PUBSUB_VIEWER_REGISTRY_PASSWORD", "two");

    @TempDir
    private Path directory;

    private ViewerConfiguration load(String host, String port, Map<String, String> passwords) throws IOException {
        final String text = Files.readString(Path.of("config", "order_viewer.toml"))
                .replace("${order_viewer_listen_host}", host).replace("${order_viewer_listen_port}", port)
                .replace("${order_viewer_orders_kept}", "10").replace("${order_viewer_events_read_at_start}", "20")
                .replace("${oar_kafka_bootstrap_servers}", "[\"kafka:1\"]").replace("${external_messaging_kafka_topic_prefix}", "dev.venue.")
                .replace("${oar_kafka_registry_url}", "https://registry");
        return ViewerConfiguration.load(Files.writeString(directory.resolve("viewer.toml"), text).toFile(), passwords);
    }

    @Test
    void theDeployedFileIsUnderstood() throws IOException {
        final ViewerConfiguration configuration = load("127.0.0.1", "8083", PASSWORDS);
        assertEquals(8083, configuration.listenPort());
        assertEquals(10, configuration.ordersKept());
        assertEquals(20, configuration.eventsReadAtStart());
        assertEquals("dev.venue.order_events", configuration.kafka().topics().get(0));
        assertEquals("one", configuration.kafka().password());
        assertEquals("two", configuration.kafka().registry().password());
    }

    @Test
    void anAddressThatOtherMachinesCouldReachIsRefused() {
        for (final String host : new String[] {"0.0.0.0", "192.0.2.1"}) {
            final var refusal = assertThrows(IllegalArgumentException.class, () -> load(host, "8083", PASSWORDS));
            assertTrue(refusal.getMessage().contains("which other machines could reach"), refusal.getMessage());
        }
    }

    @Test
    void aPortOutOfRangeOrAMissingPasswordIsRefused() {
        assertThrows(IllegalArgumentException.class, () -> load("127.0.0.1", "65536", PASSWORDS));
        assertThrows(IllegalArgumentException.class, () -> load("127.0.0.1", "8083", Map.of()));
    }
}

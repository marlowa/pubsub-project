// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

package com.pubsub.orderevents;

import com.moandjiezana.toml.Toml;

import java.io.File;
import java.net.InetAddress;
import java.net.UnknownHostException;
import java.util.Map;

/**
 * The order viewer's settings, from its configuration file.
 *
 * @param schemaFile        the file of the schema this program was written for
 * @param listenHost        the address the web page is served at, which is always one that only this machine can reach
 * @param listenPort        its port
 * @param ordersKept        how many orders are kept to be shown, the ones that changed most recently
 * @param eventsReadAtStart how many of the topic's last events are read when the viewer starts
 */
public record ViewerConfiguration(KafkaSettings kafka, String schemaFile, String listenHost, int listenPort, int ordersKept, long eventsReadAtStart) {

    private static final int HIGHEST_PORT = 65535;

    /**
     * @param file        the configuration file
     * @param environment the environment variables, which hold the passwords
     * @return the settings. Throws IllegalArgumentException, saying what is wrong, if one is missing or makes no sense
     */
    public static ViewerConfiguration load(File file, Map<String, String> environment) {
        final Toml toml = new Toml().read(file);
        final Toml page = KafkaSettings.section(toml, "web_page");
        final KafkaSettings kafka = KafkaSettings.load(KafkaSettings.section(toml, "external_messaging"), environment);
        if (kafka.topics().size() != 1) {
            throw new IllegalArgumentException("'consumer_topics' must name one topic");
        }
        return new ViewerConfiguration(kafka, KafkaSettings.text(toml, "schema_file"), loopback(KafkaSettings.text(page, "listen_host")),
                (int) number(page, "listen_port", HIGHEST_PORT), (int) number(page, "orders_kept", Integer.MAX_VALUE), number(page, "events_read_at_start", Long.MAX_VALUE));
    }

    /** The page shows every member's orders and asks nobody for a password, so no other machine may reach it. */
    private static String loopback(String host) {
        try {
            if (InetAddress.getByName(host).isLoopbackAddress()) {
                return host;
            }
        } catch (final UnknownHostException exception) {
            throw new IllegalArgumentException("'listen_host' is '" + host + "', which is not an address", exception);
        }
        throw new IllegalArgumentException("'listen_host' is '" + host + "', which other machines could reach. "
                + "The page asks for no password, so it must be an address such as 127.0.0.1");
    }

    private static long number(Toml section, String key, long highest) {
        final Long value = section.getLong(key);
        if (value == null || value < 1 || value > highest) {
            throw new IllegalArgumentException("'" + key + "' must be a number from 1 to " + highest);
        }
        return value;
    }
}

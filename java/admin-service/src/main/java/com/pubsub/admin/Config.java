// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

package com.pubsub.admin;

import java.io.IOException;
import java.io.InputStream;
import java.util.Properties;

public record Config(
        String dbUrl,
        String dbUsername,
        String dbPassword,
        String tablePrefix,
        boolean authServiceEnabled,
        String authServiceHost,
        int authServiceAdminPort,
        String authServiceSecondaryHost,
        int authServiceSecondaryAdminPort,
        int serverPort,
        String adminUsersFile,
        String brandName,
        String brandLogoUrl,
        String brandCssFile,
        String technicalEventsPrimaryHost,
        int technicalEventsPrimaryPort,
        String technicalEventsSecondaryHost,
        int technicalEventsSecondaryPort,
        String lastStateFile,
        String sequencerOperatorPrimaryHost,
        int sequencerOperatorPrimaryPort,
        String sequencerOperatorSecondaryHost,
        int sequencerOperatorSecondaryPort,
        String operatorCertificatesDirectory
) {
    /**
     * Reads the service's settings. Every one must be in the file, though its value may be empty, so that anyone reading the
     * file sees every value the service runs on.
     *
     * @throws IllegalStateException when the file cannot be read, or a setting is missing; the message names the setting
     */
    public static Config load() {
        Properties props = new Properties();
        try (InputStream stream = Config.class.getResourceAsStream("/application.properties")) {
            if (stream == null) {
                throw new IllegalStateException("application.properties not found on classpath");
            }
            props.load(stream);
        } catch (IOException e) {
            throw new IllegalStateException("Failed to load application.properties", e);
        }
        return from(props);
    }

    static Config from(Properties props) {
        return new Config(
                env("PUBSUB_DB_URL",      required(props, "db.url")),
                env("PUBSUB_DB_USERNAME", required(props, "db.username")),
                env("PUBSUB_APP_DB_PASSWORD", required(props, "db.password")),
                required(props, "db.table-prefix"),
                Boolean.parseBoolean(required(props, "auth-service.enabled")),
                required(props, "auth-service.host"),
                Integer.parseInt(required(props, "auth-service.admin-port")),
                required(props, "auth-service.secondary-host"),
                Integer.parseInt(required(props, "auth-service.secondary-admin-port")),
                Integer.parseInt(required(props, "server.port")),
                required(props, "admin.users-file"),
                required(props, "brand.name"),
                required(props, "brand.logo-url"),
                required(props, "brand.css-file"),
                required(props, "technical-events.primary-host"),
                Integer.parseInt(required(props, "technical-events.primary-port")),
                required(props, "technical-events.secondary-host"),
                Integer.parseInt(required(props, "technical-events.secondary-port")),
                required(props, "end-of-day.last-state-file"),
                required(props, "sequencer-operator.primary-host"),
                Integer.parseInt(required(props, "sequencer-operator.primary-port")),
                required(props, "sequencer-operator.secondary-host"),
                Integer.parseInt(required(props, "sequencer-operator.secondary-port")),
                required(props, "operator.certificates-directory")
        );
    }

    private static String required(Properties props, String name) {
        String value = props.getProperty(name);
        if (value == null) {
            throw new IllegalStateException("application.properties does not give the setting " + name);
        }
        return value;
    }

    /** Returns the environment variable value if set, otherwise the fallback. */
    private static String env(String name, String fallback) {
        String value = System.getenv(name);
        return (value != null && !value.isBlank()) ? value : fallback;
    }
}

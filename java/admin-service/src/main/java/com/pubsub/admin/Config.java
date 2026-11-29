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

        return new Config(
                env("PUBSUB_DB_URL",      props.getProperty("db.url")),
                env("PUBSUB_DB_USERNAME", props.getProperty("db.username")),
                env("PUBSUB_APP_DB_PASSWORD", props.getProperty("db.password")),
                props.getProperty("db.table-prefix", "pubsub_"),
                Boolean.parseBoolean(props.getProperty("auth-service.enabled", "true")),
                props.getProperty("auth-service.host", "127.0.0.1"),
                Integer.parseInt(props.getProperty("auth-service.admin-port", "7072")),
                props.getProperty("auth-service.secondary-host", ""),
                Integer.parseInt(props.getProperty("auth-service.secondary-admin-port", "0")),
                Integer.parseInt(props.getProperty("server.port", "8082")),
                props.getProperty("admin.users-file", "admin_users.toml"),
                props.getProperty("brand.name", "PubSub Admin"),
                props.getProperty("brand.logo-url", ""),
                props.getProperty("brand.css-file", ""),
                props.getProperty("technical-events.primary-host", ""),
                Integer.parseInt(props.getProperty("technical-events.primary-port", "0")),
                props.getProperty("technical-events.secondary-host", ""),
                Integer.parseInt(props.getProperty("technical-events.secondary-port", "0")),
                props.getProperty("end-of-day.last-state-file", ""),
                props.getProperty("sequencer-operator.primary-host", ""),
                Integer.parseInt(props.getProperty("sequencer-operator.primary-port", "0")),
                props.getProperty("sequencer-operator.secondary-host", ""),
                Integer.parseInt(props.getProperty("sequencer-operator.secondary-port", "0")),
                props.getProperty("operator.certificates-directory", "")
        );
    }

    /** Returns the environment variable value if set, otherwise the fallback. */
    private static String env(String name, String fallback) {
        String value = System.getenv(name);
        return (value != null && !value.isBlank()) ? value : fallback;
    }
}

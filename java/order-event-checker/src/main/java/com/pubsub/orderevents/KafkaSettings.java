// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

package com.pubsub.orderevents;

import com.moandjiezana.toml.Toml;

import java.util.HashMap;
import java.util.List;
import java.util.Map;

/**
 * How a program of this project that reads events reaches Kafka and the schema registry, from its configuration file
 * (docs/pubsub/oar_external_stream.md, section 10.2).
 *
 * @param topics   the full name of each topic to read
 * @param registry how to reach the schema registry
 */
public record KafkaSettings(
        List<String> bootstrapServers,
        List<String> topics,
        String trustedCertificatesFile,
        String username,
        String password,
        Registry registry
) {

    /** How to reach the schema registry. */
    public record Registry(String url, String trustedCertificatesFile, String username, String password) {
    }

    public KafkaSettings {
        bootstrapServers = List.copyOf(bootstrapServers);
        topics = List.copyOf(topics);
    }

    /**
     * @param messaging   the configuration file's [external_messaging] section
     * @param environment the environment variables, which hold the passwords
     * @return the settings. Throws IllegalArgumentException, saying what is wrong, if one is missing or makes no sense
     */
    static KafkaSettings load(Toml messaging, Map<String, String> environment) {
        final Toml kafka = section(messaging, "kafka");
        final Toml registry = section(kafka, "registry");
        oneOf(messaging, "system", "kafka");
        oneOf(kafka, "authentication", "scram_sha_512");
        final String prefix = text(kafka, "topic_prefix");
        if (!text(registry, "url").startsWith("https://")) {
            throw new IllegalArgumentException("the registry's url does not begin with https://");
        }
        return new KafkaSettings(
                texts(kafka, "bootstrap_servers"),
                texts(messaging, "consumer_topics").stream().map(name -> prefix + name).toList(),
                text(kafka, "trusted_certificates_file"),
                text(kafka, "username"),
                password(kafka, environment),
                new Registry(text(registry, "url"), text(registry, "trusted_certificates_file"), text(registry, "username"),
                        password(registry, environment)));
    }

    /** The settings that connect this program's user to Kafka, for a Kafka client to which others are added. */
    public Map<String, Object> connection() {
        return connection(username, password);
    }

    /** The settings that connect a user to the same Kafka. */
    Map<String, Object> connection(String user, String userPassword) {
        final Map<String, Object> properties = new HashMap<>();
        properties.put("bootstrap.servers", String.join(",", bootstrapServers));
        properties.put("security.protocol", "SASL_SSL");
        properties.put("ssl.truststore.type", "PEM");
        properties.put("ssl.truststore.location", trustedCertificatesFile);
        properties.put("sasl.mechanism", "SCRAM-SHA-512");
        properties.put("sasl.jaas.config", "org.apache.kafka.common.security.scram.ScramLoginModule required username=\"" + quoted(user)
                + "\" password=\"" + quoted(userPassword) + "\";");
        return properties;
    }

    private static String quoted(String value) {
        return value.replace("\\", "\\\\").replace("\"", "\\\"");
    }

    static Toml section(Toml parent, String name) {
        final Toml found = parent.getTable(name);
        if (found == null) {
            throw new IllegalArgumentException("there is no section '" + name + "'");
        }
        return found;
    }

    static String text(Toml section, String key) {
        final String value = section.getString(key);
        if (value == null || value.isEmpty()) {
            throw new IllegalArgumentException("'" + key + "' is missing or empty");
        }
        return value;
    }

    private static List<String> texts(Toml section, String key) {
        final List<String> values = section.getList(key);
        if (values == null || values.isEmpty()) {
            throw new IllegalArgumentException("'" + key + "' is missing or empty");
        }
        return values;
    }

    static String oneOf(Toml section, String key, String... choices) {
        final String value = text(section, key);
        if (!List.of(choices).contains(value)) {
            throw new IllegalArgumentException("'" + key + "' is '" + value + "', and must be one of " + List.of(choices));
        }
        return value;
    }

    private static String password(Toml section, Map<String, String> environment) {
        final String variable = text(section, "password_environment_variable");
        final String value = environment.get(variable);
        if (value == null || value.isEmpty()) {
            throw new IllegalArgumentException("the environment variable '" + variable + "' is not set");
        }
        return value;
    }
}

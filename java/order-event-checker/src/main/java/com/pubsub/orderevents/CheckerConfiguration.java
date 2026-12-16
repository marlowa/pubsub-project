// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

package com.pubsub.orderevents;

import com.moandjiezana.toml.Toml;

import java.io.File;
import java.util.List;
import java.util.Map;

/**
 * The checker's settings, from its configuration file (docs/pubsub/oar_external_stream.md, sections 10.2 and 10.3).
 *
 * @param topics        the full name of each topic to read
 * @param consumerName  the name under which Kafka keeps how far the checker has read, which Kafka calls a consumer group
 * @param startAtOldest whether to start at the oldest event, and not the newest, when Kafka holds no position under that name
 * @param registry      how to reach the schema registry
 */
public record CheckerConfiguration(
        List<String> bootstrapServers,
        List<String> topics,
        String consumerName,
        boolean startAtOldest,
        String trustedCertificatesFile,
        String username,
        String password,
        Registry registry
) {

    /** How to reach the schema registry. */
    public record Registry(String url, String trustedCertificatesFile, String username, String password) {
    }

    public CheckerConfiguration {
        bootstrapServers = List.copyOf(bootstrapServers);
        topics = List.copyOf(topics);
    }

    /**
     * @param file        the configuration file
     * @param environment the environment variables, which hold the passwords
     * @return the settings. Throws IllegalArgumentException, saying what is wrong, if one is missing or makes no sense
     */
    public static CheckerConfiguration load(File file, Map<String, String> environment) {
        final Toml messaging = section(new Toml().read(file), "external_messaging");
        final Toml kafka = section(messaging, "kafka");
        final Toml registry = section(kafka, "registry");
        oneOf(messaging, "system", "kafka");
        oneOf(kafka, "authentication", "scram_sha_512");
        final String prefix = text(kafka, "topic_prefix");
        if (!text(registry, "url").startsWith("https://")) {
            throw new IllegalArgumentException("the registry's url does not begin with https://");
        }
        return new CheckerConfiguration(
                texts(kafka, "bootstrap_servers"),
                texts(messaging, "consumer_topics").stream().map(name -> prefix + name).toList(),
                text(messaging, "consumer_name"),
                "oldest".equals(oneOf(messaging, "start_when_no_saved_position", "oldest", "newest")),
                text(kafka, "trusted_certificates_file"),
                text(kafka, "username"),
                password(kafka, environment),
                new Registry(text(registry, "url"), text(registry, "trusted_certificates_file"), text(registry, "username"),
                        password(registry, environment)));
    }

    /** The topic for events of another that could not be processed. */
    public String deadLetterTopic(String topic) {
        return topic + "." + consumerName + ".dead_letter";
    }

    private static Toml section(Toml parent, String name) {
        final Toml found = parent.getTable(name);
        if (found == null) {
            throw new IllegalArgumentException("there is no section '" + name + "'");
        }
        return found;
    }

    private static String text(Toml section, String key) {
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

    private static String oneOf(Toml section, String key, String... choices) {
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

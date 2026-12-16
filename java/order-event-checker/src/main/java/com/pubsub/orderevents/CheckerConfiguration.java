// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

package com.pubsub.orderevents;

import com.moandjiezana.toml.Toml;

import java.io.File;
import java.util.Map;

/**
 * The checker's settings, from its configuration file (docs/pubsub/oar_external_stream.md, sections 10.2 and 10.3).
 *
 * @param consumerName  the name under which Kafka keeps how far the checker has read, which Kafka calls a consumer group
 * @param startAtOldest whether to start at the oldest event, and not the newest, when Kafka holds no position under that name
 */
public record CheckerConfiguration(KafkaSettings kafka, String consumerName, boolean startAtOldest) {

    /**
     * @param file        the configuration file
     * @param environment the environment variables, which hold the passwords
     * @return the settings. Throws IllegalArgumentException, saying what is wrong, if one is missing or makes no sense
     */
    public static CheckerConfiguration load(File file, Map<String, String> environment) {
        final Toml messaging = KafkaSettings.section(new Toml().read(file), "external_messaging");
        return new CheckerConfiguration(
                KafkaSettings.load(messaging, environment),
                KafkaSettings.text(messaging, "consumer_name"),
                "oldest".equals(KafkaSettings.oneOf(messaging, "start_when_no_saved_position", "oldest", "newest")));
    }

    /** The topic for events of another that could not be processed. */
    public String deadLetterTopic(String topic) {
        return topic + "." + consumerName + ".dead_letter";
    }
}

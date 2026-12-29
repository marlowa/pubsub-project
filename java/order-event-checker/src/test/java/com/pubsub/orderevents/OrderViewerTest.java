// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

package com.pubsub.orderevents;

import static org.junit.jupiter.api.Assertions.assertEquals;
import static org.junit.jupiter.api.Assertions.assertTrue;

import java.util.Map;
import org.apache.kafka.clients.consumer.ConsumerConfig;
import org.apache.kafka.common.serialization.ByteArrayDeserializer;
import org.junit.jupiter.api.Test;

class OrderViewerTest {

    private static final Map<String, Object> CONNECTION = Map.of("bootstrap.servers", "localhost:9092");

    private static ConsumerConfig configuration() {
        final Map<String, Object> properties = OrderViewer.consumerProperties(CONNECTION);
        properties.put("key.deserializer", ByteArrayDeserializer.class);
        properties.put("value.deserializer", ByteArrayDeserializer.class);
        return new ConsumerConfig(properties);
    }

    /** An answer for each event takes far more processor time than the events do. */
    @Test
    void kafkaGathersEventsBeforeItAnswers() {
        assertTrue(configuration().getInt(ConsumerConfig.FETCH_MIN_BYTES_CONFIG) >= 100_000);
        assertTrue(configuration().getInt(ConsumerConfig.FETCH_MAX_WAIT_MS_CONFIG) >= 100);
    }

    /** The page is given new orders every half second, so an event must not wait at Kafka for longer than that. */
    @Test
    void anEventDoesNotWaitLongAtKafka() {
        assertTrue(configuration().getInt(ConsumerConfig.FETCH_MAX_WAIT_MS_CONFIG) <= 500);
    }

    @Test
    void theConnectionIsKept() {
        assertEquals("localhost:9092", OrderViewer.consumerProperties(CONNECTION).get("bootstrap.servers"));
    }
}

// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

package com.pubsub.orderevents;

import org.apache.avro.generic.GenericRecord;
import org.apache.kafka.clients.consumer.ConsumerRecord;
import org.apache.kafka.common.header.Header;

import java.nio.charset.StandardCharsets;

/** Reads what identifies an event from its Kafka headers, where it can be found before the event is decoded. */
final class EventHeaders {

    private EventHeaders() {
    }

    /** The identity an event's headers give it. */
    static EventIdentity identityOf(ConsumerRecord<byte[], byte[]> record) throws UndecodableEventException {
        try {
            return new EventIdentity(header(record, "producer_identity"), Integer.parseInt(header(record, "trading_day")),
                    Long.parseLong(header(record, "seq_no")));
        } catch (final NumberFormatException exception) {
            throw new UndecodableEventException("a header does not hold a number: " + exception.getMessage(), exception);
        }
    }

    private static String header(ConsumerRecord<byte[], byte[]> record, String name) throws UndecodableEventException {
        final Header header = record.headers().lastHeader(name);
        if (header == null || header.value() == null) {
            throw new UndecodableEventException("it has no header " + name);
        }
        return new String(header.value(), StandardCharsets.UTF_8);
    }

    /** Refuses an event that gives itself another identity than its headers do. */
    static void requireSameIdentity(EventIdentity identity, GenericRecord event) throws UndecodableEventException {
        final EventIdentity inside = new EventIdentity(event.get("producer_id").toString(), (Integer) event.get("trading_day"), (Long) event.get("seq_no"));
        if (!inside.equals(identity)) {
            throw new UndecodableEventException("its headers say it is " + identity + ", and it says it is " + inside);
        }
    }
}

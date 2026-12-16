// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

package com.pubsub.orderevents;

import org.apache.avro.Schema;
import org.apache.avro.SchemaBuilder;
import org.apache.avro.generic.GenericData;
import org.apache.avro.generic.GenericRecord;

/** Events with the fields of the recorder's schema that the order viewer uses by name. */
final class TestEvents {

    static final String PRODUCER = "venue";
    private static final long FIRST_SECOND = 1_797_411_600L;
    private static final long NANOSECONDS = 1_000_000_000L;
    private static final Schema SCHEMA = SchemaBuilder.record("OrderEvent").fields()
            .requiredString("producer_id").requiredInt("trading_day").requiredLong("seq_no").requiredString("event_kind").requiredString("order_id")
            .requiredString("exec_id").requiredString("symbol").requiredString("leaves_qty").requiredLong("venue_time_ns")
            .optionalString("comp_id").optionalString("cl_ord_id").optionalString("orig_cl_ord_id").optionalString("order_qty")
            .endRecord();

    private TestEvents() {
    }

    static EventIdentity identity(int day, long number) {
        return new EventIdentity(PRODUCER, day, number);
    }

    /** An event of member APM001 for symbol VOD.L, one second after the event with the number before. */
    static GenericRecord event(int day, long number, String kind, String orderId) {
        final GenericRecord event = new GenericData.Record(SCHEMA);
        event.put("producer_id", PRODUCER);
        event.put("trading_day", day);
        event.put("seq_no", number);
        event.put("event_kind", kind);
        event.put("order_id", orderId);
        event.put("exec_id", "E" + number);
        event.put("symbol", "VOD.L");
        event.put("leaves_qty", "Cancelled".equals(kind) ? "0" : "100");
        event.put("venue_time_ns", (FIRST_SECOND + number) * NANOSECONDS + 1);
        event.put("comp_id", "APM001");
        event.put("cl_ord_id", "client-" + orderId);
        return event;
    }
}

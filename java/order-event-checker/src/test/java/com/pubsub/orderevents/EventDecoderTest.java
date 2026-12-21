// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

package com.pubsub.orderevents;

import org.apache.avro.Schema;
import org.apache.avro.generic.GenericData;
import org.apache.avro.generic.GenericDatumWriter;
import org.apache.avro.generic.GenericRecord;
import org.apache.avro.io.BinaryEncoder;
import org.apache.avro.io.EncoderFactory;
import org.junit.jupiter.api.Test;

import java.io.ByteArrayOutputStream;
import java.io.DataOutputStream;
import java.io.IOException;
import java.util.Arrays;
import java.util.concurrent.atomic.AtomicInteger;

import static org.junit.jupiter.api.Assertions.assertEquals;
import static org.junit.jupiter.api.Assertions.assertNull;
import static org.junit.jupiter.api.Assertions.assertThrows;

class EventDecoderTest {

    private static final int NUMBER = 0x01020304;
    private static final String START = "{\"type\":\"record\",\"name\":\"E\",\"fields\":[{\"name\":\"seq_no\",\"type\":\"long\"}";
    private static final Schema OLD = new Schema.Parser().parse(START + "]}");
    private static final Schema NEW = new Schema.Parser().parse(
            START + ",{\"name\":\"added\",\"type\":[\"null\",\"string\"],\"default\":null}]}");

    private static EventDecoder decoder(Schema reader, Schema writer) {
        return new EventDecoder(reader.toString(), number -> {
            if (number != NUMBER) {
                throw new UndecodableEventException("no schema " + number);
            }
            return writer;
        });
    }

    private static byte[] event(Schema schema, int number) throws IOException {
        final GenericRecord event = new GenericData.Record(schema);
        event.put("seq_no", 42L);
        if (schema.getField("added") != null) {
            event.put("added", "new text");
        }
        final ByteArrayOutputStream bytes = new ByteArrayOutputStream();
        final DataOutputStream prefix = new DataOutputStream(bytes);
        prefix.writeByte(0);
        prefix.writeInt(number);
        final BinaryEncoder encoder = EncoderFactory.get().binaryEncoder(bytes, null);
        new GenericDatumWriter<GenericRecord>(schema).write(event, encoder);
        encoder.flush();
        return bytes.toByteArray();
    }

    @Test
    void anEventWrittenWithAnOlderOrNewerSchemaIsRead() throws Exception {
        final GenericRecord fromOld = decoder(NEW, OLD).decode(event(OLD, NUMBER));
        assertEquals(42L, fromOld.get("seq_no"));
        assertNull(fromOld.get("added"));
        assertEquals(42L, decoder(OLD, NEW).decode(event(NEW, NUMBER)).get("seq_no"));
    }

    @Test
    void anEventThatCanNeverBeDecodedIsSaidToBeSo() throws Exception {
        final byte[] good = event(OLD, NUMBER);
        final byte[] wrongStart = good.clone();
        wrongStart[0] = 1;
        for (final byte[] bad : new byte[][] {null, {}, {0, 1, 2}, wrongStart, Arrays.copyOf(good, good.length - 1),
            Arrays.copyOf(good, good.length + 1), event(OLD, 7)}) {
            assertThrows(UndecodableEventException.class, () -> decoder(OLD, OLD).decode(bad), Arrays.toString(bad));
        }
    }

    @Test
    void aSchemaIsFetchedOnceForEveryEventWrittenWithIt() throws Exception {
        final AtomicInteger fetches = new AtomicInteger();
        final EventDecoder decoder = new EventDecoder(NEW.toString(), number -> {
            fetches.incrementAndGet();
            return OLD;
        });
        for (int event = 0; event < 3; ++event) {
            assertEquals(42L, decoder.decode(event(OLD, NUMBER)).get("seq_no"));
        }
        assertEquals(1, fetches.get());
    }

    @Test
    void aSchemaWhoseFetchFailedIsFetchedAgainForTheNextEvent() throws Exception {
        final AtomicInteger fetches = new AtomicInteger();
        final EventDecoder decoder = new EventDecoder(OLD.toString(), number -> {
            if (fetches.incrementAndGet() == 1) {
                throw new IOException("no answer");
            }
            return OLD;
        });
        final byte[] good = event(OLD, NUMBER);
        assertThrows(IOException.class, () -> decoder.decode(good));
        assertEquals(42L, decoder.decode(good).get("seq_no"));
        assertEquals(2, fetches.get());
    }

    @Test
    void aRegistryThatDoesNotAnswerIsNotAFaultOfTheEvent() throws Exception {
        final EventDecoder decoder = new EventDecoder(OLD.toString(), number -> {
            throw new IOException("no answer");
        });
        final byte[] good = event(OLD, NUMBER);
        assertThrows(IOException.class, () -> decoder.decode(good));
    }
}

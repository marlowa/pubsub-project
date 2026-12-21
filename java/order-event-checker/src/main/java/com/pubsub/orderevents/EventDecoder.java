// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

package com.pubsub.orderevents;

import org.apache.avro.AvroRuntimeException;
import org.apache.avro.Schema;
import org.apache.avro.generic.GenericDatumReader;
import org.apache.avro.generic.GenericRecord;
import org.apache.avro.io.BinaryDecoder;
import org.apache.avro.io.DecoderFactory;

import java.io.IOException;
import java.nio.ByteBuffer;
import java.util.HashMap;
import java.util.Map;

/**
 * Decodes an event with the schema it was written with, and turns it into the schema this program was built with
 * (docs/pubsub/oar_external_stream.md, section 8.2). An event starts with a byte of 0 and the number of its schema.
 *
 * <p>The reader for each schema number is made once, from the schema fetched the first time an event with that number is
 * decoded, and used for every later event with it: making a reader means working out how the writer's schema maps onto
 * this program's, which is far more work than decoding one event. A schema whose fetch failed is fetched again for the
 * next event with its number. One thread at a time decodes with a decoder.
 */
public final class EventDecoder {

    private static final int PREFIX_SIZE = 1 + Integer.BYTES;

    private final Schema readerSchema;
    private final WriterSchemas writerSchemas;
    private final Map<Integer, GenericDatumReader<GenericRecord>> readers = new HashMap<>();
    private BinaryDecoder input;

    /**
     * @param readerSchema  the text of the schema this program was built with
     * @param writerSchemas finds the schema each event was written with
     */
    public EventDecoder(String readerSchema, WriterSchemas writerSchemas) {
        this.readerSchema = new Schema.Parser().parse(readerSchema);
        this.writerSchemas = writerSchemas;
    }

    /**
     * @param payload the event as it was stored
     * @return the event
     * @throws IOException               if its schema could not be fetched, which may be put right by trying again
     * @throws UndecodableEventException if it can never be decoded
     */
    public GenericRecord decode(byte[] payload) throws IOException, UndecodableEventException {
        if (payload == null || payload.length < PREFIX_SIZE || payload[0] != 0) {
            throw new UndecodableEventException("it does not start with a byte of 0 and the number of a schema");
        }
        final int number = ByteBuffer.wrap(payload, 1, Integer.BYTES).getInt();
        GenericDatumReader<GenericRecord> reader = readers.get(number);
        if (reader == null) {
            reader = new GenericDatumReader<>(writerSchemas.schemaNumbered(number), readerSchema);
            readers.put(number, reader);
        }
        input = DecoderFactory.get().binaryDecoder(payload, PREFIX_SIZE, payload.length - PREFIX_SIZE, input);
        try {
            final GenericRecord event = reader.read(null, input);
            if (!input.isEnd()) {
                throw new UndecodableEventException("there are bytes left after the event");
            }
            return event;
        } catch (final IOException | AvroRuntimeException | IndexOutOfBoundsException exception) {
            throw new UndecodableEventException("it does not match its schema: " + exception, exception);
        }
    }
}

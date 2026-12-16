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

/**
 * Decodes an event with the schema it was written with, and turns it into the schema this program was built with
 * (docs/pubsub/oar_external_stream.md, section 8.2). An event starts with a byte of 0 and the number of its schema.
 */
public final class EventDecoder {

    private static final int PREFIX_SIZE = 1 + Integer.BYTES;

    private final Schema readerSchema;
    private final WriterSchemas writerSchemas;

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
        final Schema writerSchema = writerSchemas.schemaNumbered(ByteBuffer.wrap(payload, 1, Integer.BYTES).getInt());
        final BinaryDecoder decoder = DecoderFactory.get().binaryDecoder(payload, PREFIX_SIZE, payload.length - PREFIX_SIZE, null);
        try {
            final GenericRecord event = new GenericDatumReader<GenericRecord>(writerSchema, readerSchema).read(null, decoder);
            if (!decoder.isEnd()) {
                throw new UndecodableEventException("there are bytes left after the event");
            }
            return event;
        } catch (final IOException | AvroRuntimeException | IndexOutOfBoundsException exception) {
            throw new UndecodableEventException("it does not match its schema: " + exception, exception);
        }
    }
}

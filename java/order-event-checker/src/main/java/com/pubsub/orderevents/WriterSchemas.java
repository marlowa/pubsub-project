// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

package com.pubsub.orderevents;

import org.apache.avro.Schema;

import java.io.IOException;

/** Finds the schema an event was written with, from the number the event carries. */
@FunctionalInterface
public interface WriterSchemas {

    /**
     * @param number the schema registry's number for the schema
     * @return the schema
     * @throws IOException               if the registry could not be asked, which may be put right by trying again
     * @throws UndecodableEventException if the registry holds no such schema
     */
    Schema schemaNumbered(int number) throws IOException, UndecodableEventException;
}

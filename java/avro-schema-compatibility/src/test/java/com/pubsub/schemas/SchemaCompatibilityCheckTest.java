// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

package com.pubsub.schemas;

import org.apache.avro.Schema;
import org.junit.jupiter.api.Test;

import java.util.LinkedHashMap;
import java.util.List;
import java.util.Map;

import static org.junit.jupiter.api.Assertions.assertEquals;
import static org.junit.jupiter.api.Assertions.assertTrue;

class SchemaCompatibilityCheckTest {

    private static final String ORDER_ID = "{\"name\": \"order_id\", \"type\": \"string\"}";
    private static final String KIND =
            "{\"name\": \"kind\", \"type\": {\"type\": \"enum\", \"name\": \"Kind\", \"symbols\": [%s], \"default\": \"Unknown\"}}";
    private static final String OLD_KIND = String.format(KIND, "\"Unknown\", \"Added\"");

    private static Schema event(String... fields) {
        return SchemaCompatibilityCheck.parse("{\"type\": \"record\", \"name\": \"Event\", \"fields\": [" + String.join(", ", fields) + "]}");
    }

    private static List<String> problems(Schema declared, Schema... released) {
        final Map<String, Schema> versions = new LinkedHashMap<>();
        for (final Schema schema : released) {
            versions.put("v" + (versions.size() + 1), schema);
        }
        return SchemaCompatibilityCheck.problems(declared, versions);
    }

    @Test
    void theFirstVersionHasNothingToDisagreeWith() {
        assertEquals(List.of(), problems(event(ORDER_ID, OLD_KIND)));
    }

    @Test
    void anOptionalFieldAndASymbolMayBeAdded() {
        final Schema added = event(ORDER_ID, String.format(KIND, "\"Unknown\", \"Added\", \"Filled\""),
                "{\"name\": \"text\", \"type\": [\"null\", \"string\"], \"default\": null}");
        assertEquals(List.of(), problems(added, event(ORDER_ID, OLD_KIND)));
    }

    @Test
    void aNewFieldWithNoDefaultStopsTheNewVersionReadingOldEvents() {
        final List<String> found = problems(event(ORDER_ID, "{\"name\": \"text\", \"type\": \"string\"}"), event(ORDER_ID));
        assertEquals(1, found.size());
        assertTrue(found.get(0).startsWith("a program built with the new version cannot read events written with v1: READER_FIELD_MISSING_DEFAULT_VALUE"),
                found.get(0));
    }

    @Test
    void removingAFieldWithNoDefaultStopsTheOldVersionReadingNewEvents() {
        final List<String> found = problems(event(OLD_KIND), event(ORDER_ID, OLD_KIND));
        assertEquals(1, found.size());
        assertTrue(found.get(0).startsWith("a program built with v1 cannot read events written with the new version"), found.get(0));
    }

    @Test
    void aChangedTypeIsFoundInBothDirections() {
        assertEquals(2, problems(event("{\"name\": \"order_id\", \"type\": \"int\"}"), event(ORDER_ID)).size());
    }

    @Test
    void everyReleasedVersionIsComparedAndNotOnlyTheLast() {
        // Version 2 gave the field a default. Version 1 has none, so only version 1 cannot read an event without the field.
        final Schema second = event(OLD_KIND, "{\"name\": \"order_id\", \"type\": \"string\", \"default\": \"\"}");
        final List<String> found = problems(event(OLD_KIND), event(OLD_KIND, ORDER_ID), second);
        assertEquals(1, found.size());
        assertTrue(found.get(0).contains("built with v1"), found.get(0));
    }
}

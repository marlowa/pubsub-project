// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

package com.pubsub.schemas;

import org.apache.avro.AvroRuntimeException;
import org.apache.avro.Schema;
import org.apache.avro.SchemaCompatibility;
import org.apache.avro.SchemaCompatibility.Incompatibility;

import java.io.IOException;
import java.nio.file.Files;
import java.nio.file.Path;
import java.util.ArrayList;
import java.util.LinkedHashMap;
import java.util.List;
import java.util.Map;

/**
 * Checks a schema against every released version of it by Avro's own rules, in both directions: a program built with either must be
 * able to read an event written with the other. Avro calls this fully transitive compatibility
 * (docs/pubsub/oar_external_stream.md, section 6.2).
 *
 * <p>The build runs it through python/tools/schema_checks/check_released_schemas.py. It is not installed.
 */
public final class SchemaCompatibilityCheck {

    private static final int INCOMPATIBLE = 1;
    private static final int BAD_ARGUMENTS = 2;

    private SchemaCompatibilityCheck() {
    }

    /** Parses one schema. Each needs a parser of its own, because a parser refuses a second definition of the same name. */
    public static Schema parse(String text) {
        return new Schema.Parser().parse(text);
    }

    /**
     * Every reason why a program built with one of the schemas could not read an event written with another; empty if there is none.
     *
     * @param declared         the schema of the new version
     * @param releasedVersions the schema of each released version, by the name of the file it came from
     */
    public static List<String> problems(Schema declared, Map<String, Schema> releasedVersions) {
        final List<String> problems = new ArrayList<>();
        for (final Map.Entry<String, Schema> released : releasedVersions.entrySet()) {
            for (final Incompatibility found : incompatibilities(declared, released.getValue())) {
                problems.add("a program built with the new version cannot read events written with " + released.getKey() + ": " + describe(found));
            }
            for (final Incompatibility found : incompatibilities(released.getValue(), declared)) {
                problems.add("a program built with " + released.getKey() + " cannot read events written with the new version: " + describe(found));
            }
        }
        return problems;
    }

    private static List<Incompatibility> incompatibilities(Schema reader, Schema writer) {
        return SchemaCompatibility.checkReaderWriterCompatibility(reader, writer).getResult().getIncompatibilities();
    }

    private static String describe(Incompatibility found) {
        return found.getType() + " at " + found.getLocation() + ": " + found.getMessage();
    }

    /** The declared schema's file comes first, and then those of the released versions, of which there may be none. */
    public static void main(String[] arguments) {
        if (arguments.length == 0 || "--help".equals(arguments[0])) {
            System.out.println("usage: SchemaCompatibilityCheck <declared.avsc> [<released.avsc> ...]");
            System.exit(arguments.length == 0 ? BAD_ARGUMENTS : 0);
        }
        try {
            final Schema declared = parse(Files.readString(Path.of(arguments[0])));
            final Map<String, Schema> releasedVersions = new LinkedHashMap<>();
            for (int index = 1; index < arguments.length; ++index) {
                final Path path = Path.of(arguments[index]);
                releasedVersions.put(path.toString(), parse(Files.readString(path)));
            }
            final List<String> problems = problems(declared, releasedVersions);
            for (final String problem : problems) {
                System.err.println("error: " + declared.getName() + ": " + problem);
            }
            if (!problems.isEmpty()) {
                System.exit(INCOMPATIBLE);
            }
            System.out.println(declared.getName() + ": compatible in both directions with each of " + releasedVersions.size() + " released version(s)");
        } catch (final IOException | AvroRuntimeException exception) {
            System.err.println("error: " + exception);
            System.exit(BAD_ARGUMENTS);
        }
    }
}

// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

package com.pubsub.orderevents;

import java.io.File;
import java.io.IOException;
import java.nio.file.Files;
import java.nio.file.Path;
import java.security.GeneralSecurityException;
import java.time.Duration;
import java.util.ArrayList;
import java.util.List;

/**
 * Reads the events the order activity recorder has published to Kafka, as any consumer outside the venue would, and reports every event
 * that is missing, out of order or different from an earlier copy of itself (docs/pubsub/oar_external_stream.md, section 11).
 *
 * <p>The exit status is 0 if there was no problem, 1 if there was, and 2 if the checker could not do its work.
 */
public final class OrderEventChecker {

    private static final int PROBLEMS = 1;
    private static final int COULD_NOT_CHECK = 2;
    private static final int REQUIRED_ARGUMENTS = 3;
    private static final int ARGUMENTS_WITH_EXPECTED = 5;
    private static final String USAGE = """
            usage: OrderEventChecker <configuration.toml> <schema.avsc> <idle seconds> [<trading day> <file of ExecIDs>]

            Reads until nothing has come for that many seconds. The file holds one ExecID to a line, each of an execution report of that
            trading day that has to have an event.""";

    private OrderEventChecker() {
    }

    public static void main(String[] arguments) {
        if (arguments.length == 1 && "--help".equals(arguments[0])) {
            System.out.println(USAGE);
            return;
        }
        if (arguments.length != REQUIRED_ARGUMENTS && arguments.length != ARGUMENTS_WITH_EXPECTED) {
            System.err.println(USAGE);
            System.exit(COULD_NOT_CHECK);
        }
        try {
            System.exit(check(arguments) ? 0 : PROBLEMS);
        } catch (final InterruptedException exception) {
            Thread.currentThread().interrupt();
            System.exit(COULD_NOT_CHECK);
        } catch (final IOException | GeneralSecurityException | RuntimeException exception) {
            System.err.println("error: " + exception);
            System.exit(COULD_NOT_CHECK);
        }
    }

    private static boolean check(String[] arguments) throws IOException, GeneralSecurityException, InterruptedException {
        final CheckerConfiguration configuration = CheckerConfiguration.load(new File(arguments[0]), System.getenv());
        final Duration idle = Duration.ofSeconds(Long.parseLong(arguments[2]));
        final EventDecoder decoder = new EventDecoder(Files.readString(Path.of(arguments[1])), new RegistryClient(configuration.kafka().registry()));
        final ExpectedEvents expected = arguments.length == ARGUMENTS_WITH_EXPECTED
                ? new ExpectedEvents(Integer.parseInt(arguments[3]), Files.readAllLines(Path.of(arguments[4])))
                : new ExpectedEvents(0, List.of());
        final List<String> problems = new ArrayList<>();
        long setAside = 0;
        for (final String topic : configuration.kafka().topics()) {
            final StreamCheck check = new StreamCheck();
            try (TopicReader reader = new TopicReader(configuration, topic, decoder, check, expected)) {
                reader.readUntilIdle(idle);
                setAside += reader.setAside();
            }
            problems.addAll(check.problems());
            System.out.println(topic + ": " + check.newEvents() + " events, " + check.repeats() + " repeats");
        }
        problems.addAll(expected.problems());
        for (final String problem : problems) {
            System.err.println("problem: " + problem);
        }
        System.out.println("problems: " + (problems.size() + setAside));
        return problems.isEmpty() && setAside == 0;
    }
}

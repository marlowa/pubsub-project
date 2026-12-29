// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

package com.pubsub.orderevents;

import org.apache.kafka.clients.consumer.ConsumerRecord;
import org.apache.kafka.clients.consumer.KafkaConsumer;
import org.apache.kafka.common.KafkaException;
import org.apache.kafka.common.TopicPartition;
import org.apache.kafka.common.errors.TimeoutException;
import org.apache.kafka.common.serialization.ByteArrayDeserializer;
import org.slf4j.Logger;
import org.slf4j.LoggerFactory;

import java.io.File;
import java.io.IOException;
import java.nio.file.Files;
import java.nio.file.Path;
import java.security.GeneralSecurityException;
import java.time.Duration;
import java.util.HashMap;
import java.util.List;
import java.util.Map;
import java.util.concurrent.atomic.AtomicReference;

/**
 * Shows the orders of the latest trading day on a web page, from the events the order activity recorder publishes to Kafka. It lets a
 * person see that the recorder is working (docs/pubsub/oar_external_stream.md, section 11).
 *
 * <p>It keeps nothing. Each time it starts it reads the topic's last events again, so it saves no position, and it sets no event aside:
 * one that it cannot decode is counted, and the page says so.
 */
public final class OrderViewer {

    private static final Logger LOG = LoggerFactory.getLogger(OrderViewer.class);
    private static final Duration POLL_TIME = Duration.ofMillis(200);
    private static final Duration ANSWER_TIME = Duration.ofSeconds(2);
    private static final long CHECK_EVERY = Duration.ofSeconds(2).toNanos();
    private static final long SHOW_EVERY = Duration.ofMillis(500).toNanos();
    private static final long RETRY_MILLISECONDS = 1000;

    private final ViewerConfiguration configuration;
    private final TopicPartition partition;
    private final EventDecoder decoder;
    private final OrderBook book;
    private final AtomicReference<ViewerSnapshot> latest;
    private String problem = "";
    private long end;
    private long next;
    private long earlierEventsLeft;
    private long eventsNotDecoded;
    private String lastNotDecoded = "";
    private long shownAt;

    OrderViewer(ViewerConfiguration configuration, EventDecoder decoder, AtomicReference<ViewerSnapshot> latest) {
        this.configuration = configuration;
        this.partition = new TopicPartition(configuration.kafka().topics().get(0), 0);
        this.decoder = decoder;
        this.book = new OrderBook(configuration.ordersKept());
        this.latest = latest;
        show();
    }

    /**
     * What the consumer is told, given how to connect.
     *
     * <p>Kafka keeps its answer until it has a good many events for this program, or a quarter of a second has passed. Otherwise it
     * answers as soon as it has one event, and when orders arrive steadily this program asks once for each event, which costs more
     * processor time than everything else it does with the event. The page changes only every half second.
     */
    static Map<String, Object> consumerProperties(Map<String, Object> connection) {
        final Map<String, Object> properties = new HashMap<>(connection);
        properties.put("fetch.min.bytes", 524_288);
        properties.put("fetch.max.wait.ms", 250);
        properties.put("enable.auto.commit", "false");
        // If the topic has been emptied, or the events at the position have been removed by age.
        properties.put("auto.offset.reset", "earliest");
        return properties;
    }

    /** Reads events until the thread is interrupted. Throws KafkaException if Kafka refuses this program's user. */
    void run() throws InterruptedException {
        final Map<String, Object> properties = consumerProperties(configuration.kafka().connection());
        try (KafkaConsumer<byte[], byte[]> consumer = new KafkaConsumer<>(properties, new ByteArrayDeserializer(), new ByteArrayDeserializer())) {
            consumer.assign(List.of(partition));
            while (!seekToStart(consumer)) {
                Thread.sleep(RETRY_MILLISECONDS);
            }
            long checkedAt = System.nanoTime();
            while (!Thread.currentThread().isInterrupted()) {
                for (final ConsumerRecord<byte[], byte[]> record : consumer.poll(POLL_TIME).records(partition)) {
                    take(record);
                    next = record.offset() + 1;
                    showIfDue();
                }
                if (System.nanoTime() - checkedAt > CHECK_EVERY) {
                    findEnd(consumer);
                    checkedAt = System.nanoTime();
                }
                showIfDue();
            }
        }
    }

    private boolean seekToStart(KafkaConsumer<byte[], byte[]> consumer) {
        if (!findEnd(consumer)) {
            show();
            return false;
        }
        try {
            final long beginning = consumer.beginningOffsets(List.of(partition), ANSWER_TIME).get(partition);
            next = Math.max(beginning, end - configuration.eventsReadAtStart());
            earlierEventsLeft = next - beginning;
            consumer.seek(partition, next);
            return true;
        } catch (final TimeoutException exception) {
            return false;
        }
    }

    /** Asks Kafka where the topic ends, which also shows whether Kafka can be reached. Returns whether it can. */
    private boolean findEnd(KafkaConsumer<byte[], byte[]> consumer) {
        try {
            end = consumer.endOffsets(List.of(partition), ANSWER_TIME).get(partition);
            setProblem("");
            return true;
        } catch (final TimeoutException exception) {
            setProblem("Kafka does not answer. The orders shown are those read before");
            return false;
        }
    }

    private void take(ConsumerRecord<byte[], byte[]> record) throws InterruptedException {
        while (true) {
            try {
                final EventIdentity identity = EventHeaders.identityOf(record);
                final var event = decoder.decode(record.value());
                EventHeaders.requireSameIdentity(identity, event);
                book.accept(identity, event);
                setProblem("");
                return;
            } catch (final UndecodableEventException exception) {
                ++eventsNotDecoded;
                lastNotDecoded = exception.getMessage();
                LOG.error("the event at offset {} of {} cannot be decoded: {}", record.offset(), record.topic(), lastNotDecoded);
                return;
            } catch (final IOException exception) {
                // The event may be good. Nothing after it is read until the registry has answered.
                setProblem("The schema registry cannot be asked how to decode an event: " + exception.getMessage());
                show();
                Thread.sleep(RETRY_MILLISECONDS);
            }
        }
    }

    /** Sets what the page says is wrong, or an empty text. A change is logged, and a problem that goes on is not logged again. */
    private void setProblem(String now) {
        if (now.equals(problem)) {
            return;
        }
        if (now.isEmpty()) {
            LOG.info("events are being read again, after: {}", problem);
        } else {
            LOG.warn("{}", now);
        }
        problem = now;
    }

    private void showIfDue() {
        if (System.nanoTime() - shownAt > SHOW_EVERY) {
            show();
        }
    }

    private void show() {
        latest.set(new ViewerSnapshot(partition.topic(), problem, book.tradingDay(), book.counts(), book.repeats(), eventsNotDecoded, lastNotDecoded,
                Math.max(0, end - next), earlierEventsLeft, book.ordersDropped(), book.latestFirst()));
        shownAt = System.nanoTime();
    }

    public static void main(String[] arguments) {
        // Otherwise Java would write what ended a thread, this one included, to the console.
        Thread.setDefaultUncaughtExceptionHandler((thread, reason) -> LOG.error("thread {} ended unexpectedly", thread.getName(), reason));
        if (arguments.length != 1) {
            LOG.error("the order viewer is given one argument, its configuration file, and was given {}", arguments.length);
            System.exit(2);
        }
        try {
            final ViewerConfiguration configuration = ViewerConfiguration.load(new File(arguments[0]), System.getenv());
            final EventDecoder decoder = new EventDecoder(Files.readString(Path.of(configuration.schemaFile())),
                    new RegistryClient(configuration.kafka().registry()));
            final AtomicReference<ViewerSnapshot> latest = new AtomicReference<>();
            final OrderViewer viewer = new OrderViewer(configuration, decoder, latest);
            try (OrderPage page = new OrderPage(configuration.listenHost(), configuration.listenPort(), latest::get)) {
                LOG.info("the orders of topic {} are shown at http://{}:{}/", configuration.kafka().topics().get(0), configuration.listenHost(), page.port());
                viewer.run();
            }
        } catch (final InterruptedException exception) {
            Thread.currentThread().interrupt();
        } catch (final IOException | GeneralSecurityException | IllegalArgumentException | KafkaException exception) {
            LOG.error("the order viewer cannot run", exception);
            System.exit(1);
        }
    }
}

// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

package com.pubsub.orderevents;

import org.apache.avro.generic.GenericRecord;
import org.apache.kafka.clients.consumer.ConsumerRecord;
import org.apache.kafka.clients.consumer.KafkaConsumer;
import org.apache.kafka.clients.consumer.OffsetAndMetadata;
import org.apache.kafka.clients.producer.KafkaProducer;
import org.apache.kafka.clients.producer.ProducerRecord;
import org.apache.kafka.common.TopicPartition;
import org.apache.kafka.common.header.Header;
import org.apache.kafka.common.serialization.ByteArrayDeserializer;
import org.apache.kafka.common.serialization.ByteArraySerializer;

import java.io.IOException;
import java.nio.charset.StandardCharsets;
import java.time.Duration;
import java.util.ArrayList;
import java.util.Base64;
import java.util.HashMap;
import java.util.HashSet;
import java.util.List;
import java.util.Map;
import java.util.Set;
import java.util.concurrent.ExecutionException;

/**
 * Reads one topic as a consumer should (docs/pubsub/oar_external_stream.md, section 11), and checks what it reads.
 *
 * <p>How far it has read is saved in Kafka only after the events up to there have been checked, or copied to the topic for events that
 * could not be processed. The identity of the last event is saved with it, so that the next run can recognise a repeat.
 *
 * <p>After an event that cannot be processed, the later events of the same order must not be processed either. Which order it was about
 * cannot be read from such an event, but its key is the order's symbol, so every later event of that symbol is set aside with it. That
 * lasts until the next trading day, when every order is a new one.
 */
public final class TopicReader implements AutoCloseable {

    private static final Duration POLL_TIME = Duration.ofMillis(500);
    private static final long RETRY_MILLISECONDS = 1000;

    private final CheckerConfiguration configuration;
    private final TopicPartition partition;
    private final EventDecoder decoder;
    private final StreamCheck check;
    private final ExpectedEvents expected;
    private final KafkaConsumer<byte[], byte[]> consumer;
    private final KafkaProducer<byte[], byte[]> deadLetters;
    private final Set<String> symbolsSetAside = new HashSet<>();
    private int latestDay;
    private long setAside;

    public TopicReader(CheckerConfiguration configuration, String topic, EventDecoder decoder, StreamCheck check, ExpectedEvents expected) {
        this.configuration = configuration;
        this.partition = new TopicPartition(topic, 0);
        this.decoder = decoder;
        this.check = check;
        this.expected = expected;
        final Map<String, Object> reading = connection(configuration, configuration.username(), configuration.password());
        reading.put("group.id", configuration.consumerName());
        reading.put("enable.auto.commit", "false");
        reading.put("auto.offset.reset", configuration.startAtOldest() ? "earliest" : "latest");
        this.consumer = new KafkaConsumer<>(reading, new ByteArrayDeserializer(), new ByteArrayDeserializer());
        final Map<String, Object> writing = connection(configuration, configuration.username(), configuration.password());
        writing.put("acks", "all");
        this.deadLetters = new KafkaProducer<>(writing, new ByteArraySerializer(), new ByteArraySerializer());
        // A topic has one partition, and the checker is its only reader under this name, so Kafka need not share the topic out.
        consumer.assign(List.of(partition));
        final OffsetAndMetadata saved = consumer.committed(Set.of(partition)).get(partition);
        if (saved != null && !saved.metadata().isEmpty()) {
            restore(saved.metadata());
        }
    }

    /**
     * Reads until nothing has come for a while, or every event expected has come and nothing more follows.
     *
     * @param idle how long nothing has to come
     */
    public void readUntilIdle(Duration idle) throws IOException, InterruptedException {
        long lastEvent = System.nanoTime();
        while (System.nanoTime() - lastEvent < idle.toNanos()) {
            final List<ConsumerRecord<byte[], byte[]>> records = consumer.poll(POLL_TIME).records(partition);
            for (final ConsumerRecord<byte[], byte[]> record : records) {
                process(record);
            }
            if (!records.isEmpty()) {
                save(records.get(records.size() - 1).offset() + 1);
                lastEvent = System.nanoTime();
            }
        }
    }

    /** How many events could not be decoded, and were copied to the topic for such events. */
    public long setAside() {
        return setAside;
    }

    @Override
    public void close() {
        consumer.close();
        deadLetters.close();
    }

    private void process(ConsumerRecord<byte[], byte[]> record) throws IOException, InterruptedException {
        while (true) {
            try {
                final EventIdentity identity = identityOf(record);
                // Before the event is decoded, because it may be the first of its day and impossible to decode.
                if (identity.tradingDay() > latestDay) {
                    latestDay = identity.tradingDay();
                    symbolsSetAside.clear();
                }
                final GenericRecord event = decoder.decode(record.value());
                final EventIdentity inside = new EventIdentity(event.get("producer_id").toString(), (Integer) event.get("trading_day"), (Long) event.get("seq_no"));
                if (!inside.equals(identity)) {
                    throw new UndecodableEventException("its headers say it is " + identity + ", and it says it is " + inside);
                }
                final StreamCheck.Outcome outcome = check.accept(identity, record.value());
                if (outcome != StreamCheck.Outcome.REPEAT && symbolsSetAside.contains(symbolOf(record))) {
                    setAside(record);
                }
                if (outcome == StreamCheck.Outcome.NEW) {
                    expected.seen(identity.tradingDay(), event.get("exec_id").toString());
                }
                return;
            } catch (final UndecodableEventException exception) {
                System.err.println("problem: the event at offset " + record.offset() + " of " + record.topic() + " cannot be processed: "
                        + exception.getMessage());
                setAside(record);
                symbolsSetAside.add(symbolOf(record));
                return;
            } catch (final IOException exception) {
                // The event may be good, so it is tried again and not set aside.
                System.err.println("trying again: " + exception.getMessage());
                Thread.sleep(RETRY_MILLISECONDS);
            }
        }
    }

    /** Copies an event unchanged to the topic for events that could not be processed, and waits until Kafka has stored it. */
    private void setAside(ConsumerRecord<byte[], byte[]> record) throws IOException, InterruptedException {
        try {
            deadLetters.send(new ProducerRecord<>(configuration.deadLetterTopic(record.topic()), null, record.key(), record.value(), record.headers())).get();
            ++setAside;
        } catch (final ExecutionException exception) {
            throw new IOException("an event that cannot be processed could not be set aside", exception);
        }
    }

    /**
     * Saves the position in Kafka and, as the text Kafka keeps with it, what the next run has to know: a line for the last event of each
     * producer, and a line for each symbol whose events are being set aside. Kafka refuses a text of more than 4096 bytes, and the
     * checker then stops.
     */
    private void save(long nextOffset) {
        final List<String> lines = new ArrayList<>();
        for (final EventIdentity last : check.lastEvents()) {
            lines.add("last " + last.tradingDay() + " " + last.seqNo() + " " + last.producerIdentity());
        }
        for (final String symbol : symbolsSetAside) {
            lines.add("aside " + symbol);
        }
        consumer.commitSync(Map.of(partition, new OffsetAndMetadata(nextOffset, String.join("\n", lines))));
    }

    private void restore(String saved) {
        for (final String line : saved.split("\n")) {
            final String[] parts = line.split(" ", 4);
            if ("last".equals(parts[0])) {
                final EventIdentity last = new EventIdentity(parts[3], Integer.parseInt(parts[1]), Long.parseLong(parts[2]));
                check.resumeAfter(last);
                latestDay = Math.max(latestDay, last.tradingDay());
            } else {
                symbolsSetAside.add(parts[1]);
            }
        }
    }

    /** The event's key, which is its symbol, in a form that has no spaces or line ends. An event of the recorder always has one. */
    private static String symbolOf(ConsumerRecord<byte[], byte[]> record) {
        return Base64.getEncoder().encodeToString(record.key() == null ? new byte[0] : record.key());
    }

    private static EventIdentity identityOf(ConsumerRecord<byte[], byte[]> record) throws UndecodableEventException {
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

    /** The settings that connect a user to Kafka, for a Kafka client to which others are added. */
    static Map<String, Object> connection(CheckerConfiguration configuration, String username, String password) {
        final Map<String, Object> properties = new HashMap<>();
        properties.put("bootstrap.servers", String.join(",", configuration.bootstrapServers()));
        properties.put("security.protocol", "SASL_SSL");
        properties.put("ssl.truststore.type", "PEM");
        properties.put("ssl.truststore.location", configuration.trustedCertificatesFile());
        properties.put("sasl.mechanism", "SCRAM-SHA-512");
        properties.put("sasl.jaas.config", "org.apache.kafka.common.security.scram.ScramLoginModule required username=\"" + quoted(username)
                + "\" password=\"" + quoted(password) + "\";");
        return properties;
    }

    private static String quoted(String value) {
        return value.replace("\\", "\\\\").replace("\"", "\\\"");
    }
}

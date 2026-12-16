// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

package com.pubsub.orderevents;

import org.apache.avro.Schema;
import org.apache.avro.generic.GenericData;
import org.apache.avro.generic.GenericDatumWriter;
import org.apache.avro.generic.GenericRecord;
import org.apache.avro.io.BinaryEncoder;
import org.apache.avro.io.EncoderFactory;
import org.apache.kafka.clients.consumer.ConsumerRecord;
import org.apache.kafka.clients.consumer.KafkaConsumer;
import org.apache.kafka.clients.producer.KafkaProducer;
import org.apache.kafka.clients.producer.ProducerRecord;
import org.apache.kafka.common.TopicPartition;
import org.apache.kafka.common.errors.TopicAuthorizationException;
import org.apache.kafka.common.serialization.ByteArrayDeserializer;
import org.apache.kafka.common.serialization.ByteArraySerializer;
import org.junit.jupiter.api.AfterEach;
import org.junit.jupiter.api.BeforeEach;
import org.junit.jupiter.api.Test;
import org.junit.jupiter.api.condition.EnabledIfEnvironmentVariable;

import java.io.ByteArrayOutputStream;
import java.io.DataOutputStream;
import java.io.File;
import java.io.IOException;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.nio.file.Path;
import java.time.Duration;
import java.util.ArrayList;
import java.util.List;
import java.util.Map;
import java.util.concurrent.ExecutionException;
import java.util.concurrent.atomic.AtomicInteger;

import static org.junit.jupiter.api.Assertions.assertArrayEquals;
import static org.junit.jupiter.api.Assertions.assertEquals;
import static org.junit.jupiter.api.Assertions.assertInstanceOf;
import static org.junit.jupiter.api.Assertions.assertThrows;

/**
 * Gives the checker streams of events through a real Kafka, some of them wrong. scripts/order_event_checker_test.py sets up Kafka and
 * the schema registry, as a deployment does, and runs this. The build does not, because it has no Kafka.
 *
 * <p>Every test uses a trading day later than those before it, because all of them share one topic and one saved position.
 */
@EnabledIfEnvironmentVariable(named = "PUBSUB_CHECKER_TEST_CONFIGURATION", matches = ".+")
class TopicReaderKafkaTest {

    private static final Duration IDLE = Duration.ofSeconds(3);
    private static final AtomicInteger NEXT_DAY = new AtomicInteger(20270101);
    private static final int SCHEMA_NUMBER = 1;

    private final int day = NEXT_DAY.getAndAdd(2);
    private CheckerConfiguration configuration;
    private String schemaText;
    private String topic;
    private KafkaProducer<byte[], byte[]> recorder;

    /** What one run of the checker found. */
    private record Findings(StreamCheck check, ExpectedEvents expected, long setAside) {
    }

    @BeforeEach
    void connect() throws IOException {
        configuration = CheckerConfiguration.load(new File(System.getenv("PUBSUB_CHECKER_TEST_CONFIGURATION")), System.getenv());
        schemaText = Files.readString(Path.of(System.getenv("PUBSUB_CHECKER_TEST_SCHEMA")));
        topic = configuration.kafka().topics().get(0);
        final Map<String, Object> properties = connection("oar", "PUBSUB_OAR_KAFKA_PASSWORD");
        properties.put("compression.type", "lz4");
        recorder = new KafkaProducer<>(properties, new ByteArraySerializer(), new ByteArraySerializer());
    }

    @AfterEach
    void disconnect() {
        recorder.close();
    }

    private Map<String, Object> connection(String user, String passwordVariable) {
        return configuration.kafka().connection(user, System.getenv(passwordVariable));
    }

    private static Object anyValue(Schema schema) {
        return switch (schema.getType()) {
            case STRING -> "text";
            case INT -> 0;
            case LONG -> 0L;
            case BOOLEAN -> false;
            case ENUM -> new GenericData.EnumSymbol(schema, schema.getEnumSymbols().get(0));
            case ARRAY -> List.of();
            case UNION -> null;
            default -> throw new IllegalArgumentException("a field of type " + schema.getType());
        };
    }

    private byte[] payload(int tradingDay, long seqNo, String symbol, String orderId) throws IOException {
        final Schema schema = new Schema.Parser().parse(schemaText);
        final GenericRecord event = new GenericData.Record(schema);
        for (final Schema.Field field : schema.getFields()) {
            event.put(field.name(), anyValue(field.schema()));
        }
        event.put("producer_id", "test venue");
        event.put("trading_day", tradingDay);
        event.put("seq_no", seqNo);
        event.put("symbol", symbol);
        event.put("order_id", orderId);
        event.put("exec_id", "E" + seqNo);
        final ByteArrayOutputStream bytes = new ByteArrayOutputStream();
        final DataOutputStream prefix = new DataOutputStream(bytes);
        prefix.writeByte(0);
        prefix.writeInt(SCHEMA_NUMBER);
        final BinaryEncoder encoder = EncoderFactory.get().binaryEncoder(bytes, null);
        new GenericDatumWriter<GenericRecord>(schema).write(event, encoder);
        encoder.flush();
        return bytes.toByteArray();
    }

    private void publish(int tradingDay, long seqNo, String symbol, byte[] payload) throws ExecutionException, InterruptedException {
        final ProducerRecord<byte[], byte[]> record = new ProducerRecord<>(topic, symbol.getBytes(StandardCharsets.UTF_8), payload);
        record.headers().add("trading_day", Integer.toString(tradingDay).getBytes(StandardCharsets.UTF_8));
        record.headers().add("seq_no", Long.toString(seqNo).getBytes(StandardCharsets.UTF_8));
        record.headers().add("producer_identity", "test venue".getBytes(StandardCharsets.UTF_8));
        recorder.send(record).get();
    }

    private void publish(long... seqNos) throws Exception {
        for (final long seqNo : seqNos) {
            publish(day, seqNo, "VOD.L", payload(day, seqNo, "VOD.L", "O" + seqNo));
        }
    }

    private Findings read(WriterSchemas schemas, String... expectedExecIds) throws Exception {
        final StreamCheck check = new StreamCheck();
        final ExpectedEvents expected = new ExpectedEvents(day, List.of(expectedExecIds));
        try (TopicReader reader = new TopicReader(configuration, topic, new EventDecoder(schemaText, schemas), check, expected)) {
            reader.readUntilIdle(IDLE);
            return new Findings(check, expected, reader.setAside());
        }
    }

    private Findings read(String... expectedExecIds) throws Exception {
        return read(new RegistryClient(configuration.kafka().registry()), expectedExecIds);
    }

    private List<ConsumerRecord<byte[], byte[]>> eventsSetAside() {
        final Map<String, Object> properties = connection("administrator", "PUBSUB_KAFKA_ADMINISTRATOR_PASSWORD");
        final TopicPartition partition = new TopicPartition(configuration.deadLetterTopic(topic), 0);
        final List<ConsumerRecord<byte[], byte[]>> found = new ArrayList<>();
        try (KafkaConsumer<byte[], byte[]> consumer = new KafkaConsumer<>(properties, new ByteArrayDeserializer(), new ByteArrayDeserializer())) {
            consumer.assign(List.of(partition));
            consumer.seekToBeginning(List.of(partition));
            final long end = consumer.endOffsets(List.of(partition)).get(partition);
            while (consumer.position(partition) < end) {
                found.addAll(consumer.poll(Duration.ofMillis(200)).records(partition));
            }
        }
        return found;
    }

    @Test
    void aRightStreamIsReadOnceAndTheNextRunStartsAfterIt() throws Exception {
        publish(1, 2, 5, 2, 5, 6);
        final Findings first = read("E1", "E2", "E5", "E6");
        assertEquals(List.of(), first.check().problems());
        assertEquals(List.of(), first.expected().problems());
        assertEquals(4, first.check().newEvents());
        assertEquals(2, first.check().repeats());
        publish(6, 7);
        final Findings second = read("E7");
        assertEquals(List.of(), second.check().problems());
        assertEquals(1, second.check().newEvents());
        assertEquals(1, second.check().repeats());
    }

    @Test
    void aMissingEventIsReported() throws Exception {
        publish(1, 3);
        assertEquals(List.of("there is no event for the execution report E2 of " + day), read("E1", "E2", "E3").expected().problems());
    }

    @Test
    void twoExchangedEventsAreReported() throws Exception {
        publish(1, 3, 2, 4);
        assertEquals(List.of("event test venue " + day + " 2 is out of order: it came for the first time after test venue " + day + " 3"),
                read().check().problems());
    }

    @Test
    void anAlteredRepeatIsReported() throws Exception {
        publish(1);
        publish(day, 1, "VOD.L", payload(day, 1, "VOD.L", "another order"));
        assertEquals(List.of("a repeat of event test venue " + day + " 1 is different from the first copy"), read().check().problems());
    }

    @Test
    void anEventThatCannotBeProcessedIsSetAsideWithTheLaterOnesOfItsSymbol() throws Exception {
        final int before = eventsSetAside().size();
        final byte[] broken = {0, 0, 0, 0, SCHEMA_NUMBER, 42};
        publish(day, 1, "BARC.L", broken);
        publish(day, 2, "BARC.L", payload(day, 2, "BARC.L", "O1"));
        publish(2, 3);
        assertEquals(2, read().setAside());
        // The next run still sets that symbol's events aside, until the next trading day.
        publish(day, 4, "BARC.L", payload(day, 4, "BARC.L", "O1"));
        publish(day + 1, 1, "BARC.L", payload(day + 1, 1, "BARC.L", "O1"));
        final Findings second = read();
        assertEquals(1, second.setAside());
        assertEquals(2, second.check().newEvents());

        final List<ConsumerRecord<byte[], byte[]>> found = eventsSetAside();
        assertEquals(before + 3, found.size());
        final ConsumerRecord<byte[], byte[]> copy = found.get(before);
        assertArrayEquals(broken, copy.value());
        assertArrayEquals("BARC.L".getBytes(StandardCharsets.UTF_8), copy.key());
        assertArrayEquals("1".getBytes(StandardCharsets.UTF_8), copy.headers().lastHeader("seq_no").value());
    }

    @Test
    void aRegistryThatDoesNotAnswerForAWhileLosesNoEvent() throws Exception {
        publish(1, 2);
        final RegistryClient registry = new RegistryClient(configuration.kafka().registry());
        final AtomicInteger refusals = new AtomicInteger(2);
        final Findings findings = read(number -> {
            if (refusals.getAndDecrement() > 0) {
                throw new IOException("no answer");
            }
            return registry.schemaNumbered(number);
        }, "E1", "E2");
        assertEquals(List.of(), findings.expected().problems());
        assertEquals(0, findings.setAside());
    }

    @Test
    void theCheckerMayNotWriteToTheTopicItReads() {
        try (KafkaProducer<byte[], byte[]> producer = new KafkaProducer<>(connection(configuration.kafka().username(), "PUBSUB_CHECKER_KAFKA_PASSWORD"),
                new ByteArraySerializer(), new ByteArraySerializer())) {
            final ExecutionException refusal = assertThrows(ExecutionException.class,
                    () -> producer.send(new ProducerRecord<>(topic, new byte[] {1})).get());
            assertInstanceOf(TopicAuthorizationException.class, refusal.getCause());
        }
    }
}

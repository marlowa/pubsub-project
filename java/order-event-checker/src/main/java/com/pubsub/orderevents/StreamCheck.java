// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

package com.pubsub.orderevents;

import java.security.MessageDigest;
import java.security.NoSuchAlgorithmException;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.HashMap;
import java.util.List;
import java.util.Map;

/**
 * Checks what the order activity recorder promises about the order of its events: that each new event is later than the one before it,
 * and that every repeat is identical to the first copy.
 *
 * <p>An ordinary consumer remembers only the last event that was not a repeat, and discards every event that is not later than it. This
 * one also remembers a digest of every event of the latest trading day, because it has to tell a repeat from an event that arrives for
 * the first time after a later one. An ordinary consumer would discard that event, and lose it.
 *
 * <p>The sequence numbers have gaps, since a refused order has a number and no event. So a missing event cannot be recognised here: see
 * {@link ExpectedEvents}.
 */
public final class StreamCheck {

    /** What a consumer does with an event. */
    public enum Outcome { NEW, REPEAT, WRONG }

    /** What is remembered of one producer's events. */
    private static final class Producer {
        private EventIdentity last;
        /** The last event that an earlier run of this program read, or null. */
        private EventIdentity resumedAfter;
        private final Map<Long, byte[]> digests = new HashMap<>();
    }

    private final Map<String, Producer> producers = new HashMap<>();
    private final List<String> problems = new ArrayList<>();
    private long newEvents;
    private long repeats;

    /**
     * Says where an earlier run of this program got to, before the first event is taken. Nothing is remembered of the events up to
     * there but their order, so a repeat of one of them cannot be compared with its first copy.
     */
    public void resumeAfter(EventIdentity identity) {
        final Producer producer = producers.computeIfAbsent(identity.producerIdentity(), name -> new Producer());
        producer.last = identity;
        producer.resumedAfter = identity;
    }

    /** The last event of each producer that was not a repeat. */
    public List<EventIdentity> lastEvents() {
        return producers.values().stream().map(producer -> producer.last).toList();
    }

    /**
     * Takes the next event of the topic.
     *
     * @param identity the event's identity, from its headers
     * @param payload  the event as it was stored
     * @return what a consumer does with it. WRONG if it broke a promise, which problems() then describes
     */
    public Outcome accept(EventIdentity identity, byte[] payload) {
        final Producer producer = producers.computeIfAbsent(identity.producerIdentity(), name -> new Producer());
        final byte[] digest = digestOf(payload);
        if (producer.last == null || identity.isLaterThan(producer.last)) {
            if (producer.last != null && identity.tradingDay() != producer.last.tradingDay()) {
                producer.digests.clear();
            }
            producer.last = identity;
            producer.digests.put(identity.seqNo(), digest);
            ++newEvents;
            return Outcome.NEW;
        }
        if (identity.tradingDay() != producer.last.tradingDay()) {
            return wrong("event " + identity + " is of an earlier trading day than " + producer.last + ", which came before it");
        }
        final byte[] first = producer.digests.get(identity.seqNo());
        if (first == null && producer.resumedAfter != null && !identity.isLaterThan(producer.resumedAfter)) {
            ++repeats;
            return Outcome.REPEAT;
        }
        if (first == null) {
            return wrong("event " + identity + " is out of order: it came for the first time after " + producer.last);
        }
        if (!Arrays.equals(first, digest)) {
            return wrong("a repeat of event " + identity + " is different from the first copy");
        }
        ++repeats;
        return Outcome.REPEAT;
    }

    /** Every promise that was broken, in the order it was found. */
    public List<String> problems() {
        return List.copyOf(problems);
    }

    /** How many events were not repeats. */
    public long newEvents() {
        return newEvents;
    }

    /** How many events were repeats, identical to the first copy. */
    public long repeats() {
        return repeats;
    }

    private Outcome wrong(String problem) {
        problems.add(problem);
        return Outcome.WRONG;
    }

    private static byte[] digestOf(byte[] payload) {
        try {
            return MessageDigest.getInstance("SHA-256").digest(payload);
        } catch (final NoSuchAlgorithmException exception) {
            throw new IllegalStateException("every Java has SHA-256", exception);
        }
    }
}

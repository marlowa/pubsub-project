// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

package com.pubsub.orderevents;

import org.apache.avro.Schema;
import org.apache.avro.generic.GenericRecord;

import java.util.ArrayList;
import java.util.Collections;
import java.util.Iterator;
import java.util.LinkedHashMap;
import java.util.List;
import java.util.Map;

/**
 * The orders of the latest trading day, put together from their events.
 *
 * <p>A day can have tens of millions of orders, so only the ones that changed most recently are kept, up to a limit. The counts are of
 * every event read. One thread uses it; other threads are given the lists it makes, which never change.
 */
public final class OrderBook {

    /** One thing that happened to an order. */
    public record Step(String what, long seqNo, String execId, long timeNs) {
    }

    /**
     * An order as its events so far describe it.
     *
     * @param clOrdId the member's identifier for the order
     * @param state   the kind of its last event
     * @param fields  every field that any of its events gave a value, as the last one to do so gave it
     * @param steps   each of its events, the first one first
     */
    public record Order(String orderId, String clOrdId, String state, Map<String, String> fields, List<Step> steps) {
        public Order {
            fields = Collections.unmodifiableMap(new LinkedHashMap<>(fields));
            steps = List.copyOf(steps);
        }
    }

    /** An order as this class keeps it. Each event is added to it in place, so that an event does not copy those before it. */
    private static final class GatheredOrder {
        private final String orderId;
        private final Map<String, String> fields = new LinkedHashMap<>();
        private final List<Step> steps = new ArrayList<>();
        private String clOrdId = "";
        private String state = "";
        /** The copy other threads are given, or null when the order has changed since it was made. */
        private Order copy;

        private GatheredOrder(String orderId) {
            this.orderId = orderId;
        }

        private void add(String kind, GenericRecord event) {
            for (final Schema.Field field : event.getSchema().getFields()) {
                final Object value = event.get(field.pos());
                if (value != null && !(value instanceof List<?> list && list.isEmpty())) {
                    fields.put(field.name(), value.toString());
                }
            }
            steps.add(new Step(kind, (Long) event.get("seq_no"), event.get("exec_id").toString(), (Long) event.get("venue_time_ns")));
            // A cancel that the member asked for has an identifier of its own, and names the order by the original one.
            final Object original = "Cancelled".equals(kind) ? event.get("orig_cl_ord_id") : null;
            final Object identifier = original != null ? original : event.get("cl_ord_id");
            if (identifier != null) {
                clOrdId = identifier.toString();
            }
            state = kind;
            copy = null;
        }

        private Order copy() {
            if (copy == null) {
                copy = new Order(orderId, clOrdId, state, fields, steps);
            }
            return copy;
        }
    }

    private final int ordersKept;
    private final LinkedHashMap<String, GatheredOrder> orders = new LinkedHashMap<>();
    private final Map<String, EventIdentity> lastOfProducer = new LinkedHashMap<>();
    private final Map<String, Long> counts = new LinkedHashMap<>();
    private int tradingDay;
    private long repeats;
    private long ordersDropped;

    public OrderBook(int ordersKept) {
        this.ordersKept = ordersKept;
    }

    /** Takes the next event of the topic. A repeat changes nothing. The first event of a later trading day removes every order. */
    public void accept(EventIdentity identity, GenericRecord event) {
        final EventIdentity last = lastOfProducer.get(identity.producerIdentity());
        if (last != null && !identity.isLaterThan(last) || identity.tradingDay() < tradingDay) {
            ++repeats;
            return;
        }
        if (identity.tradingDay() > tradingDay) {
            tradingDay = identity.tradingDay();
            orders.clear();
            counts.clear();
            repeats = 0;
            ordersDropped = 0;
        }
        lastOfProducer.put(identity.producerIdentity(), identity);
        final String kind = event.get("event_kind").toString();
        counts.merge(kind, 1L, Long::sum);
        final String orderId = event.get("order_id").toString();
        // Put in again, so that the order that changed last is always at the end.
        final GatheredOrder before = orders.remove(orderId);
        final GatheredOrder order = before == null ? new GatheredOrder(orderId) : before;
        order.add(kind, event);
        orders.put(orderId, order);
        if (orders.size() > ordersKept) {
            final Iterator<String> oldest = orders.keySet().iterator();
            oldest.next();
            oldest.remove();
            ++ordersDropped;
        }
    }

    /**
     * The orders kept, the one that changed last first. The list does not change when the book does. Only the orders that have changed
     * since the last call are copied, so a call costs little when few have.
     */
    public List<Order> latestFirst() {
        final List<Order> latest = new ArrayList<>(orders.size());
        for (final GatheredOrder order : orders.values()) {
            latest.add(order.copy());
        }
        Collections.reverse(latest);
        return Collections.unmodifiableList(latest);
    }

    /** How many events of each kind there have been this trading day, repeats left out. */
    public Map<String, Long> counts() {
        return Map.copyOf(counts);
    }

    /** The latest trading day of any event, as yyyymmdd, or 0 before the first event. */
    public int tradingDay() {
        return tradingDay;
    }

    /** How many events were repeats. */
    public long repeats() {
        return repeats;
    }

    /** How many orders of this trading day are no longer kept, because others changed more recently. */
    public long ordersDropped() {
        return ordersDropped;
    }
}

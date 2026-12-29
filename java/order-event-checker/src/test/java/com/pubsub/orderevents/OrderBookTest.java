// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

package com.pubsub.orderevents;

import org.apache.avro.generic.GenericRecord;
import org.junit.jupiter.api.Test;

import java.util.List;
import java.util.Map;

import static org.junit.jupiter.api.Assertions.assertEquals;
import static org.junit.jupiter.api.Assertions.assertNotSame;
import static org.junit.jupiter.api.Assertions.assertSame;

class OrderBookTest {

    private static final int TODAY = 20261216;
    private static final int TOMORROW = 20261217;

    private final OrderBook book = new OrderBook(3);

    private void accept(int day, long number, String kind, String orderId) {
        book.accept(TestEvents.identity(day, number), TestEvents.event(day, number, kind, orderId));
    }

    private List<String> shown() {
        return book.latestFirst().stream().map(OrderBook.Order::orderId).toList();
    }

    @Test
    void theEventsOfAnOrderAreGatheredAndTheLastChangedIsFirst() {
        accept(TODAY, 1, "Added", "A");
        accept(TODAY, 2, "Added", "B");
        final GenericRecord cancel = TestEvents.event(TODAY, 3, "Cancelled", "A");
        cancel.put("orig_cl_ord_id", "client-A");
        cancel.put("cl_ord_id", "the-cancel-request");
        cancel.put("comp_id", null);
        book.accept(TestEvents.identity(TODAY, 3), cancel);

        assertEquals(List.of("A", "B"), shown());
        final OrderBook.Order order = book.latestFirst().get(0);
        assertEquals("Cancelled", order.state());
        assertEquals("client-A", order.clOrdId());
        assertEquals("0", order.fields().get("leaves_qty"));
        assertEquals("APM001", order.fields().get("comp_id"));
        assertEquals(List.of("Added", "Cancelled"), order.steps().stream().map(OrderBook.Step::what).toList());
        assertEquals(Map.of("Added", 2L, "Cancelled", 1L), book.counts());
    }

    /** Another thread shows the list while this one goes on taking events. */
    @Test
    void aListAlreadyGivenDoesNotChangeWhenLaterEventsArrive() {
        accept(TODAY, 1, "Added", "A");
        accept(TODAY, 2, "Added", "B");
        final List<OrderBook.Order> given = book.latestFirst();
        final OrderBook.Order orderA = given.get(1);
        final Map<String, String> fieldsBefore = Map.copyOf(orderA.fields());

        accept(TODAY, 3, "Cancelled", "A");
        accept(TODAY, 4, "Added", "C");

        assertEquals(List.of("B", "A"), given.stream().map(OrderBook.Order::orderId).toList());
        assertEquals("Added", orderA.state());
        assertEquals(1, orderA.steps().size());
        assertEquals(fieldsBefore, orderA.fields());
        assertEquals(2, book.latestFirst().get(1).steps().size());
    }

    /** Copying every order each time would cost more than the events do, since the page is given a new list every half second. */
    @Test
    void onlyAnOrderThatChangedIsCopiedAgain() {
        accept(TODAY, 1, "Added", "A");
        accept(TODAY, 2, "Added", "B");
        final List<OrderBook.Order> first = book.latestFirst();
        accept(TODAY, 3, "Amended", "A");
        final List<OrderBook.Order> second = book.latestFirst();
        assertSame(first.get(0), second.get(1));
        assertNotSame(first.get(1), second.get(0));
    }

    @Test
    void aRepeatChangesNothing() {
        accept(TODAY, 1, "Added", "A");
        accept(TODAY, 2, "Cancelled", "A");
        accept(TODAY, 1, "Added", "A");
        assertEquals("Cancelled", book.latestFirst().get(0).state());
        assertEquals(2, book.latestFirst().get(0).steps().size());
        assertEquals(1, book.repeats());
        assertEquals(Map.of("Added", 1L, "Cancelled", 1L), book.counts());
    }

    @Test
    void theOrdersThatChangedLongestAgoAreDroppedButStillCounted() {
        accept(TODAY, 1, "Added", "A");
        accept(TODAY, 2, "Added", "B");
        accept(TODAY, 3, "Added", "C");
        accept(TODAY, 4, "Amended", "A");
        accept(TODAY, 5, "Added", "D");
        assertEquals(List.of("D", "A", "C"), shown());
        assertEquals(1, book.ordersDropped());
        assertEquals(4L, book.counts().get("Added"));
    }

    @Test
    void aNewTradingDayStartsAgainAndALateEventOfTheOldOneIsIgnored() {
        accept(TODAY, 7, "Added", "A");
        accept(TOMORROW, 1, "Added", "B");
        accept(TODAY, 8, "Cancelled", "A");
        assertEquals(List.of("B"), shown());
        assertEquals(TOMORROW, book.tradingDay());
        assertEquals(Map.of("Added", 1L), book.counts());
        assertEquals(1, book.repeats());
    }
}

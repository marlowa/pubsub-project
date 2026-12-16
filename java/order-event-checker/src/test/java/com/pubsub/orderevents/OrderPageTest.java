// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

package com.pubsub.orderevents;

import com.fasterxml.jackson.databind.JsonNode;
import com.fasterxml.jackson.databind.ObjectMapper;
import org.apache.avro.generic.GenericRecord;
import org.junit.jupiter.api.AfterEach;
import org.junit.jupiter.api.BeforeEach;
import org.junit.jupiter.api.Test;

import java.io.IOException;
import java.net.URI;
import java.net.http.HttpClient;
import java.net.http.HttpRequest;
import java.net.http.HttpResponse;

import static org.junit.jupiter.api.Assertions.assertEquals;
import static org.junit.jupiter.api.Assertions.assertTrue;

class OrderPageTest {

    private static final int TODAY = 20261216;
    private static final int ORDERS = 600;

    private OrderPage page;

    @BeforeEach
    void serveSomeOrders() throws IOException {
        final OrderBook book = new OrderBook(ORDERS);
        for (int number = 1; number < ORDERS; ++number) {
            book.accept(TestEvents.identity(TODAY, number), TestEvents.event(TODAY, number, "Added", "ORDER" + number));
        }
        final GenericRecord last = TestEvents.event(TODAY, ORDERS, "Cancelled", "LAST");
        last.put("symbol", "<b>&+");
        last.put("comp_id", "APM002");
        book.accept(TestEvents.identity(TODAY, ORDERS), last);
        final ViewerSnapshot snapshot = new ViewerSnapshot("dev.venue.order_events", "a problem", book.tradingDay(), book.counts(), book.repeats(), 2,
                "why", 3, 4, book.ordersDropped(), book.latestFirst());
        page = new OrderPage("127.0.0.1", 0, () -> snapshot);
    }

    @AfterEach
    void stop() {
        page.close();
    }

    private HttpResponse<String> ask(String method, String path) throws IOException, InterruptedException {
        final URI address = URI.create("http://127.0.0.1:" + page.port() + path);
        return HttpClient.newHttpClient().send(HttpRequest.newBuilder(address).method(method, HttpRequest.BodyPublishers.noBody()).build(),
                HttpResponse.BodyHandlers.ofString());
    }

    private JsonNode orders(String query) throws IOException, InterruptedException {
        final HttpResponse<String> answer = ask("GET", "/api/orders" + query);
        assertEquals(200, answer.statusCode());
        return new ObjectMapper().readTree(answer.body());
    }

    @Test
    void theLatestOrdersAreSentWithTheTotals() throws IOException, InterruptedException {
        final JsonNode answer = orders("");
        assertEquals(ORDERS, answer.get("orders_matching").asInt());
        assertEquals(500, answer.get("orders").size());
        assertEquals("LAST", answer.get("orders").get(0).get("order_id").asText());
        assertEquals("<b>&+", answer.get("orders").get(0).get("fields").get("symbol").asText());
        assertEquals("2026-12-16T09:10:00.000000001Z", answer.get("orders").get(0).get("steps").get(0).get("time").asText());
        assertEquals(ORDERS - 1, answer.get("counts").get("Added").asInt());
        assertEquals("a problem", answer.get("problem").asText());
        assertEquals(2, answer.get("events_not_decoded").asInt());
        assertEquals(3, answer.get("events_still_to_read").asInt());
    }

    @Test
    void theFiltersChooseAmongAllTheOrders() throws IOException, InterruptedException {
        // ORDER1 is the oldest of them, so without a filter it is not among those sent.
        final JsonNode found = orders("?identifier=client-order1&state=Added&comp_id=apm001&symbol=vod");
        assertEquals(111, found.get("orders_matching").asInt());
        assertEquals("ORDER1", found.get("orders").get(110).get("order_id").asText());
        assertEquals(1, orders("?symbol=%3Cb%3E%26%2B").get("orders_matching").asInt());
        assertEquals(1, orders("?state=Cancelled").get("orders_matching").asInt());
        assertEquals(1, orders("?comp_id=APM002").get("orders_matching").asInt());
    }

    @Test
    void thePageIsServedAndNothingElseIs() throws IOException, InterruptedException {
        final HttpResponse<String> answer = ask("GET", "/");
        assertEquals(200, answer.statusCode());
        assertTrue(answer.body().contains("<title>Orders from Kafka</title>"));
        assertEquals(404, ask("GET", "/etc/passwd").statusCode());
        assertEquals(405, ask("POST", "/api/orders").statusCode());
    }
}

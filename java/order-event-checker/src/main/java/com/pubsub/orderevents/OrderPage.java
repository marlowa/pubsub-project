// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

package com.pubsub.orderevents;

import com.fasterxml.jackson.databind.ObjectMapper;
import com.fasterxml.jackson.databind.node.ArrayNode;
import com.fasterxml.jackson.databind.node.ObjectNode;
import com.sun.net.httpserver.HttpExchange;
import com.sun.net.httpserver.HttpServer;

import java.io.IOException;
import java.io.InputStream;
import java.net.InetSocketAddress;
import java.net.URLDecoder;
import java.nio.charset.StandardCharsets;
import java.time.Instant;
import java.util.HashMap;
import java.util.Locale;
import java.util.Map;
import java.util.function.Supplier;

/**
 * Serves the web page that shows the orders, and the data it asks for every second. It only ever reads: nothing on the page changes
 * anything in the venue or in Kafka.
 */
public final class OrderPage implements AutoCloseable {

    private static final int OK = 200;
    private static final int NOT_FOUND = 404;
    private static final int METHOD_NOT_ALLOWED = 405;
    private static final int ORDERS_SENT_AT_MOST = 500;
    private static final long NANOSECONDS = 1_000_000_000L;
    private static final ObjectMapper JSON = new ObjectMapper();

    private final Supplier<ViewerSnapshot> latest;
    private final HttpServer server;
    private final byte[] page;

    /** Starts serving. latest gives the snapshot to answer from. */
    public OrderPage(String host, int port, Supplier<ViewerSnapshot> latest) throws IOException {
        this.latest = latest;
        try (InputStream file = OrderPage.class.getResourceAsStream("/web/orders.html")) {
            if (file == null) {
                throw new IOException("the program does not contain its web page");
            }
            this.page = file.readAllBytes();
        }
        this.server = HttpServer.create(new InetSocketAddress(host, port), 0);
        server.createContext("/", this::answer);
        server.start();
    }

    /** The port it listens at, which the system chose if it was asked for port 0. */
    public int port() {
        return server.getAddress().getPort();
    }

    @Override
    public void close() {
        server.stop(0);
    }

    private void answer(HttpExchange exchange) throws IOException {
        try (exchange) {
            final String path = exchange.getRequestURI().getPath();
            if (!"GET".equals(exchange.getRequestMethod())) {
                send(exchange, METHOD_NOT_ALLOWED, "text/plain", "only GET is answered".getBytes(StandardCharsets.UTF_8));
            } else if ("/".equals(path)) {
                send(exchange, OK, "text/html; charset=utf-8", page);
            } else if ("/api/orders".equals(path)) {
                final byte[] answer = JSON.writeValueAsBytes(orders(latest.get(), filters(exchange.getRequestURI().getRawQuery())));
                send(exchange, OK, "application/json", answer);
            } else {
                send(exchange, NOT_FOUND, "text/plain", "there is no such page".getBytes(StandardCharsets.UTF_8));
            }
        }
    }

    private static void send(HttpExchange exchange, int status, String type, byte[] body) throws IOException {
        exchange.getResponseHeaders().set("Content-Type", type);
        exchange.getResponseHeaders().set("Cache-Control", "no-store");
        exchange.sendResponseHeaders(status, body.length);
        exchange.getResponseBody().write(body);
    }

    private static Map<String, String> filters(String query) {
        final Map<String, String> filters = new HashMap<>();
        for (final String part : query == null ? new String[0] : query.split("&")) {
            final int equals = part.indexOf('=');
            if (equals > 0 && equals < part.length() - 1) {
                filters.put(part.substring(0, equals), URLDecoder.decode(part.substring(equals + 1), StandardCharsets.UTF_8));
            }
        }
        return filters;
    }

    private static boolean wanted(OrderBook.Order order, Map<String, String> filters) {
        final String find = filters.getOrDefault("identifier", "");
        return contains(order.fields().get("comp_id"), filters.get("comp_id"))
                && contains(order.fields().get("symbol"), filters.get("symbol"))
                && (!filters.containsKey("state") || order.state().equals(filters.get("state")))
                && (contains(order.orderId(), find) || contains(order.clOrdId(), find));
    }

    private static boolean contains(String value, String part) {
        return part == null || value != null && value.toUpperCase(Locale.ROOT).contains(part.toUpperCase(Locale.ROOT));
    }

    private static ObjectNode orders(ViewerSnapshot snapshot, Map<String, String> filters) {
        final ObjectNode answer = JSON.createObjectNode();
        answer.put("topic", snapshot.topic());
        answer.put("problem", snapshot.problem());
        answer.put("trading_day", snapshot.tradingDay());
        answer.set("counts", JSON.valueToTree(snapshot.counts()));
        answer.put("repeats", snapshot.repeats());
        answer.put("events_not_decoded", snapshot.eventsNotDecoded());
        answer.put("last_not_decoded", snapshot.lastNotDecoded());
        answer.put("events_still_to_read", snapshot.eventsStillToRead());
        answer.put("earlier_events_left", snapshot.earlierEventsLeft());
        answer.put("orders_dropped", snapshot.ordersDropped());
        answer.put("orders_kept", snapshot.orders().size());
        final ArrayNode rows = JSON.createArrayNode();
        long matching = 0;
        for (final OrderBook.Order order : snapshot.orders()) {
            if (wanted(order, filters)) {
                ++matching;
                if (rows.size() < ORDERS_SENT_AT_MOST) {
                    rows.add(row(order));
                }
            }
        }
        answer.put("orders_matching", matching);
        answer.set("orders", rows);
        return answer;
    }

    private static ObjectNode row(OrderBook.Order order) {
        final ObjectNode row = JSON.createObjectNode();
        row.put("order_id", order.orderId());
        row.put("cl_ord_id", order.clOrdId());
        row.put("state", order.state());
        row.set("fields", JSON.valueToTree(order.fields()));
        final ArrayNode steps = row.putArray("steps");
        for (final OrderBook.Step step : order.steps()) {
            // The time is sent as text, because a number of nanoseconds is too large for a browser to hold exactly.
            steps.addObject().put("what", step.what()).put("seq_no", step.seqNo()).put("exec_id", step.execId())
                    .put("time", Instant.ofEpochSecond(step.timeNs() / NANOSECONDS, step.timeNs() % NANOSECONDS).toString());
        }
        return row;
    }
}

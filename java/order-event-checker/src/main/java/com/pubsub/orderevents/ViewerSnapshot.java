// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

package com.pubsub.orderevents;

import java.util.List;
import java.util.Map;

/**
 * Everything the web page shows, at one moment. The thread that reads Kafka makes a new one several times a second, and the web server's
 * thread answers from the latest.
 *
 * @param problem            why events cannot be read at the moment, or an empty text
 * @param eventsNotDecoded   how many events could not be decoded, and so are missing from the orders
 * @param lastNotDecoded     why the last of them could not be
 * @param eventsStillToRead  how many events Kafka holds that have not been read yet
 * @param earlierEventsLeft  how many older events were not read when the viewer started
 * @param orders             the orders, the one that changed last first
 */
public record ViewerSnapshot(
        String topic,
        String problem,
        int tradingDay,
        Map<String, Long> counts,
        long repeats,
        long eventsNotDecoded,
        String lastNotDecoded,
        long eventsStillToRead,
        long earlierEventsLeft,
        long ordersDropped,
        List<OrderBook.Order> orders
) {
    public ViewerSnapshot {
        counts = Map.copyOf(counts);
        orders = List.copyOf(orders);
    }
}

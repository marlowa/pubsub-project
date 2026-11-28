package com.pubsub.admin.model;

import java.time.OffsetDateTime;

/**
 * One firm, from the table of firms.
 *
 * <p>{@code mostNewOrdersInADay} is the firm's share: the most new orders its comp ids together may place in one
 * trading day; null means the default share. See {@link FirmShareEdit}.
 */
public record FirmRow(
        String firmId,
        String name,
        boolean enabled,
        Long mostNewOrdersInADay,
        OffsetDateTime createdAt,
        OffsetDateTime updatedAt
) {}

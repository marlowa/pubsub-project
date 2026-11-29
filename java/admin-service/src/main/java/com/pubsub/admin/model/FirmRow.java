// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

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

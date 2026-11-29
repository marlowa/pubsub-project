// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

package com.pubsub.admin.model;

import java.time.OffsetDateTime;

public record GatewayPermissionRow(
        String compId,
        String gatewayType,
        boolean enabled,
        OffsetDateTime createdAt
) {}

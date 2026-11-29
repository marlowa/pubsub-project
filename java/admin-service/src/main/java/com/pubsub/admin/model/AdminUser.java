// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

package com.pubsub.admin.model;

public record AdminUser(
        String username,
        String passwordHash,
        AdminRole role,
        boolean forcePasswordChange) {}

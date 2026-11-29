// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

package com.pubsub.admin.model;

import java.time.OffsetDateTime;

/**
 * One recorded change of a firm's share of new orders a day, from the table of changes.
 *
 * @param changedAt          when the change was made
 * @param changedBy          the administrator who made it
 * @param oldShare           the share before; null for the default
 * @param newShare           the share after; null for the default
 * @param appliedTodayAsWell whether the change was also made for the current trading day
 * @param reason             why the share changed
 */
public record FirmShareChangeRow(OffsetDateTime changedAt, String changedBy, Long oldShare, Long newShare, boolean appliedTodayAsWell,
                                 String reason) {}

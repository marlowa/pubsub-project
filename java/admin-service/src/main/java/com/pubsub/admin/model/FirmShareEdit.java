// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

package com.pubsub.admin.model;

import java.util.Objects;

/**
 * An edit of a firm's share, as typed on the firm's page: the most new orders the firm's comp ids together may place in
 * one trading day, and why it changes.
 *
 * <p>The leading sequencer counts each firm's new orders and refuses a firm's further new orders once it reaches its
 * share, while every other firm trades on. A firm with no share of its own has the default, set for each environment.
 * An edit here takes effect from the next trading day, when the leading sequencer writes the day's shares into its WAL;
 * scripts/operator_firm_share.py changes a share for the current day. See
 * docs/availability/the_record_of_commands_never_stops_trading.md, section 5.
 *
 * <p>Every change of share is recorded with its reason, so a change without one cannot be constructed.
 *
 * @param oldShare the share before the edit; null for the default
 * @param newShare the share after the edit; null for the default
 * @param reason   why the share changes, trimmed; empty when it does not change
 */
public record FirmShareEdit(Long oldShare, Long newShare, String reason) {

    public FirmShareEdit {
        if (newShare != null && newShare <= 0) {
            throw new IllegalArgumentException("A firm's share of new orders a day must be a positive whole number, or blank for the default. Got: "
                    + newShare);
        }
        reason = reason == null ? "" : reason.trim();
        if (!Objects.equals(oldShare, newShare) && reason.isEmpty()) {
            throw new IllegalArgumentException("A reason is required when a firm's share of new orders a day changes: every change is recorded with "
                    + "its reason.");
        }
    }

    /**
     * The edit the form describes.
     *
     * @param oldShare  the firm's share now; null for the default
     * @param shareText the share typed on the form; blank for the default
     * @param reason    the reason typed on the form
     * @return the edit
     * @throws IllegalArgumentException if the share is not a positive whole number, or it changes without a reason
     */
    public static FirmShareEdit fromForm(Long oldShare, String shareText, String reason) {
        Long newShare = null;
        if (shareText != null && !shareText.isBlank()) {
            String digits = shareText.trim().replace(",", "").replace("_", "");
            try {
                newShare = Long.parseLong(digits);
            } catch (NumberFormatException e) {
                throw new IllegalArgumentException("A firm's share of new orders a day must be a positive whole number, or blank for the default. Got: "
                        + shareText, e);
            }
        }
        return new FirmShareEdit(oldShare, newShare, reason);
    }

    /** Whether the share changes, so that the change is to be recorded. */
    public boolean changes() {
        return !Objects.equals(oldShare, newShare);
    }
}

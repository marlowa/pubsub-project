// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

package com.pubsub.admin.model;

import org.junit.jupiter.api.Test;

import static org.junit.jupiter.api.Assertions.assertEquals;
import static org.junit.jupiter.api.Assertions.assertFalse;
import static org.junit.jupiter.api.Assertions.assertNull;
import static org.junit.jupiter.api.Assertions.assertThrows;
import static org.junit.jupiter.api.Assertions.assertTrue;

class FirmShareEditTest {

    @Test
    void aNewShareWithAReasonIsAcceptedAndChanges() {
        FirmShareEdit edit = FirmShareEdit.fromForm(null, " 2,000,000 ", "  a load test needs more ");
        assertEquals(2_000_000L, edit.newShare());
        assertEquals("a load test needs more", edit.reason());
        assertTrue(edit.changes());
    }

    @Test
    void aBlankShareMeansTheDefault() {
        FirmShareEdit edit = FirmShareEdit.fromForm(5L, "  ", "back to the default");
        assertNull(edit.newShare());
        assertTrue(edit.changes());
    }

    @Test
    void anUnchangedShareNeedsNoReasonAndIsNotRecorded() {
        assertFalse(FirmShareEdit.fromForm(5L, "5", "").changes());
        assertFalse(FirmShareEdit.fromForm(null, "", null).changes());
    }

    @Test
    void aChangedShareWithoutAReasonIsRefused() {
        IllegalArgumentException refusal = assertThrows(IllegalArgumentException.class, () -> FirmShareEdit.fromForm(5L, "6", "   "));
        assertTrue(refusal.getMessage().contains("reason is required"), refusal.getMessage());
    }

    @Test
    void aShareThatIsNotAPositiveWholeNumberIsRefused() {
        for (String share : new String[] {"0", "-3", "1.5", "lots"}) {
            IllegalArgumentException refusal = assertThrows(IllegalArgumentException.class, () -> FirmShareEdit.fromForm(null, share, "a reason"),
                    share);
            assertTrue(refusal.getMessage().contains("positive whole number"), refusal.getMessage());
        }
    }
}

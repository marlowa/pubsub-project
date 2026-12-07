// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

package com.pubsub.admin.model;

import java.util.List;

/**
 * A kind of gateway a comp id may be permitted to log on to.
 *
 * <p>Each comp id has a row in the comp_id_gateway_permission table for each kind it may use.
 * The rows reach every gateway with the comp id's credential, and each gateway refuses a logon
 * from a comp id that has no row for its own kind, whichever instance of the gateway it is. A
 * comp id with no row may log on nowhere. The database refuses any name but these two.
 *
 * @param name        the name held in the database and sent to the gateways
 * @param description what the operator sees on the comp id pages
 */
public record GatewayType(String name, String description) {

    /** The FIX and binary order gateways, through which a member places orders. */
    public static final GatewayType ORDER = new GatewayType("order", "Order gateways (FIX and binary)");

    /** The drop copy service, through which a member receives copies of execution reports and cannot place orders. */
    public static final GatewayType DROP_COPY = new GatewayType("drop_copy", "Drop copy service");

    /** Every kind of gateway the venue has, in the order the pages show them. */
    public static final List<GatewayType> ALL = List.of(ORDER, DROP_COPY);

    /** Whether {@code name} is the name of a kind of gateway the venue has. */
    public static boolean isKnown(String name) {
        return ALL.stream().anyMatch(type -> type.name().equals(name));
    }
}

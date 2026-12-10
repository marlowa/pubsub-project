#pragma once

// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <cstddef>

namespace fix_common {

/**
 * @file OrderFieldLimits.hpp
 * @brief The limits both order gateways put on how long each field of a member's order or cancel may be, and on how
 *        many entries each repeating group of an order may have.
 *
 * Every message a gateway accepts is sent on to the sequencers, written to the WAL, decoded by both matching engines,
 * and answered by an execution report that repeats the order's fields and groups. Each of those steps works in space of
 * a fixed size: the framework's largest message of 1 MiB, the matching engine's 2 MiB decode arena, and the 64 KiB
 * buffer a FIX execution report is written into, which is the smallest of them. Nothing in the message definitions limits how large an order
 * can be (docs/framework/serialisation_dsl.md, "No maximum length can be declared"), so the gateways do: each string
 * field has a limit of its own, configured, because what is a sensible length differs from field to field; and each
 * group has a configured largest number of entries.
 *
 * The fields with a limit fixed in fix_order_limits are not configured here: ClOrdID, whose limit sizes the matching
 * engine's book key; Price and StopPx, whose limit sizes the engine's open-order record; and the other quantities, held
 * to the same length as OrderQty's ceiling, since each is a decimal number written as text; and UnderlyingSymbol, held
 * to Symbol's ceiling. Symbol and OrderQty keep their own configured limits, checked where they always have been.
 *
 * Whether the configured limits are safe is checked once, when the gateway reads its configuration:
 * largest_order_problem builds the largest order the limits allow, and the largest report that could answer it, and
 * refuses the configuration if either is too large for fix_order_limits::max_order_message_bytes. So no combination of
 * limits can let through an order that some part of the venue cannot carry.
 *
 * The checks are in OrderFieldChecks.hpp, and the reading of the limits from a gateway's configuration in
 * OrderFieldLimitsLoader.hpp. This header holds only the limits, so that a configuration can hold them without
 * including the generated message definitions.
 */

/** @brief The configured limits: a length in bytes for each string field, and a number of entries for each group. */
struct OrderFieldLimits {
    size_t max_security_id_length{0};
    size_t max_security_id_source_length{0};
    size_t max_account_length{0};
    size_t max_ex_destination_length{0};
    size_t max_exec_inst_length{0};
    size_t max_text_length{0};
    size_t max_party_id_length{0};
    size_t max_party_sub_id_length{0};
    size_t max_underlying_security_id_length{0};
    size_t max_party_entries{0};
    size_t max_party_sub_id_entries{0};
    size_t max_underlying_entries{0};
};

} // namespaces

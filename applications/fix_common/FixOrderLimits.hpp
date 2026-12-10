#pragma once

// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <cstddef>

namespace fix_order_limits {

// Maximum ClOrdID length in bytes. This is a HARD compile-time limit, not a tunable:
// it sizes the fixed-size POD key of the matching engine's flat order-book map, so that
// key is plain-old-data with no per-lookup heap allocation. Because it bounds that key,
// every ClOrdID must be measured against it at the point it enters the system -- the
// gateway it arrives through -- and a NewOrderSingle whose ClOrdID is longer is rejected
// with an ExecutionReport (Rejected), and an OrderCancelRequest whose ClOrdID or
// OrigClOrdID is longer is refused. Keeping the gateway ingress check and the
// matching-engine book key on this one value is what prevents the silent-truncation key
// collisions a mismatch would otherwise cause.
inline constexpr size_t max_cl_ord_id_length = 64;

// The longest Symbol, OrderQty and Price the venue holds, in bytes. Each is a hard limit for the
// same reason as the ClOrdID's: it sizes a fixed-size field of the matching engine's OrderEntry.
// A gateway's configured max_symbol_length and max_order_qty_length may not exceed these, and the
// matching engine refuses a new order with a longer field rather than storing it cut short.
//
// 35 is the longest Financial Instrument Short Name (FISN, ISO 18774): an issuer name of up to 15
// characters, a slash, and a description of up to 19. FIX sets no maximum for Symbol (55), so the
// venue takes the longest standard short name for an instrument as its own. A quantity or price is
// a decimal number written as text, and 24 characters hold any value the venue trades.
inline constexpr size_t max_symbol_length = 35;
inline constexpr size_t max_order_qty_length = 24;
inline constexpr size_t max_price_length = 24;

// The largest an order may be, in bytes, in each of the forms the venue carries it in: the order message the gateway
// sends to the sequencers, the space its decoded group entries take in the matching engine, and the execution report
// written as FIX that answers it. The smallest space any of those is carried in is the FIX gateway's report buffer of
// 64 KiB (max_execution_report_buffer_size); the framework carries any message up to 1 MiB
// (ReactorConfiguration::largest_message_bytes), and the matching engine's decode arena holds 2 MiB. Half of 64 KiB
// leaves room for the envelope the order travels in and for anything the measurement leaves out. A gateway refuses at start-up a configuration of field and
// group limits that would let through a larger order (fix_common::largest_order_problem in OrderFieldLimits.hpp).
inline constexpr size_t max_order_message_bytes = 32 * 1024;

// Used to bound, without writing it, the size of an execution report written as FIX from its size in the binary
// encoding. A field written as FIX text, as tag=value followed by the separator, is at most this many bytes longer than
// the same field binary-encoded: a tag of up to five digits, the '=' and the separator, and up to 27 characters for a
// number or a timestamp written as text where the binary encoding takes 8 bytes.
inline constexpr size_t max_fix_field_overhead = 32;

// The most a FIX message's header and trailer take: BeginString, BodyLength, MsgType, two comp ids of up to
// max_comp_id_length, MsgSeqNum, SendingTime, the PossDup, PossResend and OrigSendingTime of a report sent again, the
// OnBehalfOfCompID of a drop copy, and CheckSum.
inline constexpr size_t max_fix_header_and_trailer_bytes = 512;

// Maximum comp id length in bytes, and a HARD limit for the same reason as the one above:
// it sizes SessionIdentity, the fixed-size POD key the matching engine's book and the
// sequencer's routing entry are both keyed on.
//
// Unlike a ClOrdID, this one is not enforced at the gateway, because it cannot be exceeded
// by anything that gets that far: a comp id has to be provisioned in the database to
// authenticate, and `pubsub_comp_id.comp_id` is `varchar(64)`. This value is that column's
// width, so the two must be changed together -- widening the column alone would start
// truncating identities, and two comp ids sharing a 64-character prefix would silently
// become one session.
inline constexpr size_t max_comp_id_length = 64;

} // namespaces

#pragma once

// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <cstdint>

#include <pubsub_itc_fw/WrappedInteger.hpp>

namespace pubsub_itc_fw {

/** @ingroup threading_subsystem */

/**
 * @brief A tag struct for the DeadlineID class.
 *
 * Serves only as the template parameter that makes DeadlineID a type of its own.
 */
struct DeadlineIDTag {};

/**
 * @brief Names one deadline held in a DeadlineTable, so that it can be removed, and recognised when it passes.
 *
 * <b>What a deadline is.</b> A deadline is a moment by which something is expected to have happened, and at which the
 * thread that set it acts if it has not. The gateways set them for the sessions of members:
 *
 * - A member that connects must log on within a few seconds; if it has not, the gateway closes the connection.
 * - A gateway that has asked the authentication service whether a member's password is right waits only so long for
 *   the answer, and refuses the logon if it does not come.
 * - A FIX gateway that has accepted a logon must hear from the venue which sequence number the session's reply
 *   carries, and waits only so long for that.
 * - A session that has asked the member to resend messages it missed waits only so long for them.
 * - Once a second, a session's liveness deadline passes and is set again, and the session counts the seconds since it
 *   last sent and last received anything. From those counts it decides when to send a heartbeat, when to send a test
 *   request, and when to give up on a member that does not answer.
 *
 * Most deadlines are removed before they pass, because the thing they wait for happens: the member logs on, the
 * answer arrives, the missing messages are resent. Only a deadline that is still held when its moment comes is acted
 * on.
 *
 * <b>Why deadlines are not timers.</b> A thread creates all of its timers while it initialises, and cannot create one
 * once it is operational (ApplicationThread::create_timer, and docs/framework/timers_created_once.md). Sessions arrive
 * and leave all through the day, in numbers not known in advance, so they cannot each be given timers of their own. A
 * thread keeps their deadlines in a DeadlineTable instead, and the table needs only one timer, created while the thread
 * initialises, to find the deadlines that have passed.
 *
 * <b>How an id is used.</b> DeadlineTable::add gives back a DeadlineID. The thing the deadline belongs to keeps it, for
 * example as a field of the session:
 *
 * - When what the deadline waits for happens, the session gives the id to DeadlineTable::remove, and the deadline is
 *   gone.
 * - When a deadline passes, the table hands the thread its id, with the number given to add as its key (such as the
 *   session's connection). The thread finds the session by the key, and the session compares the id with the ones it
 *   keeps to learn which of its deadlines it is: the logon deadline, the liveness deadline, and so on.
 *
 * <b>Why an old id can never name a newer deadline.</b> The table keeps each deadline in a slot, and gives a slot to a
 * new deadline once its old one has passed or been removed. If an id named only the slot, a session that removed a
 * deadline twice, or removed one that had already passed, would remove whatever newer deadline now had that slot,
 * which might be another session's. So an id holds two numbers: the slot, in its lower 32 bits, and how many times the
 * slot has been given out, in its upper 32 bits. Each time a slot's deadline passes or is removed, its count goes up,
 * so the old id no longer matches and removing by it does nothing. A slot would have to be given out four thousand
 * million times before an old id could match again.
 *
 * <b>An id that names no deadline.</b> A default-constructed DeadlineID holds zero, and is_valid() reports it as
 * invalid. The table counts each slot's uses from one, so it never gives out zero. A session's field therefore starts
 * as "no deadline set", and removing by an invalid id does nothing, so a session can remove a deadline without first
 * checking whether it set one.
 */
using DeadlineID = WrappedInteger<DeadlineIDTag, int64_t>;

} // namespaces

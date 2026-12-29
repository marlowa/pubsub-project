# Shared Memory Between Programs on One Machine {#shared_memory_between_programs}

**Nothing here is built, and nothing here is decided except where it says so.** This document holds an idea, what is known that bears
on it, and the questions to answer before any code is written.

## The idea

Two programs of the venue talk to each other through a TCP connection, even when they are on the same machine. Every message is then
copied into the operating system and out again, with a system call at each end. Two programs on one machine could instead pass messages
through memory that both can see.

The connection it would help is the one between the sequencer and the matching engine. Each order crosses it twice, and in a real venue
the two share a machine ([the layout](../availability/wal_and_ha.md#ha_machine_layout)). Other connections stay as they are:

- **The sequencer and its peer** are on different machines on purpose.
- **The gateways** are on machines of their own.
- **The arbiter** shares the machine too, but takes no part in handling an order. It is asked to renew leases, for which a socket is
  fast enough.

**Decided by Andrew, 2026-12-29:** sockets stay, because programs must be able to run on different machines; and shared memory is
considered only once a check enforces the layout ([BUG-0407](../bug_list.md#bug_0407)).

## Both kinds of connection are needed all the time

The sequencers and the engines choose their leaders separately, so the leading sequencer and the leading engine can be on different
machines after a failure. The venue does not have to change from one kind of connection to the other when that happens, because of how
it is connected already. Each matching engine holds a connection to **both** sequencers, and sends each report to both. Each sequencer
sends its records to both engines.

So of an engine's two connections, one is always to the sequencer on its own machine and the other always to the sequencer on the other
machine. The first could use shared memory and the second a socket, each for as long as it lasts. A change of leader changes which
connection carries the messages that matter, and nothing about either connection.

| Leading sequencer | Leading engine | Commands and reports travel by |
|---|---|---|
| First machine | First machine | Shared memory |
| First machine | Second machine | Socket |
| Second machine | First machine | Socket |
| Second machine | Second machine | Shared memory |

Both connections carry messages in every one of these cases. A follower engine applies every record as the leader does, so the socket is
exercised all day, and is not a path used for the first time in an emergency.

## Should the programs know which kind they have?

**Recommended: the application code does not know, and the configuration and the operator do.**

The library hides the location already. A thread asks for a service by name, is told that a connection is established, and sends to a
`ConnectionID`. Nothing in that says where the other program is. If a connection through shared memory gives the same events in the same
order, and makes the same promises, the sequencer and the matching engine need no change, and the same code is tested whichever kind is
used.

What must not be hidden is which kind is in use. The configuration says it for each connection, the program logs it when the connection
is established, and the latency measurements are labelled with it. Otherwise a venue that is slow because a connection is not what it was
thought to be gives no sign of the reason.

The cost of hiding the kind is that shared memory has to keep every promise a TCP connection makes, and some of them come from the
operating system for nothing. They are the next section.

## What a socket does that shared memory does not

| A socket | Shared memory |
|---|---|
| When a program dies, the operating system closes its connections, and the other end is told at once | Nothing happens. The memory stays as it was, and the other program could wait for ever |
| What a program sent before it died can still be read | A message may be half written, and the reader has to be able to tell |
| A program that starts again gets a new connection, with nothing left in it | The memory may still hold the messages of the program that died |
| When the reader is slow, the buffer fills and the sender is told | The same has to be built |
| A message arriving wakes a reader that is asleep | A write to memory wakes nobody |
| A faulty program can send a bad message, but cannot change the other's memory | A faulty program can damage whatever both can write to |

**Recommended: keep a socket open beside the shared memory, which answers the first and the third.** The technique is known to work. The two programs connect by socket as now. The
messages go through memory made for that connection alone, and the socket carries none of them. When a program dies, its socket closes
and the other is told, exactly as today; when it returns, a new connection has new memory.

It also shows when a program is already running. A second copy, started by mistake, finds the port in use and can stop before it touches
the shared memory. That works only if the program takes its port first, which the venue's programs do not yet do
([BUG-0408](../bug_list.md#bug_0408)).

The socket tells of a program that has died, not of one that is alive and has stopped working, because the operating system keeps the
connections of such a program open. That is the same with sockets alone, so nothing is lost by the change, and the leases go on dealing
with it: a leader that stops renewing its lease loses the lead.

**Waking the reader** needs care. A reactor thread that is awake (`reactor.spin_before_block`) can look at the memory each time round. One
that has gone to sleep has to be woken with a system call, and the sender must be able to tell which it is, without a moment in which
the reader falls asleep just as a message is written and is never woken.

## Failures to work through

Each of these needs an answer, and a scenario, before the idea can be accepted.

| What fails | The question |
|---|---|
| The leading sequencer dies, its engine lives | The new leading sequencer is on the other machine. Does the engine see the death as soon as it does with a socket, and what becomes of records in the memory that it has not yet read? |
| The leading engine dies, its sequencer lives | The new leading engine is on the other machine. What becomes of reports the dead engine wrote and the sequencer has not read? |
| The sequencer and the engine on one machine both die | Neither is left to clear away the memory. Who does, and does either program refuse to start or start wrongly because of it? |
| The arbiter dies as well as one of them | The memory plays no part in choosing a leader. Is that still true of every message sent through it? |
| The whole machine is lost | As now: the other machine's programs take over, using their own shared memory |
| A program is stopped but not dead, and then goes on | It holds the memory while its peer has moved on. Can it write to memory now used by another connection? |
| A program dies while writing a message | Can the reader ever take half a message for a whole one? |
| The memory cannot be set up when the program starts | Should it refuse to start, or use a socket and raise an alarm? |

## What it could save

Measured on 29 December 2026 on the development machine, with the programs kept awake (`reactor.spin_before_block` of 50 milliseconds),
four binary sessions and 1,050 orders a second. Each figure is the difference between the medians of `order_path_elapsed_nanoseconds` at
two points.

| Stage | Microseconds |
|---|---|
| Gateway to sequencer | 20 |
| The leading sequencer waits until the other sequencer holds the record | 44 |
| Sequencer to matching engine | 24 |
| Matching engine | 2 |
| Matching engine to sequencer | 26 |
| Sequencer handles the report | 1 |
| Sequencer to gateway | 24 |
| **Total** | **141** |

Shared memory would shorten the two stages between the sequencer and the matching engine, 50 of the 141. By how much is not known, and
has to be measured with a small trial before anything is built: part of each stage is the passing of the message between the reactor
thread and the application thread at each end, which shared memory does not remove.

## Why the 44 microseconds cannot be saved by sending to both at once

It looks tempting to send each command to the matching engine at the same moment as to the other sequencer, and to hold back only the
member's report until the other sequencer has the record. **This is ruled out.** It breaks principle V5 of the
[design principles](../design_principles.md), and this is what would follow:

1. The leading sequencer gives an order the number 1,000, sends it to an engine on the other machine, and its own machine dies before
   the other sequencer has the record.
2. The other sequencer takes the lead. Its WAL ends at 999, so it gives the number 1,000 to a different order.
3. The engine holds an order that the WAL says never existed, and may have matched other orders against it. It has no means of undoing
   an order.

Holding back the report hides this from the member. It does not prevent it.

## See Also

- [Socket Communications](socket_comms.md)
- [WAL and High Availability](../availability/wal_and_ha.md)

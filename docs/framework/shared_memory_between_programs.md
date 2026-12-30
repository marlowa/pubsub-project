# Shared Memory Between Programs on One Machine {#shared_memory_between_programs}

**Nothing here is built, and nothing here is decided except where it says so.** This document holds an idea, what is known that bears
on it, a design for it, and what that design does in each failure. The answers come from reading the code and from a small test of what the
operating system does. They have not been tested in the venue.

**In short:** every failure studied has an answer, and most of the answers are the same one. When anything about the memory is in
doubt, the connection is closed, and the venue already recovers from a closed connection between a sequencer and an engine. Andrew's
[decisions](#shared_memory_decisions) are recorded below.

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

Shared memory is never used between machines, and it changes nothing about the WAL, the leases or how a leader is chosen.

**Decided by Andrew, 2026-12-29:** sockets stay, because programs must be able to run on different machines; and shared memory is
considered only once a check enforces the layout. `deploy.py` and the tests [check it](../availability/wal_and_ha.md#ha_machine_layout).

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

A second copy of a program, started by mistake, never reaches the shared memory: it finds that the running copy holds its log file, and
stops before it opens anything else (`ExclusiveUse`, R-0251).

The socket tells of a program that has died, not of one that is alive and has stopped working, because the operating system keeps the
connections of such a program open. That is the same with sockets alone, so nothing is lost by the change, and the leases go on dealing
with it: a leader that stops renewing its lease loses the lead.

## The design {#shared_memory_design}

Recommended, except where the [decisions](#shared_memory_decisions) settle it.

**The memory.**

- **Each connection has memory of its own**, made when the connection is made and never used for another. It has no name: it is
  made with `memfd_create`, which the library uses already (`MirroredBuffer`), and is passed to the other program over the companion socket.
- **There are two pieces, one written by each program.** A program's piece holds the messages it sends, their marks, the flags it sets, and a number saying how far it has
  read the other's. The other program maps it for reading only.
- **It is a ring of fixed size**, set in the configuration. The whole of it is allocated when it is made, and sealed so that neither
  program can shrink it. Without that, a shortage of memory, or a shortened file, would kill a program later, at the moment it touched
  the missing part.

**The companion socket** is a Unix domain socket. An ordinary TCP connection cannot pass the memory across, and a Unix domain socket cannot
reach another machine, so a mistake in the configuration cannot join two programs that do not share one.

**Sending a message.** The writer reserves room in the ring, copies the message in, and last of all marks it as complete. The reader
looks only at the next message in order, and takes it only when it is marked. It copies the message out before using it.

**The marks are kept apart from the messages.** The ring is used again and again, and the reader cannot clear what it has read, because it may not
write there. If a mark sat among the messages, its place could hold bytes of an older message that happened to look like one. So the marks
have places of their own, where nothing else is ever written, and each mark holds a number that says which time round the ring it belongs to.

**Who reads and writes.** The application threads do it themselves, without their reactor threads. That is where most of the saving is
([the parts of a crossing](a_shorter_round_trip.md#a_shorter_round_trip_parts)). The reactor threads look after the companion sockets, as they do every other.

## What happens in each failure {#shared_memory_failures}

### A program dies

**What the other program sees.** The operating system closes the dead program's socket, and the other is told as it is now. In the test
the end of the connection arrived 68 microseconds after the program was killed, and the last message it had written could still be read.

**The rule for messages not yet read.** When a program is told that the connection is lost, it first reads every complete message left in the ring,
as far as the first incomplete one, and only then acts on the loss. That is what a socket gives: what was sent before the end is read before the end.

| What dies | What becomes of the messages |
|---|---|
| The leading sequencer | Its engine reads the commands left in the ring and applies them. That is safe, because the leader writes a command to the ring only when principle V5 lets it send it: once the other sequencer holds it, or, while the leader trades alone, once that sequencer has been barred from leading (V4). So whichever sequencer leads next has it. The engine then asks the new leader for everything after the last command it applied |
| The leading engine | Its sequencer reads the reports left in the ring, puts them in the WAL and forwards them. Reports that never reached the ring are sent by the engine that takes over, which has applied the same commands and keeps its own reports until the WAL holds the leader's ([both engines apply the WAL](../availability/both_engines_apply_the_wal.md), section 3.2) |
| The follower engine | Nothing is lost that matters. It catches up from the WAL when it returns |

Neither answer needs anything new. The venue has never been able to rely on the last messages of a dead program arriving.

### A program dies while writing a message

The message was never marked as complete, so the reader never takes it. The socket closes, and the connection and its memory are finished
with. Half a message can never be taken for a whole one, as long as the mark is written after everything else. The processor and the
compiler have to be told to keep that order (a release store by the writer, and an acquire load by the reader).

### The sequencer and the engine on one machine both die

The operating system frees the memory once no program has it. In the test, 256 MB was held while one of the two programs was alive and none after
both were killed. There is nothing to clear away and nothing to find on starting again. That is the reason for having no name: memory with
a name outlives the programs, and something would have to decide when it is safe to delete.

A Unix domain socket does leave its file behind. A program deletes the old one when it starts, after `ExclusiveUse` has shown that no other
copy of it is running.

### The arbiter dies as well

The memory plays no part in choosing a leader. Lease requests and grants travel between the two instances of a pair, and between each
instance and the arbiters, and none of those connections would use it. One message that would travel through it is about leadership:
`RoleAnnouncement`, by which a program says that it leads. It is a report of what the voters decided and not a vote, and the receiver
already refuses one with an older epoch.

### The whole machine is lost

Nothing of the memory survives, and nothing needs to. The programs on the other machine take over with a connection of their own.

### A program is frozen and then goes on

**While it is frozen**, its socket says nothing, which the test confirmed. That is the same as now, and the leases deal with it.

- **A frozen reader** lets the ring fill, and the writer then closes the connection (see [a slow reader](#shared_memory_slow_reader)).
- **A frozen writer** sends nothing. If it was part of the way through a message, the reader sees no message.

**When it goes on**, one of two things is true:

- **The other program has closed the connection.** What the frozen program writes goes into memory that the other no longer looks at. It is
  told of the loss and connects again, with new memory. It cannot reach the memory of any later connection, because it was never given it.
- **The connection is still open.** This is the case that matters: a sequencer that led, was frozen past its lease, and still has a connection to an
  engine. The sequencer checks its lease before it acts on anything, and scenario 128 shows that it acts on nothing it finds waiting. It could still be
  frozen between that check and the write. That is possible with a socket today. The time between the two is shorter here, because no
  other thread stands between them.

### A reader falls asleep just as a message arrives

A reader that has found nothing for a while sleeps, and the writer has to wake it with a system call, through an `eventfd` passed across with the memory.
To save that call while the reader is awake, the reader sets a flag to say that it is about to sleep, and the writer looks at the
flag after each message.

A flag alone is not enough. The message can arrive after the reader has last looked and before it sets the flag. The writer sees no
flag, and the reader sleeps with a message waiting. So:

1. The reader sets the flag, **looks at the ring again**, and sleeps only if there is still nothing.
2. The writer marks the message as complete, and then looks at the flag.

One of them must then see what the other did. This needs the strongest ordering the processor offers (`memory_order_seq_cst` on both sides), because
otherwise a processor may let each look before its own write is visible to the other. An application thread also wakes by itself once a second,
so a mistake here would show as a delay of up to a second and not as a stop. That is a protection, not a substitute for getting it right.

### A slow reader {#shared_memory_slow_reader}

The sequencer must never wait for one reader (principle V11), so a full ring must not hold up the writer.

- **The ring is full.** The writer closes the connection, as the framework does now when 65,536 sends are waiting on one. The reader connects again and
  catches up from the WAL. The ring takes the place of that queue, so its size is that limit: 32 MB holds about 80,000 messages of 400 bytes.
- **A sender that can wait**, such as the thread that reads the WAL for a catch-up, asks to be told when there is room, as it does now. The
  reader tells it once the ring is half empty. This needs a second flag, with the same rule as the one for sleeping.
- **An engine that must stop reading for a while**, because its reports are waiting ([pacing](../availability/pacing_the_engines_reports.md)),
  simply takes nothing from the ring. That is simpler than now, when it has to ask its reactor thread to stop.

### Two threads send on one connection

In the sequencer, its own thread sends new commands to an engine, and `WalReadingThread` sends the records of a catch-up on the same connection. Today both
put their messages on the reactor thread's queue, which decides their order. If the application threads write to the ring themselves, it
has two writers.

**Recommended: let the ring take more than one writer.** Each reserves its room with a single atomic operation, so there is no lock, and
messages are read in the order the room was reserved. The hand-over from one thread to the other stays correct: the reading thread has
reserved the room for its last record before it reports that it is done, and the sequencer's thread sends the next one only after that report.

The cost is that a thread held up between reserving and completing holds up what the other wrote after it. The connection's messages today wait
in one queue in the same way.

The alternatives are worse. A ring for each thread loses the order between them at the hand-over. Sending everything through the sequencer's thread would
put the work of a catch-up back on the thread that handles orders ([BUG-0133](../bug_list.md#bug_0133)).

### The connection closes while a thread is using the memory

The reactor thread learns that the socket has closed while an application thread, or the thread that reads the WAL, may be in the middle of a copy.
If the memory were released then, that thread would crash. So each thread that uses the memory holds a share in it, and the last to let go
releases it. `MessagesWaitingLimit` is shared between two threads in this way already. A thread that writes after the loss writes into memory
nobody reads, which does no harm.

### A faulty program damages the memory

**A stray write by the reader** cannot change the writer's messages, because it can only read that memory. In the test such a write killed the faulty program and
nothing else.

**A stray write by the writer** can damage its own messages, as a faulty program can send a bad message on a socket today. So the reader trusts nothing
it finds:

- It checks that a message's length is possible, and that the message lies inside the ring.
- It copies each message out before checking and decoding it, so that it cannot change afterwards.
- The writer checks the reader's position too: it may never go backwards, nor pass what has been written.

If a check fails, the program says so at Error and closes the connection.

**What this does not catch** is damage that still looks like a valid message, for example a wrong price. A TCP connection is no better, because the damage would be
done before the message was sent.

### The memory cannot be set up

It could fail because there is not enough memory, because the socket's file cannot be made, or because the two programs are from different builds and do not
agree on the layout, which each checks before using it. The program then uses a socket and raises an alarm
([decision 1](#shared_memory_decisions)).

## What else the change affects

- **Other messages must not starve.** The application thread would have two places to look: the ring, and its queue, which holds everything
  else, the timers that renew its lease included. It takes a limited number of messages from one and then looks at the other.
- **A connection's events keep their order.** Being told that a connection is made or lost still comes through the queue. The thread reads the ring only
  between the two, except for the last reading described above.
- **An application thread that is asleep has to be woken**, which takes several microseconds. See [decision 2](#shared_memory_decisions).
- **The tests that cut a connection would stop working on this one.** `libblock_sends_to_ports.so` replaces the calls that write to a socket, and
  scenarios use it to discard an engine's reports. The ring needs a way to do the same, or those scenarios would pass without testing anything.
- **ThreadSanitizer cannot see two programs at once.** The ring has to be tested with both ends in one program as well.
- **The metrics of a crossing** would measure nothing on this connection, and need replacing: `reactor_command_latency_nanoseconds`,
  `reactor_send_path_nanoseconds`, `reactor_receive_path_nanoseconds` and `itc_queue_latency_nanoseconds`. `order_path_elapsed_nanoseconds` goes on
  working, because both programs read the same clock.

## How the answers are to be checked

**By models in TLA+, before any code.** Both are written, both hold, and each finds the faults put in on purpose
([findings](tla/findings.md#shared_ring)):

1. Two writers and a reader on a ring that wraps round, where any of them may stop for ever at any step. No message is read before it
   is complete, none is lost, read twice or read out of order, and none is overwritten before it is read. The model must fail when a mark does not say
   which time round the ring it belongs to.
2. The flag for sleeping, and the flag for waiting for room. A reader never sleeps for ever with a message waiting. The model must fail when the second
   look is taken away.

The second model also lets each thread's writes be seen late, as an x86 processor does, and then finds a reader asleep with a message waiting.
So it shows why the strongest ordering is needed. No model checks that the C++ asks for it. That is checked by hand
against the rules of C++, as for the framework's other lock-free code, and by ThreadSanitizer.

**By scenarios, with the trial.** Each is made to fail on purpose:

| Scenario | What it must show |
|---|---|
| The leading sequencer is killed under load | Every accepted order is answered once |
| The leading engine is killed under load | Every report reaches its member |
| Both are killed together, and started again | They connect again, and no memory is left over |
| Each is frozen past its lease, then let run | Nothing is acted on after the lease has gone, and a new connection has new memory |
| The follower engine is frozen under load | The ring fills, the connection is closed, orders are not held up, and the engine catches up |
| A program is killed part of the way through a message | The other never takes that message |
| A damaged length is put in the ring | The connection is closed with an Error, and trading goes on |
| The memory cannot be made | An alarm is raised, and orders are answered by way of a socket |
| The two leaders are on different machines | Orders travel by the socket, and are answered |

## Decisions {#shared_memory_decisions}

Made by Andrew, 30 December 2026.

1. **If the memory cannot be set up, the program uses a socket, raises an alarm, and goes on trading.** The venue is then correct and slower. A
   program that refused to start would turn a loss of speed into a loss of service.
2. **The trial is measured with the application threads of the sequencer and the engine kept awake, and with them allowed to sleep.** If the
   thread that reads the ring is asleep, each message has to wake it, and part of the saving is lost. Kept awake, each uses a core: one more for the
   leading sequencer and one more for the leading engine, on the same machine. Andrew leans towards keeping them awake, and decides with the figures.
3. **The ring may have two writers**, without a lock, as described above.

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

Shared memory would shorten the two stages between the sequencer and the matching engine.

A [later measurement](a_shorter_round_trip.md#a_shorter_round_trip_parts), under a load of another shape, divides each of those two crossings into
its parts. They take 20 microseconds each there, of a round trip of 120. If the application threads use the memory themselves, most of the 40 could be
saved. If messages still pass through the reactor threads, at most 23 could be.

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

- [A Shorter Round Trip](a_shorter_round_trip.md)
- [Socket Communications](socket_comms.md)
- [WAL and High Availability](../availability/wal_and_ha.md)

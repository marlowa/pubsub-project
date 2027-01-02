# Shared Memory Between Programs on One Machine {#shared_memory_between_programs}

**Only the ring buffer itself is built, and the venue does not use it.** This document holds an idea, what is known that bears
on it, a design for it, and what that design does in each failure. The answers come from reading the code, from models, from [tests of the ring buffer](#shared_memory_stage_one) and from a small test of what the
operating system does. They have not been tested in the venue.

**In short:** every failure studied has an answer, and most of the answers are the same one. When anything about the memory is in
doubt, the connection is closed, and the venue already recovers from a closed connection between a sequencer and an engine. The design has
been checked by [seven models](#shared_memory_models), which found faults in it that are now corrected. Andrew's
[decisions](#shared_memory_decisions) are recorded below, and so is [what is least certain](#shared_memory_least_certain).

## The parts of the venue this concerns

Enough to read this document by itself:

- **The sequencer** receives every order, cancel and amend from the gateways, gives each a number, and writes it into its write-ahead log (the WAL),
  which is the venue's record of the day.
- **The matching engine** receives those commands from the sequencer in the order of their numbers, applies them to the order book, and sends back
  execution reports, which the sequencer passes to the gateways.
- **There are two of each**, a leader and a follower, on two machines. A program leads only while it holds a lease, which it renews all the
  time and which two of three voters must grant. The third voter is the arbiter.
- **Principle V5** of the [design principles](../design_principles.md): a matching engine never acts on a command that the other sequencer does
  not hold yet, unless that sequencer has been barred from leading.
- **An application thread** does a program's own work. **A reactor thread** reads and writes that program's sockets, and passes messages to and from
  the application threads through queues.
- **To catch up** is to be sent, from the WAL, the commands missed. An engine that connects says which command it applied last, and is sent every
  one after it. So a lost connection costs time and loses nothing.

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

To each sequencer an engine has a pair of connections, one on which it is sent commands and one on which it sends reports. Each also carries a few messages the other way, such as a request to be caught up.

So one pair is always to the sequencer on its own machine, and the other pair always to the sequencer on the other
machine. The first could use shared memory and the second sockets, each for as long as it lasts. A change of leader changes which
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

**Recommended: keep a socket open beside the shared memory, which answers the first and the third.** The technique is known to work. The
messages go through memory made for that connection alone, and the socket carries none of them. When a program dies, its socket closes
and the other is told, exactly as today; when it returns, a new connection has new memory.

A second copy of a program, started by mistake, never reaches the shared memory: it finds that the running copy holds its log file, and
stops before it opens anything else (`ExclusiveUse`, R-0251).

The socket tells of a program that has died, not of one that is alive and has stopped working, because the operating system keeps the
connections of such a program open. That is the same with sockets alone, so nothing is lost by the change, and the leases go on dealing
with it: a leader that stops renewing its lease loses the lead.

## The design {#shared_memory_design}

Recommended, except where the [decisions](#shared_memory_decisions) settle it.

### Ring buffers, and the words used for them {#shared_memory_words}

A **ring buffer** is a fixed piece of memory used again and again: when the writing reaches the end, it goes on from the beginning, over
messages that have been read. It is divided into **slots**, all of one size. A message takes as many slots, one after another, as it needs.

With a ring buffer of five slots:

| Step | Slot 1 | Slot 2 | Slot 3 | Slot 4 | Slot 5 |
|---|---|---|---|---|---|
| Message A is written, and needs two slots | A | A | | | |
| Message B is written, and needs one | A | A | B | | |
| The reader takes A, so its two slots can be used again | | | B | | |
| Message C is written, and needs three, so it goes on from the end to the beginning | C | | B | C | C |

A message D that needs two slots must now wait until B has been read: only slot 2 is free.

| Word | What it means here |
|---|---|
| Writer | What puts messages in. One thread of the sending program uses it at a time, and may [hand it over](#shared_memory_one_writer) to another |
| Reader | The one thread, in the other program, that takes messages out |
| Position | A count of slots from the start of the connection. It only goes up. In the example C starts at position 3 and the next message at position 6, although there are only five slots |
| To reserve | To claim the slots for a message before copying it in, and to let the reader see that they are claimed |
| Mark | A number, one for each slot, by which a writer says that the message starting there is complete. Other descriptions of such queues call it the slot's sequence number. It is not called that here, because a sequence number in this venue is a command's place in the WAL |
| Header | What stands in front of each message: its length, and a check value worked out from the whole message |
| Full | There are not enough free slots for the next message |

### The memory

- **Each connection has memory of its own**, made when the connection is made and never used for another. It has no name: it is
  made with `memfd_create`, which the library uses already (`MirroredBuffer`), and is passed to the other program over the socket.
- **There are two pieces, one written by each program.** A program's piece holds a ring buffer for the messages it sends, their marks, the
  reserved position, the flags it sets, and the position up to which it has read the other's ring buffer. The other program maps it for reading only.
- **Its size is fixed**, and set in the configuration. The program that makes it takes all of it from the operating system at once (`fallocate`), so that a shortage is found then, when a socket can still be used instead. It asks for no more than 1 GB, because the operating system sets no limit of its own on such memory, and would give it out until the machine had none left. Setting only the length takes
  nothing: in a trial `ftruncate` to 256 MB took no memory, and `fallocate` took all of it. Each program also touches every page before the first message, so that no message waits for one to be mapped.
- **It is sealed** so that neither program can shrink it or make it grow, and so that it cannot be mapped again for writing. It is made with `MFD_ALLOW_SEALING`, taken from the operating system, and mapped for writing by the program that made it. Only then are the
  seals added, all at once: `F_SEAL_SHRINK`, `F_SEAL_GROW`, `F_SEAL_FUTURE_WRITE`, and `F_SEAL_SEAL`, which stops any seal being added later. Without them, a program would be killed at the moment it touched a part that had gone. In the same trial, once it was
  sealed, shrinking it, freeing a part of it and mapping it for writing from another program were all refused, and the program that had made it could still write.
- **Both programs hold the memory from the moment the connection is made**, not from when the thread that uses it is told. Otherwise a program that
  is quick to lose the connection could release the memory before the other program's thread had begun to use it.

**The socket kept open beside the memory** is a Unix domain socket, the kind that joins two programs on one machine. An ordinary TCP connection cannot pass
the memory across, and a Unix domain socket cannot reach another machine, so a mistake in the configuration cannot join two programs that do not share one.

### Agreeing to use the memory {#shared_memory_set_up}

The two programs agree over the socket, before the application thread of either is told that there is a connection:

1. One program connects to the other's socket file. Each asks the operating system which user the other runs as, and closes the socket if it is not the one expected.
2. **Each says which run of the program it is**, and reads the same from the other, so that [failures are counted](#shared_memory_give_up) for the right run. Neither waits for the other before it sends this, and the time limit below covers it.
3. **Each sends an offer:** the version of the layout it was built with, the number of slots, and the memory for the messages it will send, sealed, with [the two descriptors by which its threads are woken](#shared_memory_wake). A program that could not make the memory says so in its offer.
4. **Each looks at the other's offer and sends an answer.** Before it maps anything, it checks that the version is its own, that the memory has the size, the kind and the seals it should have, and that the other two descriptors are Unix domain sockets of the kind used for waking. The
   answer is yes only if all of that is right, the memory could be mapped, and the program made memory of its own.
5. **Each reads the other's answer.** If both are yes, messages go through the memory. If either is no, they go through the same socket, after the answers, as they do through any socket now. The program raises an alarm, and closes every descriptor it was sent and every one it had made to send.

**Both always come to the same conclusion**, because both go by the same two answers. One of them may know it first and send a message at once. The message waits, in the memory or in the socket behind the answer, until the other has read the answer as well.

**The socket's file** is made by the program that listens, in a directory that only its owner and its group can reach, and both programs refuse any other directory. A program that is killed leaves its file behind. The next to listen there tries to connect to it first, and replaces the file only if the operating system
says that nobody is listening. `ExclusiveUse` keeps two copies of one program from starting at once, so the two cannot replace each other's. Linux allows a socket's path 107 characters, and the directory may be longer than that: each program opens the directory and names the file from there.

**There is no second connection to fall back to, and no change part of the way through.** A connection settles on one or the other when it is made, and keeps to it until it closes.

**If a program dies on the way**, its socket closes, and the operating system lets go of everything it had, including a descriptor sent and not yet received. The other gives the attempt up and connects again as it does now. **If a program stops and does not die**, the other
closes the socket when it has not finished agreeing within a time limit. There is one limit for the whole of it, from the socket being connected to the last answer being read, so a slow program cannot stretch it by being slow at each step. It is twice the lease period, as for [a message not completed](#shared_memory_time_limit). [A model](tla/findings.md#ring_buffer_set_up) with either program dying or stopping at any step confirms all of this.

If the socket's file cannot be made or reached at all, the program uses a TCP connection, as it does between machines, and raises the same alarm.

### Sending and receiving a message

The writer:

1. Works out how many slots the message needs, and looks how far the reader has read. If there are not enough free slots, the ring buffer is
   [full](#shared_memory_backpressure).
2. Reserves the slots, by moving on the reserved position. The true one is in the sending program's own memory, and a copy is
   published in the shared memory before anything is written into the slots.
3. Copies the message in, then its header, and last of all sets the mark.
4. Looks whether the reader is asleep, and wakes it if so.

The reader:

1. Looks at the mark of the next position. If the mark does not hold that position, the next message is not complete, and there is nothing to take.
2. Reads the header once, and refuses it if the length is impossible.
3. Copies the message into its own memory. It refuses what it copied if those slots have been reserved again meanwhile, or if the check value is not the one that
   goes with it.
4. Says how far it has read, which frees the slots, and only then decodes the message.

**The ordering asked of the processor** for each value both programs use:

| Value | Written with | Read with |
|---|---|---|
| Reserved position | `seq_cst` | `acquire`; when the reader decides whether to wake the writer the code uses `seq_cst`, though `acquire` would be enough |
| Words of the header and of the message | `release` | `acquire` |
| Mark | `seq_cst` | `acquire`; `seq_cst` for the second look before sleeping |
| Position up to which the reader has read | `seq_cst` | `acquire`; `seq_cst` for the second look before waiting for room; `relaxed` when the reader looks at its own |
| The two flags that say a thread sleeps | `seq_cst` | `seq_cst` |

Two pairs need `seq_cst`: the mark with the flag of a sleeping reader, and the position the reader has read up to with the flag of a waiting writer. In each, one thread writes the first and then reads the second, and the other does the opposite ([why](#shared_memory_wake_race)). When the reader decides whether to wake the
writer, it also reads the reserved position, to see whether the ring buffer is half empty. That read is not part of a pair, and `acquire` would be enough. On x86 the two are the same instruction.

**The marks are kept apart from the messages.** The reader cannot clear what it has read, because it may not
write there. If a mark sat among the messages, its place could hold bytes of an older message that happened to look like one. So the marks
have places of their own, where nothing else is ever written, and each holds the position it is for, so that one left from the last time round the ring buffer is
not taken for a new one.

**Who reads and writes.** The application threads do it themselves, without their reactor threads. That is where most of the saving is
([the parts of the time between two programs](a_shorter_round_trip.md#a_shorter_round_trip_parts)). The reactor threads look after the sockets, as they do every other.

## When messages arrive faster than they are taken {#shared_memory_backpressure}

This is usually called backpressure: a receiver that cannot keep up has to have some effect on the sender, or the messages between them grow without limit.

**The limits there are now**, with sockets, between a sequencer and an engine:

| Where messages wait | The limit | What happens at the limit |
|---|---|---|
| In the engine, commands read from the socket and not yet applied | 1,024 commands | The engine stops reading the socket, and TCP in the end holds the sequencer back |
| In the sequencer, commands its reactor thread cannot write yet | 65,536 messages or 32 MB, whichever comes first | The connection is closed |
| In the engine, reports not yet written to the leading sequencer | 4,096 reports, or 16 MB of them | The engine takes no more commands until they have gone ([pacing](../availability/pacing_the_engines_reports.md)) |

**With shared memory the ring buffer takes the place of the first two.** There is one place where messages wait, and one limit, its size.

### How a full ring buffer differs from a full TCP buffer {#shared_memory_full_compared}

Both have a fixed size, and both can be found to be full. What differs is who acts on it:

| | TCP | The ring buffer |
|---|---|---|
| Who finds that it is full | The operating system. The receiver stops reading, its buffer fills, then the sender's, and then a write is refused or waits | The writer, which looks before each message how far the reader has read |
| What happens then | A write that may wait is held up by the operating system. The venue's never wait: the reactor thread queues the message in the program's own memory, and closes the connection at the limit in the table above | Nothing happens by itself. The program decides, by the rules in the next section: it waits, sends less, or closes the connection. Nothing is overwritten, and no message is written in part |
| Where messages can wait | In both programs' queues and both of the operating system's buffers | In the ring buffer only |
| How full it is | Hard to know, because the messages are in several places | Known exactly at any moment, so a metric shows it filling |
| Two programs each waiting for the other to read | Possible with TCP too, when both send without reading | [Ruled out](#shared_memory_no_deadlock) by a rule in the design, which a model checks |

**So the outcome is the same for new commands.** The sequencer closes the connection to an engine that is too far behind, as it does now, at the same 32 MB. A catch-up is held back to the engine's own speed, and the engine stops taking commands while too many of its
reports wait, also as now.

### Who may wait, and who may not

| Writer | When the ring buffer is full |
|---|---|
| The sequencer's own thread, sending new commands | It never waits, because one engine must not hold up the venue (principle V11). It closes the connection, and the engine catches up |
| `WalReadingThread`, sending the commands of a catch-up | It waits for room. It has no other work, and this is what makes a catch-up go at the engine's own speed |
| The matching engine, sending reports | It does not wait inside a write. It stops taking commands at 4,096 reports, or 16 MB, that the sequencer has not taken, long before the ring buffer is full. If it were full all the same, the engine closes the connection |

A writer that waits sets a flag, looks once more, and sleeps. The reader wakes it when the ring buffer is no more than half full, and not at the first free slot, so
that the two do not wake one another for every message.

### Why the two directions cannot wait for one another {#shared_memory_no_deadlock}

Commands go one way and reports the other. If the sequencer waited for the engine to take commands, while the engine waited for the sequencer to
take reports, neither would ever go on. That cannot happen, because one side never waits: the sequencer's own thread, which takes the reports, never waits for
room to send a command. `WalReadingThread` may wait, but it is a separate thread, and the sequencer goes on taking reports meanwhile. So reports are always taken, the engine
always goes on, and room for commands always comes. **This is a rule the code must keep:** a thread that takes messages from one ring buffer never waits for room in another.

A [model](tla/findings.md#ring_buffer_both_ways) with messages going both ways confirms it, and finds both programs waiting for ever when the sequencer's own thread is allowed to wait.

### How large the ring buffer must be

- **Larger than the largest message**, or that message could never be sent: the connection would be closed, made again, and closed again for ever. A program refuses to start if the
  ring buffer could not hold the largest message the connection may carry.
- **Large enough for the longest pause to be ridden out.** 32 MB, the limit in force now, holds about 80,000 commands of 400 bytes. At 10,000 commands a second that is a pause of 8 seconds,
  and at 100,000 a second 0.8 of a second.
- **In the direction of the reports**, large enough for the 4,096 reports, or 16 MB of them, at which the engine pauses, and for those still to come from the command it is part of the way through, which cancels
  at most 2,000 orders before it looks again. The same model finds the ring buffer full when it is one slot smaller than that. 32 MB is more than ten times as large.

**Recommended: 32 MB for the commands and 32 MB for the reports**, which keeps the limit where it is now. Each of the two connections also has a ring buffer the other way, for the few messages that go against the stream, and 1 MB is plenty for that. So it comes to 66 MB on each machine, because only the sequencer and the engine that
share a machine use it, and none of it is given back while the connections last. Each of the sizes is a setting. Today's queues take memory only when messages wait.

### An engine that is always a little too slow

Its ring buffer fills, the connection is closed, it catches up, and it fills again. Each time the venue is told, and no order is lost, but it would go on all day. The same can happen
with sockets. A catch-up does not make it worse, because it goes at the engine's speed.

- **For the follower engine** the cost is that there is no engine ready to take over. That is a loss of resilience, and trading goes on.
- **For the leading engine** members wait for their answers, because the venue cannot go faster than the engine that leads.

Closing the connection of the leading engine is what happens now, and it stays so. The other choice is to take no new orders until the engine has caught up. That is a larger change to how the venue behaves, with questions of its own, such as what
becomes of orders a gateway has already accepted. It is worth studying only if this is seen to happen in use.

**Recommended:** each closing because of a full ring buffer is an Error in the log and raises an alarm, and a metric shows how full each ring buffer is, so that an operator sees it filling before it is full.

## What happens in each failure {#shared_memory_failures}

### A program dies

**What the other program sees.** The operating system closes the dead program's socket, and the other is told as it is now. In a test
the end of the connection arrived 68 microseconds after the program was killed, and the last message it had written could still be read.

**The rule for messages not yet read.** When a program is told that the connection is lost, it first reads every complete message left in the ring buffer,
as far as the first incomplete one, and only then acts on the loss. That is what a socket gives: what was sent before the end is read before the end.

**It decides at the start where to stop.** When it is told, it adds the number of slots in the ring buffer to its own position, and takes no message that starts there or later. No more than one ring buffer full of messages can be waiting, so it leaves none behind. A program that is still alive, and goes on
writing after its socket has closed, can therefore not keep the other reading. The published reserved position is not used for this, because the other program writes it, and a hostile one could set it as high as it liked.

| What dies | What becomes of the messages |
|---|---|
| The leading sequencer | Its engine reads the commands left in the ring buffer and applies them. That is safe, because the leader writes a command there only when principle V5 lets it send it: once the other sequencer holds it, or, while the leader trades alone, once that sequencer has been barred from leading (V4). So whichever sequencer leads next has it. The engine then asks the new leader for everything after the last command it applied |
| The leading engine | Its sequencer reads the reports left in the ring buffer, puts them in the WAL and forwards them. Reports that never got that far are sent by the engine that takes over, which has applied the same commands and keeps its own reports until the WAL holds the leader's ([both engines apply the WAL](../availability/both_engines_apply_the_wal.md), section 3.2) |
| The follower engine | Nothing is lost that matters. It catches up from the WAL when it returns |

Neither answer needs anything new. The venue has never been able to rely on the last messages of a dead program arriving.

**Who sends reports again when the connection for them closes and both programs live on:**

| The engine | The sequencer it was sending to | Who sends the reports that did not arrive |
|---|---|---|
| Leads | Follows | Nobody needs to. The leading sequencer has them by its own connection. The other only keeps copies, in case it takes the lead. If the leading sequencer died before its records arrived, it would be the same as the next row |
| Leads | Leads | The engine. When the connection is made again it asks the sequencer which report arrived last, and sends every later one, in order and under its own number, before any new one. The sequencer takes nothing more from the earlier connection once it has answered, so no report arrives twice |
| Follows | Either | Nobody needs to. A follower keeps its reports and sends none |

It is the same with sockets, where such a connection closes only for a fault. Shared memory closes one on purpose when its ring buffer is full, damaged or waited for too long, so it depends on the second row. Scenario 194 loses the reports of 50 orders on their way, over
sockets, and every one reaches the member once ([matching_engine.md](../venue/matching_engine.md)).

**A report has arrived when the sequencer's own thread has taken it into its own memory**, from where it writes it to the WAL, and not when it waits in a queue or in the ring buffer. It is safe from the death of that sequencer only once it is in the WAL. If the sequencer dies before the report is in the WAL, the one started in its place answers from its WAL, and the engine sends the report again.

**The engine keeps enough of them.** It keeps the most recent 100,000 reports, up to 160 MB, and stops taking commands when 4,096 wait, or 16 MB of them. The command it is part of the way through adds at most 4,000 more. The program does not compile if those come to more than 100,000, and the engine does not start if they, and the reports of the commands already in its queue, could take more than the 160 MB ([pacing](../availability/pacing_the_engines_reports.md)). If one of those needed is no longer kept, it says so at Error, with the numbers.

### The socket closes and both programs are still running

An administrator may close it, or a fault in one of the programs. **The socket decides:** when it closes, for whatever reason, the connection through the memory is over as well, even though the memory is sound. Each program is told, reads the
complete messages left, lets go of the memory, and connects again with a new socket and new memory. Neither ever goes on using memory whose socket has closed, because it would no longer be told if the other program died.

It is the same the other way round: a program that gives up on the memory, because it is full or damaged, closes the socket, and that is how the other learns of it. If it found the memory damaged, or waited too long for a message to be completed, it first says so on the socket, because [both programs count that](#shared_memory_give_up). If the ring buffer was full, it closes the socket and says nothing, so nothing is counted.

### A program dies while writing a message

The message was never marked as complete, so the reader never takes it. The socket closes, and the connection and its memory are finished
with. Half a message can never be taken for a whole one, as long as the mark is written after everything else. The processor and the
compiler have to be told to keep that order. A release store by the writer and an acquire load by the reader do so. The writer's store of the mark is `seq_cst`, which does all that a release store does, and is needed
for [waking a sleeping reader](#shared_memory_wake_race) as well.

### The sequencer and the engine on one machine both die

**The operating system counts who is using the memory, and no program does.** Each mapping and each open descriptor is one use, and the operating system ends them all when a program dies, however it dies. There is no count in the memory or in
either program that a sudden death could leave wrong. The memory is not freed while either program has it mapped, so a program in the middle of a copy when the other is killed goes on reading sound memory. The sockets by which
the programs wake one another are kept in the same way. When neither program has the memory, it is gone. It has no name, so nothing can open it again: the next connection has other memory. That is the reason for having no name: memory with
a name outlives the programs, and something would have to decide when it is safe to delete.

In a trial two programs shared 8 MB, passed from one to the other over a Unix domain socket, and copied into it and out of it without a pause. One of them, or both, were killed with `SIGKILL` at a random moment, 10,000 times over. No program left alive was
harmed: each went on using the memory, found it as it should be, and learned from the socket that the other had gone. No shared memory was left over. [Stage 2](#shared_memory_conditions) repeats this with the ring buffer itself.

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

**While it is frozen**, its socket says nothing, which a test confirmed. That is the same as now, and the leases deal with it.

- **A frozen reader** lets the ring buffer fill, and the writer then [closes the connection](#shared_memory_backpressure).
- **A frozen writer** sends nothing. If it was part of the way through a message, [the reader stops waiting for it after a time](#shared_memory_time_limit).

**When it goes on**, one of two things is true:

- **The other program has closed the connection.** What the frozen program writes goes into memory that the other no longer looks at. It is
  told of the loss and connects again, with new memory. It cannot reach the memory of any later connection, because it was never given it.
- **The connection is still open.** This is the case that matters: a sequencer that led, was frozen past its lease, and still has a connection to an
  engine. The sequencer checks its lease before it acts on anything, and scenario 128 shows that it acts on nothing it finds waiting. It could still be
  frozen between that check and the write. That is possible with a socket today. The time between the two is shorter here, because no
  other thread stands between them.

### A thread stops part of the way through a message {#shared_memory_time_limit}

If the sending thread stops after it has reserved slots and before the message in them is complete, that message is left pending, and the reader can take nothing after it. If the thread never goes on and its program stays alive,
the socket says nothing, and the connection would stop for ever.

So the reader looks at the published reserved position too. When slots have been reserved and the message there is still not complete **after a time limit**, the reader says so at Error and
closes the connection.

**Nothing but that thread's own messages waits.** The ring buffer has one writer, so a thread that is held up holds up only what it was about to send. A thread that stops for ever while it writes to a socket stops its messages in the same way,
and nothing closes that connection at all. So the limit is there for a thread that has stopped for good, and for a damaged mark. It need not be quick.

**The limit is twice the lease period** ([decision 5](#shared_memory_decisions)), which is 6 seconds with a lease period of 3. A sequencer whose thread is held up for longer than its lease has lost the right to lead, and its connections are about to be replaced whatever the reader does, so
closing one then costs nothing that was not lost already. A thread held up for a moment by the scheduler or by a page of memory being brought in is never taken for one that has stopped. The configuration refuses a limit that is not longer than the lease period.

**One case costs more.** The commands of a catch-up are sent by a thread of their own, `WalReadingThread`. If that one stops, the sequencer keeps its lease, and the engine that is catching up waits for the whole limit before it connects again. Trading goes on meanwhile.

**A sign of progress from the sender would add nothing.** The thread that would give it is the one that has stopped, and another thread that gave it for that one would hide what the limit is there to find. A limit worked out from recent times
would be shortest after a quiet spell, just when the next hold-up is the least like the ones before it.

**The limit is for one message, and not for the whole wait.** It is counted from when the reader first finds that message reserved and not complete, and begins again for the next. The reader never waits inside the call that takes a message: that call returns at once, and the thread goes on with its other work and
asks again. A reader that has nothing to do sleeps, and looks again once a second, so in the worst case it closes the connection about 2 seconds after the limit, which is 8 seconds in all.

If the thread stops before it has published that it reserved slots, that is the same as if it had stopped before it began: nothing waits for it.

### Shared memory keeps failing between two programs {#shared_memory_give_up}

Closing a connection and making another cures a single failure. If the cause is still there, the next connection fails as well, and each time the engine has to catch up. So two programs stop using shared memory between them when it has **failed three times within ten minutes**, and use a socket instead, with an
alarm for an operator ([decision 7](#shared_memory_decisions)). Three and ten minutes are settings.

| Counted as a failure | Not counted |
|---|---|
| A message with the wrong check value | A program that was killed, crashed or was started again |
| A position, a mark or a length that cannot be right | A change of leader |
| A message not completed within the [time limit](#shared_memory_time_limit) | An orderly stop, and the end of the day |
| | A ring buffer that is full because the reader is slow or frozen |

Damage never happens while two sound programs run on a sound machine. A message not completed in time could, but only if a thread were kept from running for 6 seconds during a copy that takes well under a microsecond, which means a machine so overloaded that an operator has to look at it anyway. A slow catch-up is not
counted, however slow: `WalReadingThread` waits for room before it reserves slots, and the limit runs only from when they are reserved. If that thread stops for good in the middle of a message, that is counted. So three failures mean a fault in a program or in the machine, and the socket then keeps the venue trading, a little slower, while somebody finds it. What is not counted either happens in ordinary use, or would happen with a socket too.

**It lasts until either program is started again, or the day ends.** The first thing each program sends on a connection is a number that says which run of the program it is, and neither makes its offer until it has read the other's. So a program that finds the other has been started again begins its count again before it
makes its offer, and that same connection can use shared memory. If the offers were made first, a program could refuse shared memory to one that had just been started again, and the connection would stay on a socket until it closed. The day ends when the venue's programs are stopped after the close. No program has to
detect that: the count is in its own memory only, and goes with it. Other pairs of programs go on using shared memory.

**Both programs count.** Either may find a failure, so the one that finds it says so on the socket before it closes it, and the other counts it when it reads that. If only the finder counted, the two could take turns, and shared memory would fail five times and not three. Two more rules follow:

- **Each program counts a connection once at most.** It keeps a flag for each connection that says whether it has counted it. If both find something wrong with the same connection, each adds one to its own count, and neither adds another when it reads what the other said.
- **A program reads the old socket to its end before it makes the next offer**, or it could offer memory again before it had heard of the third failure.

**Nothing new is needed to change to the socket.** A program that has counted enough says in its next offer that it has no memory, and [both then use the socket](#shared_memory_set_up). A hostile program could use this to make the venue slower. It can do so anyway, by offering no memory in the first place.

[A model](tla/findings.md#ring_buffer_give_up) confirms that shared memory never fails more often than the limit between the same two runs, and is never given up sooner.

### A connection is lost and made again quickly

The news that a connection has closed and the news of the next one reach a thread through its queue, some time after they happen. The next connection may itself have closed before the thread
hears of the first. Three rules keep that safe:

1. **Each connection has memory of its own**, so nothing from an old one is taken for something new.
2. **A receiver that is told of a new connection reads the old one to its end first, and never looks at it again.** Only then does it ask for what comes after the last command it applied. If it went on reading
   both, it could apply a command twice.
3. **Both programs hold the memory from the moment the connection is made**, and the last to let go releases it.

### A reader falls asleep just as a message arrives {#shared_memory_wake_race}

A reader that has found nothing for a while sleeps, and the writer has to wake it with a system call, by a byte sent on a [socket made for it](#shared_memory_wake).
To save that call while the reader is awake, the reader sets a flag to say that it is about to sleep, and the writer looks at the
flag after each message.

A flag alone is not enough. The message can arrive after the reader has last looked and before it sets the flag. The writer sees no
flag, and the reader sleeps with a message waiting. So:

1. The reader sets the flag, **looks at the ring buffer again**, and sleeps only if there is still nothing.
2. The writer marks the message as complete, and then looks at the flag.

One of them must then see what the other did. This needs the strongest ordering the processor offers (`memory_order_seq_cst` on both sides), because
otherwise a processor may let each look before its own write is visible to the other. An application thread also wakes by itself once a second,
so a mistake here would show as a delay of up to a second and not as a stop. That is a protection, not a substitute for getting it right.

**Each flag is set and cleared by the thread it is about, and by no other.** The reader sets the flag that says it sleeps, and clears it when it wakes or finds that it need not sleep. The writer does the same with the flag that says it waits for room. The thread that does the waking only reads the flag. So a thread may be woken
more than once for one sleep, which does no harm, and no flag is ever cleared by one thread as another sets it.

When the connection closes, the thread is woken by its own program, after the news has been put on its queue. A thread woken for no reason looks at everything again, and sleeps again.

### Waking the other program must never take long {#shared_memory_wake}

Each program makes two pairs of joined sockets (`socketpair`) for each connection, keeps one end of each, and passes the other ends across with its offer. One pair is for a thread that sleeps until there is a message, and the other for a thread that sleeps until there is room. The other program wakes it by sending one byte with `MSG_DONTWAIT`. If the socket is full, plenty of bytes are waiting to wake it already, and nothing is lost by not
sending another. A sleeping thread waits on its own socket of the two and on the `eventfd` of its own queue together.

**Why two pairs and not one:** in the sequencer, its own thread takes the reports, and `WalReadingThread` sends the commands of a catch-up, so both can be asleep at once. With one socket between them, the thread that woke first would read the byte that was meant for the other, and the other would sleep until its second had passed.
In a test with one socket put in on purpose, that is what happened.

An `eventfd` shared between the programs would be the simpler choice, and is ruled out. Whether a write to it may wait is a setting that both programs share, so a hostile program could change it, fill the counter, and stop the other's thread for ever at its next wake-up call. A trial did exactly that. With
`MSG_DONTWAIT` the choice belongs to each call and not to the socket, and the same trial could not make that call wait. To send a byte and read it takes 0.6 microseconds, where an `eventfd` takes 0.3. It is needed only when the other thread is asleep, and waking a thread takes several microseconds in any case.

### Two threads send on one connection {#shared_memory_one_writer}

In the sequencer, its own thread sends new commands to an engine, and `WalReadingThread` sends the commands of a catch-up on the same connection. They do so in turn and not at once: the sequencer's thread sends
an engine no orders while the engine is catching up.

**Decided: a ring buffer has one writer, and one thread at a time owns it.** Ownership passes with the message by which `WalReadingThread` tells the sequencer's thread that it has handed the engine over. Putting that
message on a queue and taking it off makes everything the first thread wrote seen by the second (`LockFreeMessageQueue` adds a message with a release store and takes it with an acquire load), the reserved position included, so nothing more is needed. There is no lock, and no two threads ever compete for a slot.

**Two messages the sequencer's thread may send during a catch-up** have to follow the same rule: `VoidedCommands`, which tells an engine which commands were given up, and `EnginePositionQuery`, which asks how far it has applied. While
`WalReadingThread` owns the writer, the sequencer's thread gives it these to send.

**If the rule were broken**, two messages would be written into the same slots. The check value would refuse the mixture and the connection would be closed, so the mistake would cost a catch-up and not a wrong order. In both
`RingBuffer` and `RingBufferAdversary` two threads that write at once are put in on purpose, and the models find the fault.

Letting both threads reserve slots at once was the alternative. It needs a compare-and-swap for every message, and a thread that stopped part of the way through a message would hold up what the other wrote after it.

### The connection closes while a thread is using the memory

The reactor thread learns that the socket has closed while an application thread, or the thread that reads the WAL, may be in the middle of a copy.
If the memory were released then, that thread would crash. So, within one program, each thread that uses the memory holds a share in it (`std::shared_ptr`), and the last to let go
unmaps it. If the program is killed instead, the operating system does so. `MessagesWaitingLimit` is shared between two threads in this way already. A thread that writes after the loss writes into memory
nobody reads, which does no harm.

### A faulty program damages the memory {#shared_memory_damage}

**A stray write into the other program's piece** cannot happen, because it is mapped for reading only. In a test such a write killed the faulty program and
nothing else.

**A stray write into a program's own piece** can damage its marks, its headers, its messages and its positions. So neither program trusts what it finds:

| Check | What it catches | Needed? |
|---|---|---|
| The check value is worked out from the message's position, its length and its content together | A changed price, or any other change to a message; a wrong length that is still possible, which would make the reader step over a message without noticing; a header left from an older message; and a mixture of two messages | Yes |
| The sender reserves from a position in its own memory, and only publishes a copy | A published position that has gone back, which would make the sender overwrite messages not yet read | Yes |
| The [time limit](#shared_memory_time_limit) | A damaged mark, or a reserved position that is too high, either of which makes the reader wait for a message that never comes | Yes |
| The reader, finding no message, looks whether the position it published is still the one it wrote | A position that has gone back a little, to one a writer can believe. A writer that waits then finds the ring buffer full, the reader finds it empty, and both wait for ever | Yes |
| After a copy, the reader looks whether the slots have been reserved again | A message overwritten while it was being copied, because the reader's own position was damaged. While the memory is sound it never refuses a good message: the writer cannot reserve slots the reader has not freed, and the reader frees them only after this look. If the position the reader published has been damaged, it may refuse a message whose content is still good, which is right, because something is wrong. The check value finds it too | No, but it does not depend on a checksum, which a mixture could pass by chance once in four thousand million times |
| The length is possible | A copy that goes past the end of the reader's own memory. It has to be looked at before the copy, and the check value can only be worked out after it | Yes |
| The mark is not later than the one expected; the reader's position has not gone back or past what was reserved | The same damage, sooner | No, but they cost almost nothing and say what is wrong |

**A thread that sleeps also wakes by itself once a second and looks again.** If the flag by which it says that it sleeps were damaged, nobody would wake it.

If a check fails, the program says so at Error and closes the connection. "Needed" means that the model finds a message lost, or a connection stopped for ever, when that check is taken away.

**The checksum of the content** is CRC-32C, which protects the records of the WAL already, worked out by the processor's own instruction (`Crc32c`). Each end works it out once: the sender from the message it is given
and not from the copy it has made, the reader from its own copy. For a message of 400 bytes that takes 28 nanoseconds. TCP over the loopback interface does not check it: the operating system leaves the checksum out there.

**What this does not catch:**

- **A message that was wrong before it was sent.** The checksum is then of the wrong message.
- **Two pieces of damage at once, if they hide that a message is missing.** With a mark damaged, and the published reserved position too, the reader sees nothing to wait for. If nothing more is ever sent, nobody notices. The
  next message shows it. Two pieces of damage never make the reader hand on a message that is not the next one, whole: [the model](#shared_memory_models) has every two at any two moments, for a few messages, and
  the [test of the code](#shared_memory_stage_one) the same, for the values that say where messages are and whether they are complete. With more than two, it is the checksum that decides, and damage that happened to match it would pass.

### One of the two programs is hostile {#shared_memory_hostile}

Damage is an accident. An attacker who has taken over the sequencer or the matching engine chooses the worst value at the worst moment, changes several at once, and can work out a check value, which is not a secret. A checksum finds accidents.
None of the checks above is a defence against that by itself.

**Who can reach the memory.** Somebody who reaches the venue only over the network, such as a hostile member, cannot. They choose what is in their orders and how fast they send them, so the matching engine must check every message as it does one from
a socket, and what is said about [messages arriving faster than they are taken](#shared_memory_backpressure) must hold when it is done on purpose. Somebody who runs programs as the same user as the venue can read and change its
programs directly, with or without shared memory. The defence against that is to run each program as a user of its own.

**What is promised.** A hostile program can send false messages, or stop, or make the venue use a socket. It could do all of that over a socket too. It cannot make the other program read or write outside the shared memory, stop with an error, or go on for ever,
and it cannot see any other memory of that program. That needs these rules:

| Rule | What it prevents | State |
|---|---|---|
| Each value from the other program is read once, into the reader's own memory, and only that copy is checked and used | A value that is right when it is checked, and wrong when it is used | Built and tested |
| Every length and position is checked against limits of this program's own before it is used, sums included | Reading or writing outside the memory, and a sum too large for its type | Built and tested |
| Nothing waits for the other program inside a loop | A program that is kept busy for ever | Built and tested |
| Waking the other program is a call that [cannot wait](#shared_memory_wake) | A thread stopped for ever by a wake-up call | Built and tested, in `SharedMemoryConnection` |
| When the connection has closed, the place to stop reading is [fixed at the start](#shared_memory_failures), from this program's own numbers | A program kept busy by another that goes on writing | Built and tested |
| No more descriptors are taken from the socket than the design names, and any others are closed | A program that runs out of descriptors | Built and tested, in `SharedMemoryAgreement` |
| The memory is sealed with `F_SEAL_FUTURE_WRITE` by the program that made it, before it is passed on | The other program mapping for writing what it was given to read | Built and tested, in `SharedMemory` |
| A program accepts memory only if its size, its kind and its seals are the ones expected, and looks at them before it maps it | Memory that is made shorter later, which would kill the program that reads it | Built and tested, in `SharedMemory` |
| The socket's file is in a directory only the venue's users can reach, and each end asks the operating system which user the other is (`SO_PEERCRED`) | A stranger taking the place of one of the two programs | Built and tested, in `UnixSocketFile` and `SharedMemoryAgreement` |
| Nothing is written into the memory but the messages and the values the design names, and slots not yet used are zero | The other program seeing something it was not sent | To be built |

**A hostile program can pass its own end of the connection as a descriptor for waking it.** The other then keeps that end open, and is not told when the hostile program dies. That is the same to it as a hostile program that stops, which the time limits and the leases already deal with.

The last rule is one for the honest program to keep, and does not limit the hostile one. The hostile program is allowed to read the whole of the other's piece of memory, so nothing but this rule keeps something it was not sent out of its sight.

**How it is shown that the shared memory gives a hostile program nothing more.** A program learns of the shared memory only through its reads. So whatever the other does to the memory, at whatever moment, is the same as each read returning a value of the other's choice. `SharedRingBufferAnyValueTest` runs the
real reader and the real writer with every read returning each of eight values: the right one, and those at and just beyond every limit it is compared with, where the code could go one way or the other. It tries every combination, two messages one after another for the reader and three for the writer, over a million in all.
Whatever the reads return:

- The reader hands on only its own copy of the bytes it read, never longer than it allows, for the next message and no other, and with the check value that goes with it. It never moves past a message it has not taken, and does not look again at memory it has found damaged.
- The writer never writes over a slot that the reader has not said is free, and never believes a reader that went back, or that read what was not sent.
- Every call ends after no more than 20 uses of the shared memory, with messages of up to seven words. Nothing it reads can make it go on longer.

This rests on an assumption about values between those tried, which no check enforces: whoever changes the reader or the writer has to keep to it. The code compares each value with its limits and does nothing else with it before it is accepted, so the others go the same way as one of the eight.

`SharedRingBufferHostileTest` has one program write anything it likes into its own part of the memory, before every use the other makes of it, with check values that are right. It is run with the compiler's checks for memory used
wrongly and for sums that overflow.

### The memory cannot be set up

It could fail because there is not enough memory, or because the two programs are from different builds and do not agree on the layout. Then the messages go through the socket and an alarm is raised
([decision 1](#shared_memory_decisions)). [Agreeing to use the memory](#shared_memory_set_up) says how both come to know it.

### Which computers this is for {#shared_memory_computers}

**Processors of the x86-64 kind**, which is all the venue is built for. The code asks the compiler for each ordering it needs and does not count on what x86 gives for nothing, but it has been tested on nothing else, and the models of late writes describe x86 only.

**A machine with one or more NUMA nodes.** On a machine with several, each node has memory of its own, and reading another's takes longer. The messages are right wherever the memory is, and only the time changes. The two threads that use a ring buffer should run on cores of one node, and the memory is then taken
from that node, because the program that makes it touches every page first. The development machine has one node, so the cost of getting this wrong has not been measured. It is slower and not a failure, and an operator would see it in `order_path_elapsed_nanoseconds`.

**Positions do not run out.** They are 64-bit counts of slots. At a million slots a second they last 290,000 years.

## What else the change affects

- **Other messages must not be kept waiting.** The application thread would have two places to look: the ring buffer, and its queue, which holds everything
  else, the timers that renew its lease included. The rule: it takes messages from the ring buffer until there are none, or it has taken 64, or a millisecond has passed, whichever comes first, then does the same with the queue, and so on in turn. It sleeps only
  when it has found both empty, one after the other, after setting its flag. So a timer waits for at most a millisecond and one command, and whatever is before it in the queue. A lease lasts for seconds, and its rules are applied every tenth of a second. A command that cancels many orders is already divided into pieces, between which the thread
  looks at its queue.
- **A connection's events keep their order.** Being told that a connection is made or lost still comes through the queue. The thread reads the ring buffer only
  between the two, except for the last reading described above.
- **An application thread that is asleep has to be woken**, which takes several microseconds. See [decision 2](#shared_memory_decisions).
- **The tests that cut a connection would stop working on this one.** `libblock_sends_to_ports.so` replaces the calls that write to a socket, and
  scenarios use it to discard an engine's reports. The ring buffer needs a way for a test to discard the messages of one connection, and another to make it count as full, or those scenarios would pass without testing anything.
- **ThreadSanitizer cannot see two programs at once.** The ring buffer has to be tested with both ends in one program as well.
- **Four metrics are added:** how full each ring buffer is, how long slots stay reserved before their message is complete, whether each connection uses shared memory or a socket, and how many connections through shared memory have failed.
- **Four metrics** would measure nothing on this connection, and need replacing: `reactor_command_latency_nanoseconds`,
  `reactor_send_path_nanoseconds`, `reactor_receive_path_nanoseconds` and `itc_queue_latency_nanoseconds`. `order_path_elapsed_nanoseconds` goes on
  working, because both programs read the same clock.

## What the models have checked {#shared_memory_models}

The design is written in TLA+, a language for describing how a system may behave, and checked by its model checker, TLC. TLC tries every order in which the steps of all the threads can happen,
for a small number of threads, slots and messages. Each model has also been given faults on purpose, and finds every one. The details are in the [findings](tla/findings.md#ring_buffer).

| Model | What it allows | What it shows |
|---|---|---|
| `RingBuffer` | Two threads that take turns to write, and a reader, messages of one to three slots, the sending program dying at any step | Every message is received whole, once and in order, and every message complete before a death is still read |
| `RingBufferSleep` | Threads sleeping and waking, writes seen late as on an x86 processor, either program dying at any step | No thread sleeps for ever with something to do, and every thread learns that the other program has died |
| `RingBufferAdversary` | Both of those together, with the writing handed over between any two messages, threads woken for no reason, a writer that closes the connection when the ring buffer is full, and one value overwritten with any other | The same, all at once, and a connection is never closed as damaged when nothing is |
| `RingBufferReconnect` | Connections closed at any step, with the news arriving late and in either order, a sender frozen in the middle of a copy, and messages damaged before the connection closes or after it | Each command is applied once and in order, and no memory is used after it has been released |
| `RingBufferDamage` | One value in the memory overwritten with any other at any step | Every message handed on is the next one, whole, and the connection never stops without anyone noticing. With two values overwritten, the first still holds and the second does not |
| `RingBufferSetUp` | Two programs saying which run they are and agreeing whether to use the memory, either of them unable to, dying or stopping at any step | Both settle on the same, a program that has been started again is never refused for failures before that, nothing sent is left behind, no memory is left over, and neither waits for ever |
| `RingBufferGiveUp` | Connections that fail, with either program or both finding the failure, that close for other reasons, and programs started again at any step | Shared memory never fails more often than the limit, and is not given up sooner |
| `RingBufferBothWays` | Commands one way and reports the other, at any speeds, during a catch-up and after it | The two directions never wait for one another for ever, and a catch-up never closes the connection |

**The sizes covered**, every one without a fault found:

| Model | Threads that take turns to write | Size of the ring buffer | Messages from each | Distinct states |
|---|---|---|---|---|
| `RingBuffer` | 2 | 4 slots, messages of up to 2 | 4 | 6,120,788 |
| `RingBuffer` | 2 | 5 slots, messages of up to 3 | 3 | 4,100,962 |
| `RingBuffer` | 2 | 3 slots, messages of up to 2 | 3 | 307,084 |
| `RingBufferSleep` | 1 | 4 messages | 20 | 59,202 |
| `RingBufferAdversary`, nothing damaged | 2 | 2 messages | 2 | 256,085 |
| `RingBufferAdversary`, one value damaged | 1 | 2 messages | 3 | 280,103 |
| `RingBufferAdversary`, one value damaged | 2 | 2 messages | 1 | 360,348 |
| `RingBufferAdversary`, one thread stopping for ever | 2 | 1 message | 2 | 99,656 |
| `RingBufferDamage`, one value damaged | 1 | 5 slots, messages of up to 3 | 5 | 3,075,370 |
| `RingBufferDamage`, two values damaged | 1 | 3 slots, messages of up to 2 | 3 | 674,411 |
| `RingBufferReconnect` | 1 | not limited | 4 commands, over 4 connections | 46,083 |
| `RingBufferReconnect`, two messages damaged | 1 | not limited | 4 commands, over 4 connections | 590,932 |
| `RingBufferGiveUp` | none are sent | none | 3 failures, with each program run 3 times | 1,001 |
| `RingBufferSetUp` | 1 each way | not limited | 12 | 3,633,782 |
| `RingBufferBothWays` | 2 for commands, 1 for reports | 8 commands and 13 reports | 80 commands, each with up to 6 reports | 55,253 |

**What the models and the tests found.** Five parts of the design above come from them, or from trying to break the design while writing them: the check value, the reading of the reserved position after a copy, the sender's
own copy of that position, holding the memory from the moment the connection is made, and the reader's look at the position it published. That last one was found by a test of the code, in a case no model had: a value damaged while a writer waits for room. The models have it, and `RingBufferAdversary` has damage together with every other failure of a single connection.

**What no model checks:**

- **The C++.** A model checks the method and not the code. The [tests](#shared_memory_stage_one) check the code.
- **Larger sizes than those above.** A fault that needs more threads, slots or messages would not be found.
- **That the C++ asks the processor for the right ordering.** `RingBufferSleep` and `RingBufferAdversary` show which orderings are needed on an x86 processor. Processors that reorder one write with another are not covered.
- **Everything at once with reconnecting, or with messages going both ways.** Those are separate models.
- **A hostile program**, which may change many values together, again and again. The [tests of the code](#shared_memory_hostile) have one, and try the values it could choose on the code itself, which shows more than a model of the code would.
- **Speed, and how long anything takes.** A time limit in a model passes at any moment it is allowed to.

## How the code is to be checked

### The ring buffer by itself {#shared_memory_stage_one}

The code is `SharedRingBufferWriter` and `SharedRingBufferReader`, with the two parts of the memory in `SharedRingBufferSenderPart` and `SharedRingBufferReaderPart`. It is tested with both ends in one program:

- **Each rule by itself** (`SharedRingBufferTest.cpp`). A test can act between any two steps of a thread, so each race and each kind of damage is made to happen on every run.
- **In every order** (`SharedRingBufferEveryOrderTest.cpp`). The writer and the reader run the real code, one at a time, and the test chooses which goes on before every single use of the shared memory. It tries every choice, as TLC does for a model,
  with no limit on how often one interrupts the other. It does so with nothing wrong, with the sending program dying or a thread stopping for ever at any point, and with any one value damaged at any point, every word of the messages included, for four mixtures of short and
  long messages. For a smaller mixture it damages every two of the values that say where messages are and whether they are complete, both at one moment, at every moment. A longer test, run when the ring buffer is changed and not in every build, damages every two of them at any two moments, over 120 million orders, and finds nothing. The test fails if a damage never struck while a thread was asleep, while the writer waited for room, or while a
  message was unfinished. `check_standards.py` refuses a use of the shared memory that the test could not act before.
- **Against a hostile program** (`SharedRingBufferAnyValueTest.cpp` and `SharedRingBufferHostileTest.cpp`), described [above](#shared_memory_hostile).
- **As hard as it can be run** (`SharedRingBufferStressTest.cpp`), with a few slots, so that it is nearly always full or empty, and every thread held up at random between its steps: two threads that take turns to send, and a reader, that
  sleep and wake one another; both ends deciding to sleep within a few nanoseconds of one another, millions of times; commands and reports going opposite ways; and one value chosen at random damaged.
- **ThreadSanitizer** finds nothing. Everything in the shared memory is atomic, so the test also passes ordinary memory from the writer to the reader, and from each sending thread to the other. ThreadSanitizer does report races on that when the orderings are weakened, or the hand-over is left out, on purpose.

More than twenty faults have been put into the code on purpose, among them each ordering weakened and each needed check taken away, and the tests catch every one. The every-order test shows nothing about the orderings asked of the processor, because in it every step is seen by all at once. The stress tests and ThreadSanitizer are for those.

**How long a message takes.** With both ends in one program, both awake, and each on a core of its own, a message of 400 bytes takes 0.23 microseconds from one thread to the other, and 0.27 at the 99th percentile. The checksum is about 0.015 of that. That is the ring buffer
alone. It leaves out everything a program does before and after, and is not the time the venue would take.

### Between two programs {#shared_memory_stage_two}

**The time for a message of 400 bytes to go from one program to another**, each on a core of its own, passing one message back and forth. Three runs of 58,000 round trips differ by 0.04 microseconds at most in the median. The figures are half a round trip, in microseconds:

| | Median | 99th percentile |
|---|---|---|
| Shared memory, both threads awake | 0.24 | 0.27 |
| A TCP socket, both threads awake | 2.96 | 3.64 |
| Shared memory, each thread asleep until the message comes | 2.12 | 2.53 |
| A TCP socket, each thread asleep until the message comes | 4.17 | 4.81 |

**So the memory itself saves about 3 microseconds of a crossing, and a crossing in the venue takes 20.** [Most of the 20](a_shorter_round_trip.md#a_shorter_round_trip_parts) is spent passing the message between application threads and reactor threads, and in the reactor threads' other work. Shared memory saves that only because the application threads
use it themselves. An application thread that reads and writes a socket itself saves much of it too. [A trial in the venue](a_shorter_round_trip.md#a_shorter_round_trip_direct_sockets) compares the three: shared memory saves 27 microseconds over the two crossings, and direct sockets 22, but direct sockets lower the highest rate by about 30% and shared memory does not.

### The venue, by scenarios

Each is made to fail on purpose:

| Scenario | What it must show |
|---|---|
| The leading sequencer is killed under load | Every accepted order is answered once |
| The leading engine is killed under load | Every report reaches its member |
| Both are killed together, and started again | They connect again, and no memory is left over |
| Each is frozen past its lease, then let run | Nothing is acted on after the lease has gone, and a new connection has new memory |
| The follower engine is frozen under load | The ring buffer fills, the connection is closed with an alarm, orders are not held up, and the engine catches up |
| A program is killed part of the way through a message | The other never takes that message |
| The socket is closed while both programs run | Both let go of the memory, connect again with new memory, and no order is lost |
| A thread is held up for ever part of the way through a message | The connection is closed at the time limit, and trading goes on |
| Each value the checks answer for is damaged in turn | The connection is closed with an Error, no order is lost, and trading goes on |
| The connection for reports is closed under load while both leaders live on | Every report reaches its member |
| The memory cannot be made | An alarm is raised, and orders are answered by way of a socket |
| Shared memory fails three times within ten minutes | An alarm is raised, the two programs use a socket, no order is lost, and they use shared memory again when one is started again |
| The two leaders are on different machines | Orders travel by the socket, and are answered |
| An engine is kept a little too slow all the time | Alarms are raised, memory does not grow, and no order is lost |
| The ring buffer is the smallest the program accepts, under a full load with cancels of many orders | It fills over and over, neither direction waits for the other for ever, and every order is answered |
| Sequencers and engines are killed and frozen at random moments, over and over under load | Every accepted order is answered once, and both WALs agree. The random choices are recorded, so that a failure can be repeated |

## What must be true before it replaces a socket {#shared_memory_conditions}

Speed is not enough. Shared memory is adopted for programs on one machine only when all of these are true:

1. **Every combination of failure has an answer.** `shared_memory_failures.toml` lists each thing that can fail, each way it can fail, and what the other threads are doing at the time. Each answer says what must happen, and names the test that shows
   it, or the stage in which it is to be built. In every build `check_shared_memory_failures.py` refuses a combination without an answer, and one of a finished stage that has only a plan. It takes the values in the memory from the code, so that
   a new one cannot be added without its answers. It cannot tell that a whole kind of failure is missing from the lists, which is what condition 4 is for.
2. **Each protection has been taken away on purpose, and something failed.**
3. **Every rule against a [hostile program](#shared_memory_hostile) is built and tested**, with two real programs.
4. **Random killing, freezing and damage, for hours, finds nothing.** Either program, and both together, are killed thousands of times at random moments, in the middle of a message, of a hand-over and of making or closing a connection. Each time the survivor
   goes on, the next connection works, and no memory, descriptor or socket file is left over. If it finds something, the table was incomplete, and the table is corrected as well as the code.
5. **Every scenario of the venue passes with it**, and with a socket in its place.
6. **[Reports that were on their way when a connection closed](#shared_memory_failures) are sent again**, with both programs still running.
7. **The saving has been measured in the venue**, and is worth having.

That the compiler, the processor and the operating system do what their documentation says is assumed. What is lost if two things fail at once is covered only for the pairs the table lists.

## What is least certain {#shared_memory_least_certain}

1. **The time limit for a message that has been reserved and not completed.** [Twice the lease period](#shared_memory_time_limit) is where the trial starts. The trial measures the longest time from reserving slots to completing the message, with every core of the machine kept busy, to show how far from the limit that is.
2. **How long a thread takes messages before it looks at its queue.** 64 messages or a millisecond is where the trial starts. It measures how late the timers of the lease are under full load, with the ring buffer never empty.
3. **How often a ring buffer fills and closes the connection, over and over**, with an engine a little too slow. The last stage of the trial measures what it costs the members of a venue.
4. **Whether the saving is worth it.** It is at most about 40 microseconds of a round trip of 120 to 140, on one of the venue's connections, and it adds lock-free code that must be right.
   Only the measurements can say, and the shared memory is not adopted without them.

## Decisions {#shared_memory_decisions}

Made by Andrew, on 30 December 2026 unless another date is given.

1. **If the memory cannot be set up, the program uses a socket, raises an alarm, and goes on trading.** The venue is then correct and slower. A
   program that refused to start would turn a loss of speed into a loss of service.
2. **The trial is measured with the application threads of the sequencer and the engine kept awake, and with them allowed to sleep.** If the
   thread that reads the ring buffer is asleep, each message has to wake it, and part of the saving is lost. Kept awake, each uses a core: one more for the
   leading sequencer and one more for the leading engine, on the same machine. **Which of the two it is, is a required setting, and its first value lets them sleep.** Decided on 2 January 2027, with [the figures](a_shorter_round_trip.md#a_shorter_round_trip_awake):
   kept awake, the median the client sees is 5 microseconds lower, but the 99th percentile is no better and the highest rate is lower.
3. **The ring buffer has one writer, which one thread at a time owns**, without a lock, as [described above](#shared_memory_one_writer).
4. **Every message has a checksum over the whole of it**, position and length included.
5. **A message reserved and not completed is waited for during twice the lease period**, and then the connection is closed. Decided on 31 December 2026.
6. **[Reports on their way when a connection closes](#shared_memory_failures) are sent again before the venue uses shared memory at all.** This is [BUG-0412](../bug_list.md#bug_0412), a defect with sockets too, and is fixed for both. Decided on 31 December 2026.
7. **Two programs whose shared memory has failed three times within ten minutes use a socket**, until one of them is started again or the day ends, and an operator is told. [What counts as a failure](#shared_memory_give_up) is listed above. Decided on 31 December 2026.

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

A [later measurement](a_shorter_round_trip.md#a_shorter_round_trip_parts), under a load of another shape, divides each of those two stages into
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

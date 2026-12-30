# Shared Memory Between Programs on One Machine {#shared_memory_between_programs}

**Only the ring buffer itself is built, and the venue does not use it.** This document holds an idea, what is known that bears
on it, a design for it, and what that design does in each failure. The answers come from reading the code, from models, from [tests of the ring buffer](#shared_memory_stage_one) and from a small test of what the
operating system does. They have not been tested in the venue.

**In short:** every failure studied has an answer, and most of the answers are the same one. When anything about the memory is in
doubt, the connection is closed, and the venue already recovers from a closed connection between a sequencer and an engine. The design has
been checked by [six models](#shared_memory_models), which found faults in it that are now corrected. Andrew's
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
| Writer | A thread that puts messages in. There may be two, both in the sending program |
| Reader | The one thread, in the other program, that takes messages out |
| Position | A count of slots from the start of the connection. It only goes up. In the example C starts at position 3 and the next message at position 6, although there are only five slots |
| To reserve | To claim the slots for a message before copying it in, so that no other writer uses them |
| Mark | A number, one for each slot, by which a writer says that the message starting there is complete. Other descriptions of such queues call it the slot's sequence number. It is not called that here, because a sequence number in this venue is a command's place in the WAL |
| Header | What stands in front of each message: its length, and a check value |
| Full | There are not enough free slots for the next message |

### The memory

- **Each connection has memory of its own**, made when the connection is made and never used for another. It has no name: it is
  made with `memfd_create`, which the library uses already (`MirroredBuffer`), and is passed to the other program over the socket.
- **There are two pieces, one written by each program.** A program's piece holds a ring buffer for the messages it sends, their marks, the
  reserved position, the flags it sets, and the position up to which it has read the other's ring buffer. The other program maps it for reading only.
- **Its size is fixed**, and set in the configuration. The whole of it is allocated when it is made, and sealed so that neither
  program can shrink it. Without that, a shortage of memory, or a shortened file, would kill a program later, at the moment it touched
  the missing part.
- **Both programs hold the memory from the moment the connection is made**, not from when the thread that uses it is told. Otherwise a program that
  is quick to lose the connection could release the memory before the other program's thread had begun to use it.

**The socket kept open beside the memory** is a Unix domain socket, the kind that joins two programs on one machine. An ordinary TCP connection cannot pass
the memory across, and a Unix domain socket cannot reach another machine, so a mistake in the configuration cannot join two programs that do not share one.

### Sending and receiving a message

The writer:

1. Works out how many slots the message needs, and looks how far the reader has read. If there are not enough free slots, the ring buffer is
   [full](#shared_memory_backpressure).
2. Reserves the slots with a compare-and-swap: one processor instruction that moves the reserved position on only if no other writer has moved it since it was
   read. If another has, it starts again. The true reserved position is in the sending program's own memory, and a copy is
   published in the shared memory before anything is written into the slots.
3. Copies the message in, then its header, and last of all sets the mark.
4. Looks whether the reader is asleep, and wakes it if so.

The reader:

1. Looks at the mark of the next position. If the mark does not hold that position, the next message is not complete, and there is nothing to take.
2. Reads the header once, and refuses it if the length is impossible or the check value is wrong.
3. Copies the message into its own memory, and then looks at the published reserved position. If those slots have been reserved again meanwhile, what it copied may
   be part of two messages, and it refuses it.
4. Says how far it has read, which frees the slots, and only then decodes the message.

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
| In the engine, reports not yet written to the leading sequencer | 4,096 reports | The engine takes no more commands until they have gone ([pacing](../availability/pacing_the_engines_reports.md)) |

**With shared memory the ring buffer takes the place of the first two.** There is one place where messages wait, and one limit, its size.

### Who may wait, and who may not

| Writer | When the ring buffer is full |
|---|---|
| The sequencer's own thread, sending new commands | It never waits, because one engine must not hold up the venue (principle V11). It closes the connection, and the engine catches up |
| `WalReadingThread`, sending the commands of a catch-up | It waits for room. It has no other work, and this is what makes a catch-up go at the engine's own speed |
| The matching engine, sending reports | It does not wait inside a write. It stops taking commands at 4,096 reports that the sequencer has not taken, long before the ring buffer is full. If it were full all the same, the engine closes the connection |

A writer that waits sets a flag, looks once more, and sleeps. The reader wakes it when the ring buffer is no more than half full, and not at the first free slot, so
that the two do not wake one another for every message.

### Why the two directions cannot wait for one another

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
- **In the direction of the reports**, large enough for the 4,096 reports at which the engine pauses, and for those still to come from the command it is part of the way through, which cancels
  at most 2,000 orders before it looks again. The same model finds the ring buffer full when it is one slot smaller than that. 32 MB is more than ten times as large.

**Recommended: 32 MB for each direction**, which keeps the limit where it is now. That is 64 MB on each machine, because only the sequencer and the engine that share a machine use it, and none of it is given back while the
connection lasts. Today's queues take memory only when messages wait.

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

| What dies | What becomes of the messages |
|---|---|
| The leading sequencer | Its engine reads the commands left in the ring buffer and applies them. That is safe, because the leader writes a command there only when principle V5 lets it send it: once the other sequencer holds it, or, while the leader trades alone, once that sequencer has been barred from leading (V4). So whichever sequencer leads next has it. The engine then asks the new leader for everything after the last command it applied |
| The leading engine | Its sequencer reads the reports left in the ring buffer, puts them in the WAL and forwards them. Reports that never got that far are sent by the engine that takes over, which has applied the same commands and keeps its own reports until the WAL holds the leader's ([both engines apply the WAL](../availability/both_engines_apply_the_wal.md), section 3.2) |
| The follower engine | Nothing is lost that matters. It catches up from the WAL when it returns |

Neither answer needs anything new. The venue has never been able to rely on the last messages of a dead program arriving.

### The socket closes and both programs are still running

An administrator may close it, or a fault in one of the programs. **The socket decides:** when it closes, for whatever reason, the connection through the memory is over as well, even though the memory is sound. Each program is told, reads the
complete messages left, lets go of the memory, and connects again with a new socket and new memory. Neither ever goes on using memory whose socket has closed, because it would no longer be told if the other program died.

It is the same the other way round: a program that gives up on the memory, because it is full or damaged, closes the socket, and that is how the other learns of it.

### A program dies while writing a message

The message was never marked as complete, so the reader never takes it. The socket closes, and the connection and its memory are finished
with. Half a message can never be taken for a whole one, as long as the mark is written after everything else. The processor and the
compiler have to be told to keep that order (a release store by the writer, and an acquire load by the reader).

### The sequencer and the engine on one machine both die

The operating system frees the memory once no program has it. In a test, 256 MB was held while one of the two programs was alive and none after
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

Messages are read in the order their slots were reserved. So if a writer reserves slots and is then held up, the reader waits at that message, and every later one waits behind it, even
those the other writer has completed. If the thread never goes on and its program stays alive, the socket says nothing and the connection would stop for ever.

So the reader looks at the published reserved position too. When slots have been reserved and the message there is still not complete **after a time limit**, the reader says so at Error and
closes the connection. The limit must be far longer than a thread is ever held up in normal running, because closing a healthy connection costs a catch-up. One second is proposed, to be settled by the trial.

A sending thread takes slots in its own program's memory first, and then publishes that they are taken, which is what starts the reader's clock. If it stopped for ever between the two, the reader would see nothing reserved, and another
sender could find the ring buffer full and wait for ever. So a sender that finds it full publishes what has been reserved, whoever reserved it, before it waits.

### A connection is lost and made again quickly

The news that a connection has closed and the news of the next one reach a thread through its queue, some time after they happen. The next connection may itself have closed before the thread
hears of the first. Three rules keep that safe:

1. **Each connection has memory of its own**, so nothing from an old one is taken for something new.
2. **A receiver that is told of a new connection reads the old one to its end first, and never looks at it again.** Only then does it ask for what comes after the last command it applied. If it went on reading
   both, it could apply a command twice.
3. **Both programs hold the memory from the moment the connection is made**, and the last to let go releases it.

### A reader falls asleep just as a message arrives

A reader that has found nothing for a while sleeps, and the writer has to wake it with a system call, through an `eventfd` passed across with the memory.
To save that call while the reader is awake, the reader sets a flag to say that it is about to sleep, and the writer looks at the
flag after each message.

A flag alone is not enough. The message can arrive after the reader has last looked and before it sets the flag. The writer sees no
flag, and the reader sleeps with a message waiting. So:

1. The reader sets the flag, **looks at the ring buffer again**, and sleeps only if there is still nothing.
2. The writer marks the message as complete, and then looks at the flag.

One of them must then see what the other did. This needs the strongest ordering the processor offers (`memory_order_seq_cst` on both sides), because
otherwise a processor may let each look before its own write is visible to the other. An application thread also wakes by itself once a second,
so a mistake here would show as a delay of up to a second and not as a stop. That is a protection, not a substitute for getting it right.

The same `eventfd` is signalled when the connection closes, after the news has been put on the thread's queue. A thread woken for no reason looks at everything again, and sleeps again.

### Two threads send on one connection

In the sequencer, its own thread sends new commands to an engine, and `WalReadingThread` sends the commands of a catch-up on the same connection. Today both
put their messages on the reactor thread's queue, which decides their order. If the application threads write to the ring buffer themselves, it
has two writers.

**Decided: the ring buffer takes more than one writer.** Each reserves its slots with a compare-and-swap, so there is no lock, and
messages are read in the order the slots were reserved. The hand-over from one thread to the other stays correct: the reading thread has
reserved the slots for its last command before it reports that it is done, and the sequencer's thread sends the next one only after that report.

The cost is that a thread held up between reserving and completing holds up what the other wrote after it. The connection's messages today wait
in one queue in the same way, and [the time limit](#shared_memory_time_limit) bounds it.

The alternatives are worse. A ring buffer for each thread loses the order between them at the hand-over. Sending everything through the sequencer's thread would
put the work of a catch-up back on the thread that handles orders ([BUG-0133](../bug_list.md#bug_0133)).

### The connection closes while a thread is using the memory

The reactor thread learns that the socket has closed while an application thread, or the thread that reads the WAL, may be in the middle of a copy.
If the memory were released then, that thread would crash. So each thread that uses the memory holds a share in it, and the last to let go
releases it. `MessagesWaitingLimit` is shared between two threads in this way already. A thread that writes after the loss writes into memory
nobody reads, which does no harm.

### A faulty program damages the memory {#shared_memory_damage}

**A stray write into the other program's piece** cannot happen, because it is mapped for reading only. In a test such a write killed the faulty program and
nothing else.

**A stray write into a program's own piece** can damage its marks, its headers, its messages and its positions. So neither program trusts what it finds:

| Check | What it catches | Needed? |
|---|---|---|
| The header's check value is worked out from the message's position and length together | A wrong length that is still possible, which would make the reader step over a message without noticing; and a header left from an older message | Yes |
| After a copy, the reader looks whether the slots have been reserved again | A message overwritten while it was being copied, because the reader's own position was damaged | Yes |
| The sender reserves from a position in its own memory, and only publishes a copy | A published position that has gone back, which would make the sender overwrite messages not yet read | Yes |
| The [time limit](#shared_memory_time_limit) | A damaged mark, or a reserved position that is too high, either of which makes the reader wait for a message that never comes | Yes |
| The reader, finding no message, looks whether the position it published is still the one it wrote | A position that has gone back a little, to one a writer can believe. A writer that waits then finds the ring buffer full, the reader finds it empty, and both wait for ever | Yes |
| The length is possible; the mark is not later than the one expected; the reader's position has not gone back or past what was reserved | The same damage, sooner | No, but they cost almost nothing and say what is wrong |

**A thread that sleeps also wakes by itself once a second and looks again.** If the flag by which it says that it sleeps were damaged, nobody would wake it.

If a check fails, the program says so at Error and closes the connection. "Needed" means that the model finds a message lost, or a connection stopped for ever, when that check is taken away.

**What this does not catch:**

- **Damage to the content of a message** that still decodes, for example a wrong price. A TCP connection is no better, because the damage would be
  done before the message was sent.
- **Two pieces of damage at once.** The checks answer for one overwritten value. With two, the model finds a message handed on that is a mixture of two others: the reader's position is moved on, so that the
  sender writes over a message being copied, and then the published reserved position is moved back, which hides it.

### One of the two programs is hostile {#shared_memory_hostile}

Damage is an accident. An attacker who has taken over the sequencer or the matching engine chooses the worst value at the worst moment, changes several at once, and can work out a check value, which is not a secret.
None of the checks above is a defence against that by itself.

**Who can reach the memory.** Somebody who reaches the venue only over the network, such as a hostile member, cannot. They choose what is in their orders and how fast they send them, so the matching engine must check every message as it does one from
a socket, and what is said about [messages arriving faster than they are taken](#shared_memory_backpressure) must hold when it is done on purpose. Somebody who runs programs as the same user as the venue can read and change its
programs directly, with or without shared memory. The defence against that is to run each program as a user of its own.

**What is promised.** A hostile program gains nothing that a socket would not give it. It can send false messages, or stop. It cannot make the other program read or write outside the shared memory, stop with an error, or go on for ever,
and it cannot see any other memory of that program. That needs these rules:

| Rule | What it prevents | State |
|---|---|---|
| Each value from the other program is read once, into the reader's own memory, and only that copy is checked and used | A value that is right when it is checked, and wrong when it is used | Built and tested |
| Every length and position is checked against limits of this program's own before it is used, sums included | Reading or writing outside the memory, and a sum too large for its type | Built and tested |
| Nothing waits for the other program inside a loop | A program that is kept busy for ever | Built and tested |
| The memory is sealed with `F_SEAL_FUTURE_WRITE` by the program that made it, before it is passed on | The other program mapping for writing what it was given to read | To be built |
| A program accepts memory only if its size and seals are the ones expected | Memory that is made shorter later, which would kill the program that reads it | To be built |
| The socket's file is in a directory only the venue's users can reach, and each end asks the operating system which user the other is (`SO_PEERCRED`) | A stranger taking the place of one of the two programs | To be built |
| Nothing is written into the memory but the messages and the values the design names, and slots not yet used are zero | The other program seeing something it was not sent | To be built |

`SharedRingBufferHostileTest` has one program write anything it likes into its own part of the memory, before every use the other makes of it, with check values that are right. It is run with the compiler's checks for memory used
wrongly and for sums that overflow.

### The memory cannot be set up

It could fail because there is not enough memory, because the socket's file cannot be made, or because the two programs are from different builds and do not
agree on the layout. Each states the version of the layout it was built with, and they use the memory only if the two are the same. Otherwise the program uses an ordinary TCP connection and raises an alarm
([decision 1](#shared_memory_decisions)).

## What else the change affects

- **Other messages must not be kept waiting.** The application thread would have two places to look: the ring buffer, and its queue, which holds everything
  else, the timers that renew its lease included. The rule: it takes messages from the ring buffer until there are none or it has taken 64, then does the same with the queue, and so on in turn. It sleeps only
  when it has found both empty, one after the other, after setting its flag. So a timer waits for at most 64 commands and whatever is before it in the queue. A command that cancels many orders is already divided into pieces, between which the thread
  looks at its queue.
- **A connection's events keep their order.** Being told that a connection is made or lost still comes through the queue. The thread reads the ring buffer only
  between the two, except for the last reading described above.
- **An application thread that is asleep has to be woken**, which takes several microseconds. See [decision 2](#shared_memory_decisions).
- **The tests that cut a connection would stop working on this one.** `libblock_sends_to_ports.so` replaces the calls that write to a socket, and
  scenarios use it to discard an engine's reports. The ring buffer needs a way for a test to discard the messages of one connection, and another to make it count as full, or those scenarios would pass without testing anything.
- **ThreadSanitizer cannot see two programs at once.** The ring buffer has to be tested with both ends in one program as well.
- **Two metrics are added:** how full each ring buffer is, and how long slots stay reserved before their message is complete.
- **Four metrics** would measure nothing on this connection, and need replacing: `reactor_command_latency_nanoseconds`,
  `reactor_send_path_nanoseconds`, `reactor_receive_path_nanoseconds` and `itc_queue_latency_nanoseconds`. `order_path_elapsed_nanoseconds` goes on
  working, because both programs read the same clock.

## What the models have checked {#shared_memory_models}

The design is written in TLA+, a language for describing how a system may behave, and checked by its model checker, TLC. TLC tries every order in which the steps of all the threads can happen,
for a small number of threads, slots and messages. Each model has also been given faults on purpose, and finds every one. The details are in the [findings](tla/findings.md#ring_buffer).

| Model | What it allows | What it shows |
|---|---|---|
| `RingBuffer` | Two or three writers and a reader, messages of one to three slots, the sending program dying at any step | Every message is received whole, once and in order, and every message complete before a death is still read |
| `RingBufferSleep` | Threads sleeping and waking, writes seen late as on an x86 processor, either program dying at any step | No thread sleeps for ever with something to do, and every thread learns that the other program has died |
| `RingBufferAdversary` | Both of those together, with messages completed out of order, threads woken for no reason, a writer that closes the connection when the ring buffer is full, and one value overwritten with any other | The same, all at once, and a connection is never closed as damaged when nothing is |
| `RingBufferReconnect` | Connections closed at any step, with the news arriving late and in either order, and a sender frozen in the middle of a copy | Each command is applied once and in order, and no memory is used after it has been released |
| `RingBufferDamage` | One value in the memory overwritten with any other at any step | Every message handed on is the next one, whole, and the connection never stops without anyone noticing |
| `RingBufferBothWays` | Commands one way and reports the other, at any speeds, during a catch-up and after it | The two directions never wait for one another for ever, and a catch-up never closes the connection |

**The sizes covered**, every one without a fault found:

| Model | Writers | Size of the ring buffer | Messages from each writer | Distinct states |
|---|---|---|---|---|
| `RingBuffer` | 2 | 3 slots, messages of up to 2 | 5 | 277,306,062 |
| `RingBuffer` | 3 | 5 slots, messages of up to 2 | 2 | 40,281,302 |
| `RingBuffer` | 2 | 4 slots, messages of up to 2 | 4 | 29,221,030 |
| `RingBuffer` | 3 | 3 slots, messages of up to 2 | 2 | 22,645,181 |
| `RingBuffer` | 2 | 5 slots, messages of up to 3 | 3 | 18,473,180 |
| `RingBufferSleep` | 3 | 2 messages | 3 | 21,542,703 |
| `RingBufferSleep` | 3 | 2 messages | 2 | 5,039,715 |
| `RingBufferSleep` | 2 | 4 messages | 6 | 1,783,524 |
| `RingBufferAdversary`, nothing damaged | 2 | 2 messages | 2 | 979,486 |
| `RingBufferAdversary`, one value damaged | 1 | 2 messages | 3 | 264,132 |
| `RingBufferAdversary`, one value damaged | 2 | 2 messages | 1 | 596,997 |
| `RingBufferAdversary`, one writer stopping for ever | 2 | 1 message | 2 | 2,144,567 |
| `RingBufferDamage` | 1 | 4 slots, messages of up to 2 | 4 | 125,752 |
| `RingBufferReconnect` | 1 | not limited | 4 commands, over 4 connections | 46,083 |
| `RingBufferBothWays` | 2 for commands, 1 for reports | 8 commands and 13 reports | 80 commands, each with up to 6 reports | 55,253 |

The venue needs two writers.

**What the models and the tests found.** Six parts of the design above come from them, or from trying to break the design while writing them: the check value in the header, the reading of the reserved position after a copy, the sender's
own copy of that position, holding the memory from the moment the connection is made, the reader's look at the position it published, and the publishing of a reservation by a sender that finds the ring buffer full. The reader's look was found by a test of the code, in a case no model had: a value damaged while a writer waits for room. The models have it, and `RingBufferAdversary` has damage together with every other failure of a single connection.

**What no model checks:**

- **The C++.** A model checks the method and not the code. The [tests](#shared_memory_stage_one) check the code.
- **Larger sizes than those above.** A fault that needs more threads, slots or messages would not be found.
- **That the C++ asks the processor for the right ordering.** `RingBufferSleep` and `RingBufferAdversary` show which orderings are needed on an x86 processor. Processors that reorder one write with another are not covered.
- **Everything at once with reconnecting, or with messages going both ways.** Those are separate models.
- **A hostile program**, which may change several values together. The [tests of the code](#shared_memory_hostile) have one.
- **Speed, and how long anything takes.** A time limit in a model passes at any moment it is allowed to.

## How the code is to be checked

### The ring buffer by itself {#shared_memory_stage_one}

The code is `SharedRingBufferWriter` and `SharedRingBufferReader`, with the two parts of the memory in `SharedRingBufferSenderPart` and `SharedRingBufferReaderPart`. It is tested with both ends in one program:

- **Each rule by itself** (`SharedRingBufferTest.cpp`). A test can act between any two steps of a thread, so each race and each kind of damage is made to happen on every run.
- **In every order** (`SharedRingBufferEveryOrderTest.cpp`). Two writers and a reader run the real code, one at a time, and the test chooses which goes on before every single use of the shared memory. It tries every choice, as TLC does for a model.
  Threads are held up at most three times in one run when nothing goes wrong, twice when the sending program dies or one thread stops for ever at any point, and once when any single value is damaged at any point, for four mixtures of short and
  long messages. That is about 11 million runs, in under two minutes. The test fails if a damage never struck while a thread was asleep, while one waited for room, or while a message was unfinished. `check_standards.py` refuses a use of the shared memory that the test could not act before.
- **Against a hostile program** (`SharedRingBufferHostileTest.cpp`), described [above](#shared_memory_hostile).
- **As hard as it can be run** (`SharedRingBufferStressTest.cpp`), with a few slots, so that it is nearly always full or empty, and every thread held up at random between its steps: two writers and a reader that sleep and wake one another;
  commands and reports going opposite ways; and two writers while one value chosen at random is damaged.
- **ThreadSanitizer** finds nothing. Everything in the shared memory is atomic, so the test also passes ordinary memory from each writer to the reader, and ThreadSanitizer does report a race on that when the orderings are weakened on purpose.

Sixteen faults have been put into the code on purpose, among them each ordering weakened and each needed check taken away, and the tests catch every one. The every-order test shows nothing about the orderings asked of the processor, because in it every step is seen by all at once. The stress tests and ThreadSanitizer are for those.

**How long a message takes.** With both ends in one program, both awake, and each on a core of its own, a message of 400 bytes takes 0.22 microseconds from one thread to the other, and 0.28 at the 99th percentile. That is the ring buffer
alone. It leaves out everything a program does before and after, and is not the time the venue would take.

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
| The memory cannot be made | An alarm is raised, and orders are answered by way of a socket |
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
4. **Random killing, freezing and damage, for hours, finds nothing.** If it finds something, the table was incomplete, and the table is corrected as well as the code.
5. **Every scenario of the venue passes with it**, and with a socket in its place.
6. **The saving has been measured in the venue**, and is worth having.

That the compiler, the processor and the operating system do what their documentation says is assumed. What is lost if two things fail at once is covered only for the pairs the table lists.

## What is least certain {#shared_memory_least_certain}

1. **The time limit for a message that has been reserved and not completed.** One second is where the trial starts. The trial measures how long slots stay reserved under load, and the limit is set from that.
   When in doubt it should be longer, because closing a healthy connection costs a catch-up.
2. **How many messages a thread takes before it looks at its queue.** 64 is where the trial starts.
3. **Whether the saving is worth it.** It is at most about 40 microseconds of a round trip of 120 to 140, on one of the venue's connections, and it adds lock-free code that must be right.
   Only the measurements can say, and the shared memory is not adopted without them.

## Decisions {#shared_memory_decisions}

Made by Andrew, 30 December 2026.

1. **If the memory cannot be set up, the program uses a socket, raises an alarm, and goes on trading.** The venue is then correct and slower. A
   program that refused to start would turn a loss of speed into a loss of service.
2. **The trial is measured with the application threads of the sequencer and the engine kept awake, and with them allowed to sleep.** If the
   thread that reads the ring buffer is asleep, each message has to wake it, and part of the saving is lost. Kept awake, each uses a core: one more for the
   leading sequencer and one more for the leading engine, on the same machine. Andrew leans towards keeping them awake, and decides with the figures.
3. **The ring buffer may have two writers**, without a lock, as described above.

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

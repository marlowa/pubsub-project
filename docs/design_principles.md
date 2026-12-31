# Design principles {#design_principles}

> **Status: agreed with Andrew, 11 October 2026.** Every principle on this page was agreed one at a
> time. Where a principle is broken
> today, the entry says so and names the bug that records it.

## What this page is for

This is the one list of the principles the venue's design rests on. There is no other: other
documents describe how particular parts are built, and link here for the principles rather than
stating their own.

For each principle the page says:

- what the principle is, in one or two sentences;
- why the design needs it;
- the place in the code that is meant to make it hold;
- the tests or checks that fail when it is broken;
- whether it holds today, and if not, which bug records that.

Each "Today" line was worked out from the code and the bug list as they stood on 9 October 2026.
The HA scenarios were not run again to write this page; a principle marked as holding is one whose
tests passed when last run and whose code has not changed since. A principle marked "not yet
checked" has not been compared with the code.

The detail stays in the documents linked from each entry. When a principle and another document
disagree, one of them is wrong, and the disagreement is to be raised, not settled quietly in the code.

Every change to the code is to be checked against this list before it is committed. A change that
needs a principle broken, or a new one added, is a change to the design, and is to be raised as one.

The principles come in two groups. The framework principles say how the work inside one process is
done: how it is divided among threads, and how memory, cores and shutdown are handled. The venue
principles say what the venue as a whole promises its members, and how its components keep those
promises when a process or a machine fails. Each principle has a label, F for the framework and V
for the venue, followed by a number, so that other documents and commit messages can refer to it.

## Words used here

- An **order-handling thread** is a thread that every order, cancel or execution report passes
  through on its way through the venue. In each order gateway, the sequencer and the matching engine
  these are the application thread that does the component's work, and the reactor thread that
  carries its network traffic.
- To **own** a piece of state is to be the only thread that changes it. Other threads may read it
  only where the state is built for that, as described under F1.
- A **lock** means a mutex of any kind, a condition variable, a semaphore, a file lock, or a loop
  that waits for another thread to release something. A lock-free queue or a single atomic variable
  is not a lock.
- **Primary** and **secondary** are fixed identities: each instance of a pair is one or the other,
  tied to its instance id in the configuration, for as long as it exists. **Leader** and **follower**
  are roles, which change whenever the lead changes; the primary is not necessarily the leader. A rule
  that says "the primary does this" when it means "the leader does this" is wrong after the first
  change of leader ([design_notes.md](availability/design_notes.md)).

---

## Framework principles

### F1. Each piece of changing state has exactly one owning thread

**Agreed** with Andrew, 11 October 2026.

**The principle.** Only one thread ever changes a given piece of state. Another thread that needs the
state, or needs it changed, sends the owning thread a message through its queue. The one exception
is a value that one thread writes and others only read, held in an atomic variable or in a structure
built for exactly one writer, such as `SingleWriterHistogram`; even then, only one thread writes.

**Why.** It is what lets the framework do without locks. A piece of state with two writers needs a
lock, or a careful protocol between the two threads, and each such protocol has to be reasoned about
on its own. With one writer, nothing needs reasoning about.

**Where it is meant to hold.** In the structure of the code: each `ApplicationThread` subclass owns
its own members and receives everything else through `on_itc_message`, `on_framework_pdu_message`,
`on_timer_event` and the other callbacks listed in [threading.md](framework/threading.md). Helper
threads, such as the log's segment helper (`WalWriter`), the replicated WAL's identifier builder
(`LoggedCommandIdentifiersBuilder`) and the FIX capture writer (`FixCapture`), own their own state and
hand results back through atomics written by one side only.

**What checks it.** In Debug, AddressSanitizer and coverage builds, `ThreadConfinementCheck` refuses a
second thread on the log writer, the slab allocator, the ring buffer, the incremental rehash map, the
sequencer's table of epochs, the gateways' unanswered commands and session tables, and the reactor's
handler and connection tables, and on `SingleWriterHistogram`, the histogram one thread records into
without a lock. State that is handed
from one thread to another, such as the matching engine's order book, which is filled on the main
thread and then used by the engine's thread, is handed over explicitly. State outside those classes is
not checked. Release builds check nothing.

**Today: holds.** The sequencer's thread is the only thread that writes the sequencer's log and its
table of epochs, on the leader and on the follower alike. On a follower, each record the leader sends
reaches the sequencer's thread as an ordinary message.

### F2. Fast paths take no locks, and no order-handling thread waits for another thread

**Agreed** with Andrew, 11 October 2026.

**The principle.** An order-handling thread never takes a lock and never waits for another thread to
finish something. It may block only in the one place the framework provides, waiting for work when
its queue is empty or its sockets are idle.

**Why.** A thread that waits for another can be put to sleep by the kernel, and waking it costs tens
of microseconds or more, which is a large part of the venue's whole round trip of about 98
microseconds (`docs/operations/latency_findings.md`). A lock that is almost never contended still
puts that cost on the rare order that meets it, and each lock added makes the next one easier to
justify.

**Where it is meant to hold.** In the choice of structures: `LockFreeMessageQueue` between threads,
compare-and-swap in the pool allocators, and single-writer state under F1.

**What checks it.** `scripts/check_standards.py` refuses any lock in venue code that its table
`_PERMITTED_LOCKS` does not list. Each entry names the lock or function it permits and gives the
reason: start-up or shutdown only, a thread that handles no orders, an error path, or a breach naming
the bug that records it. An entry covering a whole file is
refused, and so is an entry that no longer matches a lock. The locks were first found by a search of the
source and by recording, with `perf`, every time a thread of the running venue went to sleep waiting
for a mutex (`lock-audit-report.txt`). Nothing checks that an order-handling thread does not wait for
another thread by other means.

**Today: holds.**

Timers take no lock. A thread creates its timers while it initialises, numbering them from a range of numbers that
is its own, and during the day only starts and stops them; the reactor's table of timers is changed only by the
reactor thread ([timers_created_once.md](framework/timers_created_once.md),
[BUG-0128](bug_list.md#bug_0128), fixed).

`Reactor::thread_registry_mutex_` is taken only at start-up and shutdown, where the tables of threads
it guards are changed. The paths that run during the day read those tables without it: routing a
message from one thread to another, and the reactor's once-a-second checks for threads that have exited
or are stuck in a handler. The two times each thread records around its handlers, which the check for
stuck threads reads, are atomic ([BUG-0129](bug_list.md#bug_0129), fixed).

### F3. The reactor thread runs only framework code

**Agreed** with Andrew, 11 October 2026.

**The principle.** A component's own logic runs on its application thread. The reactor thread reads and
writes sockets, runs timers, and delivers events to application threads' queues. It does not run code
that belongs to a component.

**Why.** If a component's code runs on the reactor thread, the component's state has two threads
touching it, which breaks F1, and the component's work delays every other connection the reactor
serves. It also hides from the reader of a component which thread is running which line.

**Where it is meant to hold.** In `Reactor` and `ApplicationThread`: the reactor turns network data
into events on an application thread's queue.

**What checks it.** The framework offers no way for a component to run its code on the reactor
thread: every complete message is put on an application thread's queue.

**Today: holds.**

### F4. No order-handling thread waits for the disk

**Agreed** with Andrew, 11 October 2026.

**The principle.** No order-handling thread syncs a file to disk, or does anything else that can wait
for the disk, during the trading day.

**The exception: a change of role.** While an instance is changing role it is not handling orders,
and two things it does then must wait for the disk:

- **Recording a new epoch.** When a sequencer or a matching engine moves to a new generation,
  `EpochStore::store` writes the epoch to a file and syncs it on the application thread before the
  new generation is acted on. The wait is what makes the change safe: without it, a process that
  crashed before the epoch reached the disk could restart believing it still owned a generation
  that has already been used. An instance asking to lead writes the epoch it asks in before it sends
  the request, so that the wait does not come out of the lease it is then granted; the lease is
  counted from the moment the request is sent (rule 13 of
  [majority_leases.md](availability/majority_leases.md), BUG-0228).
- **Cutting back a follower's log.** When a follower sequencer repairs its log to match its leader's,
  `Wal::truncate_after` zeroes the rest of the segment and syncs it on the sequencer's thread.

**Why.** A sync can take hundreds of milliseconds (BUG-0070, BUG-0107), and the thread can do nothing
else meanwhile.

**Where it is meant to hold.** The sequencer's log is written into memory-mapped segments with no
sync per record; a record is safe because it is held on two machines, not because it is on disk
([wal_and_ha.md](availability/wal_and_ha.md), "Two levels of commit"). New segments are created ahead
of time by the log's helper thread, which keeps several segments ready (see below). While a leader trades
without its follower, the same helper syncs the log to disk once a second, so that a power failure loses at
most about a second of records; the thread that handles orders never waits for it (BUG-0135). Lease promises are written and synced by
`BackgroundPromiseRecorder` on a thread of its own. The thread that handles orders only starts a write and reads its
outcome at a later lease tick, without a lock and without waiting; a promise to the peer that the record on disk does not
yet cover is refused until the write has finished.

Each component that follows the trading phases writes the phase to its last-state file on a thread of its own, with
`LastStateRecorder`, and goes on handling orders meanwhile. It waits for the disk only just before it stops for the end
of the day, when it has no more orders to handle, because a component started again must find there that its day has
ended ([start_and_end_of_day.md](venue/start_and_end_of_day.md), section 4.4). `ha_test.py` scenario 180 makes every such
write take 5 seconds, longer than a lease, and requires that no sequencer or matching engine loses its lease when the
day opens or the market closes.

**Reading the log for another component.** A component that follows the sequencer's log (the follower
sequencer when it rejoins, a matching engine when it starts or is promoted, and the matching engine
publishers) is sent the records it lacks by the leading sequencer's reading thread, a thread of its own, and
not by the thread that sequences orders. Records older than a few segments may no longer be in memory, so
reading them can wait for the disk ([following_the_wal.md](availability/following_the_wal.md)).

**What checks it.** Check 30 of `scripts/check_standards.py` fails the build on any read of the log in the
sequencer that is not in its table of permitted reads, `_PERMITTED_WAL_READS`, each entry with its reason.
Nothing in the build checks the rest of this principle. The metric `wal_segments_filled_inline` shows
whether the log's helper keeps pace: it counts the segments the writing thread made itself, and should be
1, for the first segment at start-up, which nothing can prepare in advance. Each one after the first is
also logged at Warning.

**Creating log segments.** Each new segment is filled with zeros when it is created, so that later
writes into it allocate nothing; filling is the one step that can wait for the disk. The helper
thread does it ahead of the writer, and keeps a configurable number of filled segments ready, four by
default (`[wal] segments_kept_ready`). Each is filled under a temporary name and given its final name
only when full, so the writer never has to wait for the helper: if no segment is ready, because the disk
has stalled for longer than it takes to fill that many or the helper has failed, the writing thread
makes the next segment itself. That is the one accepted exception to this principle: it is counted,
logged as a warning, and treated as an incident
([keeping_segments_ready.md](durability/keeping_segments_ready.md)).

**Today: broken in one place.**

- The sequencer's thread still reads its log in the cases its table of permitted reads lists: resends and
  requests for undelivered reports ([BUG-0113](bug_list.md#bug_0113)), the duplicate check
  ([BUG-0122](bug_list.md#bug_0122)), records read back for publishers already handed over
  ([BUG-0171](bug_list.md#bug_0171)), and orders counted as deferred while no matching engine is connected
  ([BUG-0174](bug_list.md#bug_0174)).


### F5. Nothing on the order path allocates from the heap

**Agreed** with Andrew, 11 October 2026.

**The principle.** Handling an order, a cancel or an execution report allocates no memory from the
general heap. Memory comes from pools, bump allocators, slabs and fixed buffers sized at start-up.

**Why.** The heap allocator takes locks of its own and its cost varies; a pool's does not.

**Where it is meant to hold.** The framework's allocators ([allocators.md](framework/allocators.md)),
slab-backed message payloads, and fixed-capacity structures such as `FixedCapacityRingBuffer`.

**What checks it.** `scripts/heap_allocation_count.py`, run on demand ([BUG-0087](bug_list.md#bug_0087)). It loads a
library that counts every call to the heap allocator into each venue program, drives orders and cancels through the
venue, counts for a window opened once the load has settled, and names the call stack of each call. It compares each
order-path thread with `scripts/heap_allocation_expectations.toml`, which allows each of them none, and fails if one of
them is in no report.

**Today: holds, as measured.** On 29 December 2026, at its default load, `heap_allocation_count.py` found no heap call
in 60 seconds on any order-path thread: the application thread and the reactor thread of each sequencer, matching engine
and gateway. `TimerHeapUseIntegrationTest.cpp` requires the same of a reactor thread while it carries 20,000 messages
([BUG-0363](bug_list.md#bug_0363), closed). `Wal::append` gives
the writer its own small header and the caller's bytes as two pieces, which are copied straight into the mapped segment,
so it allocates nothing whatever the size of the record ([BUG-0323](bug_list.md#bug_0323), closed), and
`WalAppendHeapUseTest.cpp` requires that for records of 72 to 4,000 bytes. Starting and stopping timers allocates nothing,
on the thread that asks or on the reactor thread, because every timer is created while its thread initialises
(principle F2; [timers_created_once.md](framework/timers_created_once.md)); `TimerHeapUseIntegrationTest.cpp` requires
it for a million starts and stops and a million session deadlines added and removed. The count covers the load it applies; a path that load does not
reach, such as a resend from far back ([BUG-0113](bug_list.md#bug_0113)), is not measured by it.

### F6. Messages are not copied

**Agreed** with Andrew, 11 October 2026.

**The principle.** A message's bytes are not copied from one buffer into another once they exist, in
either direction. On the way in, they are read from the socket straight into a slab chunk, and that
chunk is handed to the application thread. On the way out, the application thread encodes the
message directly into a slab chunk, and the reactor sends from that chunk. Encoding a message into
its outgoing buffer is producing the message, not copying it.

**Why.** Copying costs time in proportion to the message's size, on every message.

**Where it is meant to hold.** On the way in, in `PduParser`, which reads the payload directly into
the slab chunk, and in the hand-over of that chunk to the application thread
([reactor.md](framework/reactor.md), "Inbound PDU path"). On the way out, in
`PduFramer::send_prebuilt`, which sends from the slab chunk by pointer.

**What checks it.** Nothing.

**Today: holds in the framework; broken in the sequencer in one place.** Execution reports that wait
for the follower are copied, as described under F5. Recorded as [BUG-0131](bug_list.md#bug_0131).

### F7. Threads stay on their cores

**Agreed** with Andrew, 11 October 2026.

**The principle.** Each component's hot-path threads, its reactor thread and its application
threads, are pinned to the cores the machine's layout gives that component, and stay there. A
component's threads share the hyperthreads of one physical core; a physical core is never shared
between components. Every other thread runs in a shared background tier and never on a hot-path core.
The layout is decided before any process starts, not claimed at run time.

**Why.** A thread moved between cores loses what it had in the core's caches. A component's reactor
thread and application thread exchange messages constantly, and on the two hyperthreads of one
physical core they share the level-one cache, so the hand-over is nearly free; measured on the same
load, the round trip's 99th percentile was 471 microseconds with each component's threads together on
one physical core, against 2.4 to 3.0 milliseconds with one thread per physical core. Two different
components on one physical core simply compete for it. Cores cannot be claimed at run time, because
what is free depends on which processes have started so far
([cpu_pinning_anti_affinity.md](framework/cpu_pinning_anti_affinity.md)).

**Where it is meant to hold.** The layout is declared for each environment and resolved into core
numbers on the target machine by `deploy.py`, using `scripts/cpu_layout.py`, which fills each physical
core with one component or leaves it alone. Every process starts confined to the background tier, and
the reactor then moves its hot-path threads onto the component's cores
([cpu_pinning.md](framework/cpu_pinning.md)).

**What checks it.** Nothing in the build. The layout was checked by hand on the development
workstation: every ranked component landed on the cores the layout allocated it, and the JVM
components started in the background tier.

**Threads created by third-party libraries.** Libraries such as prometheus-cpp (its HTTP server) and
librdkafka create threads of their own, which the venue does not create and cannot pin. They must be
kept off the hot-path cores like every other thread. A new thread inherits the processor mask of the
thread that creates it, so a library thread is safe if it is created by a thread still in the
background tier, which every process is confined to from its start; it lands on a hot-path core if a
thread already moved there creates it, for example by initialising the library from an application
thread's handler. So a library that creates threads is initialised before the reactor moves its
threads, or from a thread that stays in the background tier, or its threads are placed explicitly, as
the logging library's backend thread is ([cpu_pinning.md](framework/cpu_pinning.md)). `cpu_audit.py`
compares every running thread's mask, and where it actually ran, against the layout, and reports a
library thread found on a hot-path core.

**Today: holds**, as far as that check goes.

### F8. Shutdown is deterministic

**Agreed** with Andrew, 11 October 2026.

**The principle.** A process shuts down within a bounded time. Each thread is told to stop, given a
fixed time to leave its run loop, and joined with a timeout. A thread that does not stop in that time
is never left running: the process is ended deliberately, and the thread that would not stop is
logged.

**Why.** A process that cannot be relied on to stop cannot be relied on to be restarted.

Every thread a venue component creates is created through `ThreadWithJoinTimeout`, never as a raw
`std::thread`, because a raw `std::thread` cannot be joined with a timeout. Benchmarks and test tools
are not venue components. Threads that third-party libraries create for themselves, such as
prometheus-cpp's or librdkafka's, are outside this rule, and F7 says where they may run.

**Where it is meant to hold.** The thread lifecycle state machine in `ApplicationThread`, the
descriptor that wakes `epoll`, and `ThreadWithJoinTimeout` ([threading.md](framework/threading.md)).

**How it is done.** `Reactor::finalize_threads_after_shutdown` cancels each thread's timers, tells each
thread to shut down, waits up to `shutdown_timeout_` (one second by default) for each to stop running,
and then joins each with the same timeout. The waits are made one thread at a time, so the bound is
twice the shutdown timeout for each thread. The log's helper thread is given up to 30 seconds to join,
because it may be in the middle of writing a segment. A thread that does not join is recorded, and
`abort_if_thread_abandoned` ends the process.

**What checks it.** `scripts/check_standards.py` refuses a raw `std::thread` in a venue component.
Nothing checks the shutdown order or the timeouts.

**Today: broken in one known place.** No venue component creates a raw `std::thread`; the only ones
are in two benchmark programs and the binary gateway's load-test client. [BUG-0119](bug_list.md#bug_0119) records an application thread that can
go on using its reactor after the reactor has been destroyed.

---

## Venue principles

Several of these are the guarantees G1 to G5 listed in section 3 of
[change_of_sequencer_leader.md](availability/change_of_sequencer_leader.md), which says that each holds
at every moment, not only during a change of leader.

### V1. One order of events

**Agreed** with Andrew, 11 October 2026.

**The principle.** The leading sequencer alone decides the order in which the matching engine sees
commands. Every component that needs the order of events takes it from the sequencer.

**Why.** Two components deciding the order independently could disagree, and the venue would have no
single history.

**Where it is meant to hold.** In the sequencer, which numbers every command it logs, and in the
matching engine, which acts on commands in the sequencer's order. The matching engine connects only
to the two sequencers, its peer engine and the two arbiters; the peer connection carries the leading
engine's book to the follower, and that book was built in the sequencer's order.

**What checks it.** Nothing directly.

**Today: holds.** The matching engine changes nothing in its book on its own initiative: its one
recurring timer records only that it is alive. Changes of trading phase and halts travel through the sequencer's
log as `TechnicalEvent` records, so every engine applies them at the same point
([trading_phases.md](venue/trading_phases.md)). Events driven by the time of day, such as good-till-date expiry, are
not built: the engine records the expiry and nothing acts on it.

### V2. The log is the record

**Agreed** with Andrew, 11 October 2026.

**The principle.** The leading sequencer's log holds every command the venue accepted during the
trading day, in the order V1 gives them. It is the venue's authority: from it, together with the
reference data loaded at start of day, everything else the venue holds can be rebuilt, the matching
engine's book included. Other durable stores, such as the matching engine's open-order region, are
copies kept so that recovery is fast; they are never a second record.

**Why.** It gives the venue one authority to recover from, whatever else is lost.

**Scope.** The log holds one trading day: every day starts with an empty log, and the logs are
archived after end of day. Every order is a day order, and anything still open at the end of the
trading day is to be cancelled, and its member told, before end of day. Orders that outlive the
trading day, known as long orders, are deliberately not implemented: they are business functionality
that would bring out no new requirement of the library. If they ever are implemented, they are
restored at the start of each day, from a database export as the reference data is, and re-entered as
commands the sequencer logs, so that each day's log still holds everything that day's venue holds.
How they would be kept between days, and the decisions they would need, are set out in
[long_orders.md](venue/long_orders.md).

**Where it is meant to hold.** In the sequencer's log ([wal.md](durability/wal.md)) and in the matching
engine's catch-up from it. A restarted matching engine does not replay the whole day, which takes
about 40 seconds at 40 million orders a day: it reads its open orders back from its open-order region
([open_order_checkpoint.md](durability/open_order_checkpoint.md)) and takes only the tail of the log
beyond the position the region records. If the region cannot be used, it establishes from the
sequencer's record what was open, cancels each order, tells the members and halts.

**What checks it.** Scenarios 50, 51 and 52 of the high availability tests cover the three recovery
paths of the open-order region.

**Today: holds.** The log keeps the whole day: the snapshot deletes nothing, and nothing calls
`Wal::truncate_below`. The close cancels every order still open, as a command in the log, and each
member is sent a report of each cancel before the end of day is written
([BUG-0132](bug_list.md#bug_0132), [trading_day_plan.md](venue/trading_day_plan.md)).

### V3. At most one instance of a pair acts as leader at any moment

**Agreed** with Andrew, 11 October 2026.

**The principle.** An instance of the sequencer, the matching engine or the arbiter acts as leader
only while a majority of its three voters grants it a lease. Requirement R-0146.

Only the voters decide which instance leads. The supervisor (`launch.py`) decides only whether to
start a process, or start it again; it never decides which instance leads
([process_death.md](availability/process_death.md)). And a voter that cannot be sure that granting a
lease is safe refuses, rather than guess: an arbiter that has just become active, and does not know
what the previous active arbiter promised, grants no component a lease for one lease period; an
arbiter that becomes active when it may lack a statement the other arbiter confirmed on its own
grants no component a lease until it has heard from the other arbiter again (V4); and an arbiter
refuses an instance its record says may not lead (V4).

**Why.** Two leaders acting at once would sequence or match two different histories. A second
authority beside the voters, such as a supervisor that chose a leader, could disagree with them, which
is how two leaders arise. A voter's refusal costs availability, which can be recovered; a wrong grant
can produce two leaders, or a leader with an incomplete history, which may not be.

**Where it holds.** In the lease classes in `libraries/pubsub_itc_fw/include/pubsub_itc_fw/`: `LeaseVoter`, `LeaseHolder`,
`LeaseParticipant`, driven by `PairLeaseAgent`. Each component supplies only the connections the agent
sends on. The lease rules, and which class holds each, are in sections 3 and 10 of
[majority_leases.md](availability/majority_leases.md).

**What checks it.** `LeaseRulesTest`, `LeaseSimulationTest`, `PairLeaseAgentTest`,
`ComponentLeaseVotersTest` and `LeasePromiseStoreTest`; `ha_test.py` scenarios 8, 9 and 15; and the
TLA+ models, whose counterexamples are rerun on every install ([tla/findings.md](availability/tla/findings.md)).

**Today: holds.** It is the one venue principle enforced in one place, by classes that know nothing of
the component using them.

### V4. A follower that is missing commands never takes over

**Agreed** with Andrew, 11 October 2026.

**The principle.** A following sequencer never becomes the leader if its log is missing any command
that the matching engine has already acted on. If the leader dies at a moment when the follower is
missing such commands, trading stops rather than continuing from an incomplete record.

**How the follower normally holds everything.** The sequencer runs as a pair, a leader and a follower.
The leader writes each command to its log and sends the record to the follower. It then waits: it
passes the command to the matching engine only after the follower has confirmed that the command is
in its own log too. So, normally, every command the matching engine has acted on is also in the
follower's log, and if the leader dies the follower can take over safely.

**When it does not.** There are two situations in which the leader does not wait, and passes commands
to the matching engine at once:

- no follower is connected, because it has died, has not started yet, or the link to it is down;
- the follower has fallen behind: the leader's storage for commands waiting on the follower is full,
  or the follower has confirmed nothing for 100 milliseconds while commands were waiting.

In both, the leader carries on trading alone rather than stopping trading because its standby is
unwell (V11). While it does, the matching engine acts on commands that only the leader holds: orders
are matched, and members are sent reports for them.

**What the leader does before trading alone.** Before it passes the matching engine any command the
follower does not hold, the leader records the statement "my follower may not take over". It writes it
to its own disk, and adds it to the lease renewals it already sends every second to its follower and to
both arbiters. It passes the command on only once the statement is held outside its own machine, in one
of three ways:

- the follower has recorded it, and said so in its reply;
- both arbiters, the active one and the passive one, have recorded it on disk and confirmed it;
- the active arbiter has recorded and confirmed it, having heard nothing from the other arbiter for
  10 seconds, which is long enough that the other cannot still be about to become active without
  knowing it is behind.

The statement stays in force until the follower has caught up and holds every command again.

**Why that is enough.** To become leader, the follower needs a majority of its three voters: its own
vote and one other. Every voter that could give it that vote knows the statement:

- the follower knows it, so it does not ask to lead;
- the active arbiter knows it, so it refuses. If the active arbiter changes, the arbiter that takes over
  either holds the statement, because both arbiters confirmed it, or knows that it may lack a
  statement the other confirmed on its own, and grants nothing until it has heard from the other
  again;
- the old leader, if it comes back, has it on its disk, so it refuses.

**What happens if the leader dies while trading alone.** Trading stops until the leader returns. If its
process is restarted, it reads its complete log, takes the lead again, and the follower catches up
from it. If its machine is lost for good, nothing in the venue can recover the commands only it held;
an operator who knows the machine is gone can clear the statement and let the follower lead,
accepting that those commands are missing from the record, and the tool logs a warning saying what
was done and why. This is the same outcome the venue already accepts when a leader with no follower
at all dies: the only complete record of the day is on that leader's disk.

**Why.** If a follower missing commands took over, two things would go wrong. The venue would stop
anyway: the new leader would number new commands from where its own log ends, which is below numbers
the matching engine has already used, and the engine refuses commands whose numbers do not go
forward. And the day's record would be wrong: the commands only the dead leader held would be
missing from the surviving log, although members have been sent reports for them. The arbiter cannot
catch this by comparing logs, because the arbiter holds no log, which is why the leader has to tell
the voters. This is rule 11 in [majority_leases.md](availability/majority_leases.md).

**Where it holds.** In the lease classes (the statement that the follower may not lead travels on the
lease requests and is recorded by the voters), and in the leading sequencer, which acts on a command
its follower does not hold only once the statement is held in one of the three ways above: the library's
replicated WAL commits such a record only then (`ReplicatedWal`). Each arbiter records and confirms the
statement in `ArbiterThread`, and `VoterPeerContact` decides when the active arbiter may confirm on its
own and when an arbiter becoming active may lack a statement. Design:
[a_follower_behind_does_not_lead.md](availability/a_follower_behind_does_not_lead.md).

**What checks it.** `ha_test.py` scenarios 61, 63 and 64, and scenarios 7 and 48, in which one machine
death takes an arbiter, a sequencer and a matching engine together; `LeaseRulesTest`, `PairLeaseAgentTest`
and `VoterPeerContactTest`; the simulation; the model `FollowerBehindHA.tla`, with two arbiters
([tla/findings.md](availability/tla/findings.md), section 3).

**Today: holds.**

### V5. The matching engine acts only on commands the logs hold (G2)

**Agreed** with Andrew, 11 October 2026.

**The principle.** The matching engine acts only on commands the sequencer's logs hold. While both
sequencers are running, the leader passes a command to the matching engine only after its follower has
confirmed that it holds the command, so both logs hold everything the engine acts on. While the leader
trades alone, only the leader's log holds the newest commands, and V4 makes sure that no instance
missing them can take over. That log survives the leader's process dying but not its machine dying, so
while the leader trades alone, the loss of its machine loses the commands only it held.

A command the leader had logged but not yet passed to the matching engine when it died was never acted
on, and no member was sent a report for it; the gateway that sent it still holds it as unanswered and
sends it again to the new leader (V6).

A matching engine that starts, restarts or is promoted first catches up on every command in the
leading sequencer's log that it does not yet hold, and checks that the catch-up accounted for every
record sent (R-0101), before it acts on anything new. An engine that acted first would apply new
commands to a book missing older ones.

**Why.** If the engine acted on an order no log held and the leader's machine then died, the engine
would hold an order, and members might have reports for it, that no surviving record shows the venue
ever accepted. The venue could not account for it, rebuild it after a restart, or answer a member who
asked about it.

**Where it holds.** In the library's replicated WAL (`ReplicatedWal`), which commits a record only once
the follower has acknowledged it, or a voter has confirmed that the follower may not lead, and which
decides when the leader runs as if alone; and in the leading sequencer, which holds each order
(`hold_until_acknowledged`) until its record is committed.

**What checks it.** `ha_test.py` scenario 59, in which the leading sequencer dies holding orders its
follower never received.

**Today: holds.**

### V6. Every command a gateway accepted is answered (G1)

**Agreed** with Andrew, 11 October 2026.

**The principle.** Every command a gateway has accepted from a member, a new order or a cancel, is
answered: either placed and reported, or refused with a reply. It is never left unanswered, whatever
happens to the sequencers, including a change of leader. The gateway keeps a copy of each command
until the first report for it arrives, and sends every copy it still holds again when a new leader
announces itself or its connection to the leader is made again; sending again is safe because of V7.
If the gateway runs out of room for copies, it refuses each new command with a reply.

**Scope.** The copies live in the gateway's memory, so this holds while the gateway that accepted the
command keeps running. If that gateway dies, the member's connection drops with it, and the member
recovers as the functional specification provides: it may ask what became of an order (R-0002), or
resubmit it under its original ClOrdID (R-0003), and the venue refuses the repeat of an order it has
already taken (R-0006).

**Why.** A member that hears nothing cannot tell whether its order is in the market. It may resubmit
and risk a second order, or do nothing and risk having none; either way the venue has left it
guessing.

**Where it holds.** In the gateways, which keep each command until it is answered and send again what
they hold when the leader changes or their connection to it is made again
([commands_during_a_change_of_leader.md](availability/commands_during_a_change_of_leader.md),
sections 3.1 and 3.2). The keeping and the sending again are the library's client side,
`pubsub_itc_fw::UnansweredCommands`; each gateway tells it of every command it sends and every answer it
recognises, and sends each copy again itself, marked as sent again. Sending again is safe only because of V7.

**What checks it.** `ha_test.py` scenarios 1, 66, 68 and 71.

**Today: holds**, as far as those scenarios test it.

### V7. A command is sequenced at most once, judged by its identity

**Agreed** with Andrew, 11 October 2026.

**The principle.** The leading sequencer places a command in its log at most once. A command is
identified by the member's comp id, the protocol it arrived by, and its `ClOrdID`, and the rule holds
however many times the command arrives and by whatever path: sent again after a change of leader,
after a connection is made again, or still unread on an old connection when its copy arrives on a new
one. Every command is checked against the sequencer's record of the day's identifiers, in one check,
whatever path it came by. A command whose identity the log already holds is never logged again. What
it is sent back depends on why it arrived twice: a command its gateway marked as sent again is
answered with what became of the original; one not so marked is a member reusing an identifier, which
the functional specification forbids for the rest of the trading day (R-0119), and is refused.

**Why.** It is what makes it safe for a gateway to send a command again whenever it is unsure whether
the command arrived (V6). Because there is one check on every command, nobody has to reason about the
order in which copies arrive, and a new way for a command to arrive twice needs no new mechanism.

**Where it should hold.** In one check, in the leading sequencer, applied to every command, made by the
library's replicated WAL (`ReplicatedWal::holds_command`) against its record of the commands it holds,
`LoggedCommandIdentifiers`. For a command not in the WAL, which is nearly every command, the record
answers on its own; one it may hold is proved by reading the one record at the position the record gives,
or, in the rare cases that cannot settle it, by searching the WAL
([one_check_against_sequencing_twice.md](availability/one_check_against_sequencing_twice.md)).

**What checks it.** `ha_test.py` scenarios 67, 68, 71 and 99 for commands sent again, and 96, 97 and 98 for
a member reusing an identifier, through both gateways; unit tests of `LoggedCommandIdentifiers`,
`WalCommandSearch` and the replicated WAL's check (`ReplicatedWalCommandTest`).

**Today: holds, by one check on every command, with or without high availability.** The leader checks
every command against its record before giving it a number. A command marked as sent again that the
WAL holds is not sequenced again, and is answered with the first report of it the WAL holds, forwarded
again marked as a possible repeat, or, when the WAL holds none yet, by the matching engine. One not
marked is refused with `CommandRefused`, which its gateway turns into a rejection with reason 6. A
gateway refuses itself a command whose identifier it already holds waiting for an answer. The check
costs 295 nanoseconds at the median on the order path, measured
([one_check_against_sequencing_twice.md](availability/one_check_against_sequencing_twice.md), section 8,
step 5). Reading the one record that proves a match takes about 6.5 microseconds from the page cache and
0.2 milliseconds from the disk.

### V8. Every report the matching engine produces reaches the member (G3)

**Agreed** with Andrew, 11 October 2026.

**The principle.** Every execution report the matching engine produces reaches the member it is for,
whatever happens to the sequencers and whichever gateway the member's session is connected through. A
member may be sent a report more than once, provided every repeat is marked as a possible repeat
(R-0122).

**How.** The matching engine sends each report to both sequencers, and when a connection to one of them
is made again, sends it those that never arrived (`NumberedReports`). The leader forwards it to the
gateway the member's session is connected through at the moment it sends, so a member that
reconnects, to the same gateway or its backup, still receives reports for orders placed before. A
report that must wait for the follower (V5) waits in the leader. A follower keeps a copy of every
report for about the last 4.25 seconds (`KeptReportStore`), and on taking over forwards them all, each
marked as a possible repeat, because it cannot tell which the old leader forwarded. A member that logs
on again is sent, unasked, the reports produced for it while it had no connection (R-0005); a FIX member
that misses reports on a connection asks for them again with a resend request.

**Why.** The member's record of its orders is built from these reports: a missing fill means it does
not know it has traded, and a missing cancel confirmation means it believes an order is in the market
when it is not.

**Where it holds.** In the sequencer, which forwards reports to the gateway the session is bound to and
keeps the reports a gateway has not received; in a new leader, which forwards the reports its
predecessor had not; and in the gateways' resend handling. Design: section 4.4 of
[change_of_sequencer_leader.md](availability/change_of_sequencer_leader.md), and
[session_binding.md](availability/session_binding.md). The work is spread across several of the
sequencer's jobs: the reports waiting for the follower, the kept reports, the record of what the
leader forwarded, and the session state.

**What checks it.** `ha_test.py` scenario 65, in which reports the leader received but never forwarded
reach the member from the new leader, scenarios 177 to 179, in which a binary member is sent
exactly the reports it does not have, and the session scenarios.

**Today: holds on the paths tested, with two known gaps.**

- A report that reached neither sequencer, for example because the matching engine's connection to the
  follower was down when the leader died, can be recovered only by an order status enquiry (R-0002),
  which the venue does not answer: [BUG-0089](bug_list.md#bug_0089).
- A resend from far back, or a member logging on after being away most of the day, makes the sequencer
  read much of the day's WAL on the thread that sequences orders, so late in a busy day one member's
  request could stop the sequencer taking orders for minutes:
  [BUG-0113](bug_list.md#bug_0113). The reports are delivered; the cost breaks the framework principles
  about order-handling threads.

### V9. Within a log, sequence numbers only go forward (G4)

**Agreed** with Andrew, 11 October 2026.

**The principle.** Every record in a sequencer's log has its own sequence number, and the numbers only
go forward: no number that anything has acted on is ever given to a second command. A follower moves
its counter past every record it writes, however the record reached it, and an instance that takes the
lead numbers new commands from the highest record its log holds, plus one. As a second line of
defence, the matching engine refuses any command whose number is not above the highest it has already
acted on (`MatchingEngineThread::sequence_goes_backwards`), logs the refusal as an error naming both
numbers, and sends the member a rejection.

A follower repairing its log (V10) may discard records an old leader wrote and then hold its new
leader's records under the same numbers. The discarded records were never acted on by the matching
engine (V5), and no member was answered for them.

**Why.** Sequence numbers are how every part of the venue knows where it is and what it has missed:
the matching engine, the publishers, a follower, and the gateways. A number given to two commands
would let two components agree they were at the same point while holding different commands.

**Where it holds.** In the sequencer's numbering when it takes the lead (section 4.1 of
[change_of_sequencer_leader.md](availability/change_of_sequencer_leader.md)), and in the matching
engine's refusal.

**What checks it.** The numbering checks in `ha_test.py` scenarios 1 and 59.

**Today: holds.**

### V10. A follower's log becomes a copy of its leader's (G5)

**Agreed** with Andrew, 11 October 2026.

**The principle.** When an instance rejoins the pair as follower, after being disconnected, after
restarting, or as an old leader after the lead changed, its log is made an exact copy of its leader's
before it counts as holding anything. Records it holds that its leader does not are discarded, and
records it lacks are sent to it.

**How.** Each record carries the epoch of the leadership that wrote it, so two records with the same
number and epoch are the same record. The follower and leader exchange the number and epoch of their
last records to find the last record on which the two logs agree. The follower discards everything
after it, and logs at Warning what it discarded; the leader sends everything after it, in order, and
only then live records. Until then the follower writes no live records, and the leader counts it as
behind, so under V4 it may not take over.

**Why.** A follower whose log had a gap or held records its leader does not could take over, and the
matching engine would catch up from a log missing records; the publishers and the order activity
recorder would read a log that disagrees with the one the venue acted on. And the leader can say its
follower holds everything again (V4) only once it knows the two logs agree.

**Where it holds.** In the follower's log repair ([follower_log_repair.md](availability/follower_log_repair.md)),
in the library's `ReplicatedWal`, which has the leading sequencer's reading thread send the follower the records
it missed ([following_the_wal.md](availability/following_the_wal.md)).

**What checks it.** `ha_test.py` scenario 62, and the scenarios in section 8 of the repair design, each
of which was made to fail with the repair disabled.

**Today: holds.**

### V11. A fault in the standby is a loss of resilience, not a loss of service

**Agreed** with Andrew, 11 October 2026; that it covers performance as well, 24 November 2026.

**The principle.** While the instance that serves is working, nothing wrong with its standby stops the
venue trading. This applies to every pair: the follower sequencer, the follower matching engine, and
the arbiter that is not active. The venue carries on without a standby, reports loudly that it is doing
so for as long as it lasts, and returns to being protected cleanly when the standby is back. It never
halts itself because a standby has been unwell, however long that lasts; whether to halt is for the
operators.

Nor does a missing standby slow the venue down. Members' orders and reports go on at the speed they had with
it: a car's engine does not slow down because its air bag has failed. What is accepted instead is a worse
outcome from a second failure while the standby is missing, as driving on accepts a worse outcome from a crash.
So while the leading sequencer waits for a voter to confirm that its follower may not lead, it goes on sending
members their reports as their records are written, rather than holding them until the records are committed
([BUG-0285](bug_list.md#bug_0285)).

**Why.** Otherwise a fault in the backup becomes an outage, and a standby that is alive but stalled
becomes more dangerous than one that has died.

**What it costs.** While there is no standby, the serving instance is the only copy: if it dies,
trading stops until it returns (V4), and if its machine is lost for good, the commands only it held
are lost.

**Where it holds.** In the leading sequencer's running-alone logic, together with V4, which keeps a
follower that fell behind from leading later. Decided in section 7 of
[change_of_sequencer_leader.md](availability/change_of_sequencer_leader.md).

**What checks it.** `ha_test.py` scenario 63.

**Today: trading continues, but the rest is not yet true.**

- The venue does not report loudly: it says so once, when the follower falls behind, and not at all
  when no follower is connected ([BUG-0134](bug_list.md#bug_0134)).
- While the leader trades alone, a power failure on its machine can lose the last several seconds of
  the record ([BUG-0135](bug_list.md#bug_0135)).
- Whether any copy of the log outside the leader's machine could recover what is lost with it is not
  known ([BUG-0136](bug_list.md#bug_0136)).

### V12. Every trading day starts fresh

**Agreed** with Andrew, 11 October 2026.

**The principle.** At the end of each trading day every component is stopped and every file the venue
wrote that day is archived: the sequencers' logs, the matching engine's open-order region, the epoch
files, the lease promise records, the arbiter's component statements and the application logs. The
next day starts with none of them. A log never spans two trading days, and nothing is carried from one
day into the next except what is loaded at the start of the day: the reference data, and long orders
if they are ever implemented (V2). A component that finds a file written on a different trading day
refuses to start, and says which file and which day, rather than treating it as a restart.

**Why.** It bounds how much any component has to read or recover to one day, it means a defect cannot
carry damage from one day into the next, and V2's statement that the log is the record rests on it. A
component tells a restart from a fresh start by whether its files are present, so a file left over
from an earlier day must be refused, not mistaken for a restart.

**Where it should hold.** In a start-of-day and an end-of-day procedure, and in each component's
start-up. The phases of the day are in [trading_phases.md](venue/trading_phases.md).

**What checks it.** Scenario 114 of `ha_test.py`: the sequencer, matching engine, arbiter and publisher,
started for the next day on the files of the day just run, each refuse to start and name a file and the
day it belongs to. `scripts/trading_day_test.py` runs two trading days through the procedures that start
and end a day, and checks that the end archives every file of the day and leaves none of them behind.

**Today: it holds where every component runs on one machine.** `scripts/trading_day.py end` stops every
component and archives every file of the day, but only on one machine: on several, it finds no sequencer to
ask once the sequencers' machines have been ended. The design that replaces it, in which every component
shuts itself down when it receives the last event of the day and its launcher then archives its files, is in section 4 of
[start_and_end_of_day.md](venue/start_and_end_of_day.md) and is not built. Whatever ends the day, `scripts/trading_day.py start` refuses while a file of another day that a component reads when
it starts is present. A Quill log or captured output of another day does not stop a start, because its
name carries its day and the new day writes to files of its own; nor does the credentials file, which the
start overwrites before any component runs. Every component is given the trading day on
its command line. Every file in section 2.1 of [start_and_end_of_day.md](venue/start_and_end_of_day.md)
that a component reads when it starts records the day it belongs to, and the component refuses one from
another day, or one that records none: the sequencer's WAL, epoch, lease promise and record of the last
engine routed to; the publisher's WAL; the matching engine's open-order region, epoch and lease promise;
and the arbiter's lease promise and record of statements. The Quill logs and captured output of the
components that `devenv.py` and `trading_day.py` start are named by day ([BUG-0137](bug_list.md#bug_0137)).

### V13. Nothing the venue needs in order to run depends on something optional

**Agreed** with Andrew, 11 October 2026.

**The principle.** Prometheus, Grafana, and anything else that is optional are never something the
venue needs in order to trade, change leader or recover. The venue works the same with them absent.

**Why.** Something optional will, sooner or later, be absent, and if trading depends on it, its absence
becomes an outage. It is the same reasoning as V11: what is not essential must not be able to stop the
service. It is also why warnings the operators must see, such as a venue running without a standby
([BUG-0134](bug_list.md#bug_0134)), are logged as well as reported as metrics.

**Where it holds.** In keeping metrics out of every decision the venue makes: each process serves its
metrics for Prometheus to read, and reads nothing back.

**What checks it.** Nothing directly.

**Today: holds, as far as checked.** Nothing on the order path or in the high availability decisions
examined during this review reads from Prometheus; every place has not been searched.

### V14. An instance interrupted twice is a loss of service, and is not restarted again

**Agreed** with Andrew, 11 October 2026.

**The principle.** If an instance dies and returns, and then dies again, its supervisor stops
restarting it, and the venue treats it as a loss of service, not as two recoveries.

**Why.** A leader that dies and is restarted within its lease period keeps the lead, so the pair never
changes leader, and members get a silent gap each time: orders are accepted and not answered, and
cancels cannot get through. The gaps never reach the 5 seconds without a leading matching engine after
which the venue stops accepting, so nothing is said. One interruption is a fault; two are a pattern. Giving up
at the second leaves the instance absent for longer than a lease period, so its follower takes over
under the lease rules (V3).

**Where it holds.** In the supervisor: `launch.py --max-interruptions 2` gives up at the second
interruption and records `gave up` ([process_death.md](availability/process_death.md)).

**What checks it.** Not yet checked here.

**Today: partly built.** The supervisor's part is built. When the instance that will not stay up is the
last one left, the venue is to halt, and that is not built. The halt itself exists: an operator declares one, and the
sequencer declares one when no matching engine can trade within the limit on automatic recovery
([voided_commands.md](availability/voided_commands.md)). Nothing yet declares one when the supervisor gives up on
the last instance.

---

## Proposed additions

All seven positions proposed for this page were accepted on 11 October 2026 and are written into it:
the fixed identities of primary and secondary under "Words used here"; the supervisor and the voter
that declines under V3; the engine catching up first under V5; threads created only through
`ThreadWithJoinTimeout` under F8; and V13 and V14 as principles of their own.

## Open questions

All the open questions on this page have been answered, and the answers are written into the
principles they concern.

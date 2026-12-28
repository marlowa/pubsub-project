# Project status {#project_status}

The version is 0.8.0. The design rests on the principles in [design_principles.md](design_principles.md),
which the build enforces where it can. This page says what the project is, what has been shown to work,
what is known to be wrong, and where anyone picking it up should start.

## What exists

- **The framework**, `libraries/pubsub_itc_fw`: a reactor, inter-thread queues, pool and slab
  allocators, TCP inter-process communication, timers, a memory-mapped write-ahead log, pub/sub
  over that WAL, and a serialisation code generator.
- **A trading venue built on it**, in `applications/`: FIX and binary order gateways, a sequencer,
  a matching engine, matching engine publishers, a drop copy gateway, an order activity recorder that
  publishes every order's events to Kafka, an authentication service, arbiters and a witness. The
  sequencer, matching engine, matching engine publisher, order activity recorder and arbiters each run
  as a pair of instances, of which one leads.
- **An external messaging library**, `libraries/external_messaging`, through which the order
  activity recorder publishes to Kafka, or to an implementation that keeps the events in memory.
- **A Java admin service and FIX test client**, in `java/`.
- **A functional specification**, `docs/book`, stating 240 requirements, with a chapter that
  describes every setting each component reads.
- **One list of design principles**, [design_principles.md](design_principles.md), agreed, with
  where each holds and where it is broken today.

## What has been shown to work

- **A trading day under load.** `perf_run.py --profile profiles/trading_day.toml` runs a shaped day
  of several million orders with cancels.
- **Failover and restart of each pair.** `ha_test.py` has 163 scenarios: killing each component,
  restarting each in each role, stopping a whole machine, a member's open orders surviving a restart
  of the matching engine and a change of engine leader, a command that crashes both engines being
  voided, orders held while no engine leads, reports held for a gateway surviving the death of
  the sequencer holding them, a follower sequencer that has lost the first file of its WAL being
  sent every record again, a trading day run by its schedule through a change of the schedule and of leader, a restarted matching engine replaying the day without sending its reports again, a FIX gateway overloaded beyond its limit on unanswered commands, a returning member sent its undelivered reports in order and without holding up other members' orders, a member sent the reports of its cancelled orders before the acknowledgement of an order it sent after them, a FIX member's resend reaching back to the start of its session holding up no other member's orders, each component refusing the files of another trading day, a trading day whose external record was left incomplete published again from its archived WAL, and many members logging on to both order gateways at the same moment while another sends orders. All 162 scenarios passed in one run of the whole suite on 22 December 2026, which took four and a quarter hours. The 56 that
  also run with the secondary matching engine leading first passed that way on the same day, in an hour. After each scenario both matching engines are run on its WAL and must give the reports the
  WAL holds, with a sequencer that reads their reports more slowly than they send them, so that each
  run depends on the engine pacing its reports ([BUG-0234](bug_list.md#bug_0234)).
- **The FIX session layer.** Resend requests are answered with the real execution reports, a
  member's numbering continues across a reconnect and a change of gateway, and gaps in what a
  member sends are detected and asked for.
- **The drop copy gateway.** Two instances, a and b, each send a drop copy client a copy of every
  execution report of the firms and comp ids it watches, read from the matching engine publishers. A
  client can log on to either; the reports published before its logon are sent marked `PossResend`,
  because the other instance may have sent them already ([drop_copy.md](venue/drop_copy.md), section
  4.3). Scenarios 140 to 146 check the copies, a resend, a burst of orders, a restart of an instance,
  a change of sequencer leader, the gateway types, the watch kept on a quiet session, and a client
  moving from a to b.

## What is known to be wrong

The [bug list](bug_list.md) holds 71 open entries, 4 of them high severity. Each one is judged,
with its evidence, in [the review of the bug list](bug_review.md), which also sets the order in which
they are being fixed. The ones most likely to matter first, by design area:

- **The specification is mostly untested.** 68 of 205 requirements are verified by a scenario, and
  one more by a TLA+ model (`scripts/check_book_requirements.py` counts them; the missing scenarios that matter most are
  [BUG-0371](bug_list.md#bug_0371) to [BUG-0377](bug_list.md#bug_0377)). A scenario
  passing has repeatedly been found to say less than it appeared to, so treat untested requirements
  as unverified.
- **Locks and heap allocation on the order path.** The design is meant to have neither. Timers are created while
  each thread initialises and only started and stopped during the day, with no lock
  ([BUG-0128](bug_list.md#bug_0128), closed). No order-path application thread allocates from the heap while orders
  flow, as `scripts/heap_allocation_count.py` measures it (principle F5); the reactor threads call it a few times a
  second from their housekeeping ([BUG-0363](bug_list.md#bug_0363)).
- **Messages that cannot be decoded.** The gateways refuse any order too large for the venue to carry, with limits
  on each field's length and each group's entries ([BUG-0324](bug_list.md#bug_0324), closed). A matching engine that
  cannot decode a member's command refuses it with an execution report, and goes on to the next command
  ([BUG-0326](bug_list.md#bug_0326), closed). Every other part of the venue logs a message from another
  part that it cannot decode at Error, and each process has one largest message, 1 MiB, with a send over it refused
  ([BUG-0327](bug_list.md#bug_0327), closed). Whether a message definition should declare how long a list or a string
  may be is still to decide ([BUG-0329](bug_list.md#bug_0329)).
- **High availability.** The machinery is in the library, as agreed in
  [ha_in_the_library.md](availability/ha_in_the_library.md) and
  [ha_library_boundary.md](availability/ha_library_boundary.md). A matching engine that stays connected and
  stops working is judged by the leading sequencer and replaced by the other engine
  ([a_matching_engine_that_stops_working.md](availability/a_matching_engine_that_stops_working.md)). Open
  defects include a restarted sequencer or matching engine taking longer to start than its peer's lease
  ([BUG-0121](bug_list.md#bug_0121)), and a venue running without a standby saying so too quietly ([BUG-0134](bug_list.md#bug_0134)).
- **The trading day is built, and only lightly tried.** Every phase is entered on request or at the time in
  the day's schedule, the close cancels every open order, every member is told of each change, each
  component refuses a file left from another day, and `scripts/trading_day.py` starts a day. At the end of
  the day every component shuts itself down, keeping a file of its last trading state, and its launcher
  archives its files; `trading_day.py end` archives, on an operator's word, the files of a component that
  missed the end ([BUG-0137](bug_list.md#bug_0137), closed). This is checked by `scripts/trading_day_test.py`
  and by `ha_test.py` scenarios that lose the leading sequencer during the end of day. A trading halt is venue-wide;
  halting one instrument is part of the design of the venue's list of instruments ([BUG-0242](bug_list.md#bug_0242)).
- **The write-ahead log is never trimmed**: it is kept whole for the trading day, by decision, so the disk must
  hold a day of it. Nothing yet checks at start-up that it can ([BUG-0048](bug_list.md#bug_0048)). A recovery
  service will answer members' resend requests from its own store of the most recent 100,000 messages sent to each
  member, with a FIX gap fill for anything older ([BUG-0113](bug_list.md#bug_0113)); it is not built.

## What comes next

Every open entry of the bug list is judged against the design principles in [bug_review.md](bug_review.md),
which recommends an order of work for each area of the design. The risks the venue is released with are
recorded there, in the section "The end of phase 12": every open entry. The work now, agreed on 22 December 2026, is
four entries in order: BUG-0203 (closed on 22 December 2026), BUG-0287 (closed on 23 December 2026), BUG-0135 (closed on 23 December 2026), and
BUG-0343 with BUG-0342 (both closed on 23 December 2026). New features, including further pub/sub work, are
taken up alongside the bug list. The order activity recorder is built for Kafka ([order_activity_recorder.md](venue/order_activity_recorder.md)). How the design reached its present
shape is recorded in [the history of restoring the design](history/recovery_plan.md).

## Where to start

1. [The documentation contents](../docs/README.md), then [orientation](orientation/README.md) for what the
   venue is and how to build it.
2. Build, release, deploy and run with `./scripts/devsetup.sh`. The filesystem holding the
   sequencer's WAL must be mounted `lazytime`; see
   [filesystem requirements](operations/filesystem_requirements.md).
3. Run `python3 scripts/ha_test.py --scenario all` against the deployed venue.
4. Build and check the specification with `make -C docs/book check`, on a machine with a current TeX Live such as
   TeX Live 2023. RHEL 8 and Rocky 8 cannot build it from their own packages, and the Makefile says what is missing.
5. Read `coding-rules-for-ai-chatbots.txt` in the repository root before changing code; the build
   enforces much of what it says.

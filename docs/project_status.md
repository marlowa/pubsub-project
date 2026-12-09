# Project status {#project_status}

The version is 0.7.0. New features are frozen while the design is restored, phase by phase, under
[the plan for restoring the design](recovery_plan.md). Phases 1 to 11 of that plan are finished, and
phase 12, working through the bug list, is under way. This page says what the project is, what has
been shown to work, what is known to be wrong, and where anyone picking it up should start.

## What exists

- **The framework**, `libraries/pubsub_itc_fw`: a reactor, inter-thread queues, pool and slab
  allocators, TCP inter-process communication, timers, a memory-mapped write-ahead log, pub/sub
  over that WAL, and a serialisation code generator.
- **A trading venue built on it**, in `applications/`: FIX and binary order gateways, a sequencer,
  a matching engine, an authentication service, arbiters and a witness. The sequencer, matching
  engine and arbiters each run as a pair of instances.
- **A Java admin service and FIX test client**, in `java/`.
- **A functional specification**, `docs/book`, stating 188 requirements.
- **One list of design principles**, [design_principles.md](design_principles.md), agreed, with
  where each holds and where it is broken today.

## What has been shown to work

- **A trading day under load.** `perf_run.py --profile profiles/trading_day.toml` runs a shaped day
  of several million orders with cancels.
- **Failover and restart of each pair.** `ha_test.py` has 145 scenarios: killing each component,
  restarting each in each role, stopping a whole machine, a member's open orders surviving a restart
  of the matching engine and a change of engine leader, a command that crashes both engines being
  voided, orders held while no engine leads, reports held for a gateway surviving the death of
  the sequencer holding them, a follower sequencer that has lost the first file of its WAL being
  sent every record again, a trading day run by its schedule through a change of the schedule and of leader, a restarted matching engine replaying the day without sending its reports again, a FIX gateway overloaded beyond its limit on unanswered commands, a returning member sent its undelivered reports in order and without holding up other members' orders, a member sent the reports of its cancelled orders before the acknowledgement of an order it sent after them, a FIX member's resend reaching back to the start of its session holding up no other member's orders, and each component refusing the files of another trading day. Every scenario passed in the release check of version 0.7.0,
  apart from scenarios 140 to 146, the drop copy gateway's, which are newer and pass when run on their own; the 54 that
  also run with the secondary matching engine leading first pass that way too. After each scenario both matching engines are run on its WAL and must give the reports the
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

The [bug list](bug_list.md) holds 46 open entries, 2 of them high severity. Each one is judged,
with its evidence, in [the review of the bug list](bug_review.md), which also sets the order in which
they are being fixed. The ones most likely to matter first, by design area:

- **The specification is mostly untested.** 56 of 188 requirements are verified by a scenario, and
  one more by a TLA+ model (`scripts/check_book_requirements.py` counts them; [BUG-0068](bug_list.md#bug_0068)). A scenario
  passing has repeatedly been found to say less than it appeared to, so treat untested requirements
  as unverified.
- **Locks and heap allocation on the order path.** The design is meant to have neither. The reactor takes a
  lock for its timers ([BUG-0128](bug_list.md#bug_0128)), though not for each order, and the WAL copies each record
  larger than 512 bytes, such as an order with party or underlying groups, through a buffer allocated from the heap
  ([BUG-0323](bug_list.md#bug_0323)); principles F2 and F5 in [design_principles.md](design_principles.md) record them.
- **One member's order can stop a FIX gateway.** Nothing limits the size of an order's repeating groups, and an
  order message too large for the framework's 64 KiB outbound slab stops the gateway, by reading of the code; a
  smaller one can be accepted without its execution report being sent ([BUG-0324](bug_list.md#bug_0324)).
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
- **The write-ahead log is never reclaimed during the day** ([BUG-0048](bug_list.md#bug_0048)).
  How long history is kept is decided: a recovery service will answer members' resend requests from its own
  store of the most recent 100,000 messages sent to each member, with a FIX gap fill for anything older
  ([BUG-0113](bug_list.md#bug_0113)). The WAL then has to reach back only as far as the follower sequencer has
  acknowledged and the matching engine has checkpointed. Neither the recovery service nor the reclaiming of the
  WAL is built.

## What comes next

The order is set by [the plan for restoring the design](recovery_plan.md), and each phase ends with a
review at which Andrew decides whether the next starts. Phases 1 to 11 are finished; the plan's
"Already done" section says what each one delivered. Together they wrote down and agreed the design
principles, made the build enforce the ones about locks and threads, moved the high availability
machinery from the sequencer and the matching engine into the library, made the matching engine
deterministic with both engines applying the WAL, put the check against sequencing a command twice in
one place, divided the sequencer and the matching engine into parts with one job each, and checked the
models and documents against the principles.

Phase 12, returning to the bug list, is under way. Every open entry has been judged against the
principles in [bug_review.md](bug_review.md), and the entries are being fixed in the order agreed there:
first the breaches of a principle whose remedy is small, then those that need a short design first.
The phase is finished when there is an agreed set of the guarantees the venue gives, evidence for which
of them hold, and a recorded decision about which remaining risks are accepted.

New features, including further pub/sub work and the order activity recorder, wait until the plan is finished.
The trading day and its phases are already built, as described above.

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

# A restarted matching engine sends the reports the WAL never received {#reports_kept_in_the_region}

**Status: a design, not yet built.** It answers [BUG-0378](../bug_list.md#bug_0378). Andrew decided on 28
December 2026 that the region is to hold each report until the WAL has it, and on the same day that the
ring described here is sized by a setting rather than freed by an acknowledgement (section 5).

## 1. What goes wrong

When the matching engine applies a command, it changes the order in its region, hands the command's
report to its connection to the sequencers, and then publishes the region's position: "this region is
current to command N" ([open_order_checkpoint.md](../durability/open_order_checkpoint.md), "On the hot
path"). The position is published last so that an engine that dies before publishing has the command
applied again when it is restarted, which rebuilds both the order and its report.

That argument assumes the report is safe once it has been handed to the connection. It is not. After the
publish, the report can still be waiting in the engine's queue of bytes to be written, in the kernel's
buffers, on the network, or in the sequencer's hands before the sequencer has written it to the WAL. If the
engine is killed then, the report is lost. The restarted engine takes its book from the region, which
already holds the order, and asks to be caught up only from the commands after N, so it never applies the
command again, and nothing else produces the report. The member is never told that its order is on the
book, and the order can then trade.

## 2. What the restarted engine already knows

When a restarted engine's catch-up starts, the leading sequencer tells it the last command whose reports
the WAL holds every one of (`WalFollowStarted.application_value`, kept as
`EngineCatchUp::reports_in_wal_through`). Call it R. The engine already leaves out the report of any
command at or before R that its catch-up produces again. So the reports that can be missing are exactly
those of the commands after R and up to N: the commands the region says are applied, whose reports the
WAL does not yet hold.

An engine that follows the WAL already solves the same problem in memory: it keeps the reports it produces,
and when it takes the lead it sends those of the commands after R (`FollowerReportComparison`,
`send_kept_reports_after`). What a killed engine lacks is a copy of its recent reports that outlives the
process.

## 3. The design

**A second mapped region holds the engine's most recent reports**, in a ring of fixed-size slots, kept
beside the open-order region and surviving the process in the same way.

- **Writing.** Each report the engine sends is copied into the next slot of the ring before it is handed
  to the connection: the encoded report, the command that produced it, the command it answers, and the
  session it is for. When the ring is full, the oldest slot is written over. The ring's header records the
  lowest command all of whose reports are still in the ring: when a slot is written over, that figure
  moves past the command whose report it held.
- **The order of steps** for a command becomes: change the order in the open-order region, copy the
  report into the ring, hand the report to the connection, publish the position. A death before the
  publish is handled as now, by the command being applied again. A death after it finds the report in
  the ring.
- **Recovery.** When the catch-up starts and R is known, the engine sends, before any report its catch-up
  produces, every report in the ring whose command is after R and at or before N, oldest first, each marked
  as a possible repeat, exactly as a promoted engine sends the reports it kept. A report whose command is
  after R may already be in the WAL, because R is the last command of which the WAL holds every report,
  not the last of which it holds any. Such a report is sent twice, marked as a possible repeat, which is
  the safe direction: a member can recognise a repeat, but cannot recover a report it is never sent.
- **When the ring has not held enough.** If the lowest command the ring still holds every report of is
  more than one after R, some reports the WAL lacks have been written over and cannot be sent. The engine
  says so in one line at Critical, which reaches syslog and so an operator, naming R and that command,
  and carries on: the reports it does hold are still sent. It also sends a test event saying so, so that
  a test can see it without reading the Quill log.

**The size of the ring is a required setting**, `[order_book] reports_kept_after_a_restart`, as every
setting is. It must hold the reports of every command whose reports can be on their way at once. The
engine already limits that: it stops reading commands when 4,096 of its reports have been sent and not
yet handed to the kernel ([pacing_the_engines_reports.md](pacing_the_engines_reports.md)). The proposed
setting is 65,536 reports, sixteen times that, which also covers the kernel's buffers and the sequencer's
queue. A slot holds the largest encoded report the venue can produce, so at about 512 bytes a slot the
ring takes 32 MB, locked in memory with the open-order region.

## 4. What it costs, and how it is tested

**The ordinary path does one more copy for each report**: a few hundred bytes into memory already
mapped, locked and touched, and two stores to the ring's header. The normal path must not get slower, so
the cost is measured with the matching engine's benchmark before and after, three runs each. A
difference under 10 ns does not matter.

**Tests.**

| What | What it requires |
|---|---|
| Unit tests of the ring | written over oldest first; the lowest command fully held moves as slots are written over; readable by a new process after the old one is killed; refused when written by another build or with another slot size, as the open-order region is |
| Unit tests of recovery | the reports of the commands after R and at or before N are sent, oldest first, marked; none at or before R; a ring that has not held enough says so and still sends what it holds |
| A scenario that kills the engine inside the window | a test event stops the engine sending reports after it has published a command's position. The engine is killed, started again, and the member must be sent that command's report, marked as a possible repeat. The scenario's check that replaying the WAL produces the reports the WAL holds must pass |

## 5. Why a ring of fixed size, and not an acknowledgement

The ring frees nothing when the WAL takes a report: it relies on its size to hold every report that can
be on its way, and it says so when that was not enough. The alternative is for the leading sequencer to
tell the leading engine, as it writes the engine's reports, the last command whose reports the WAL now
holds. The engine would then free each slot exactly when it is no longer needed, and could never lose a
report to the ring being too small. But it adds a message from the sequencer to the engine on the
ordinary path, and a ring is still needed to hold the reports until that message arrives.

**Andrew chose the ring sized by a setting, with a line at Critical when it was not enough**, because it adds
nothing to the messages of the ordinary path, and a ring sixteen times the engine's own limit on reports in
flight is not expected ever to be too small.

## See also

- [Recovering the open orders after a process restart](../durability/open_order_checkpoint.md) — the
  open-order region, and the order of steps on the hot path
- [Pacing the matching engine's reports](pacing_the_engines_reports.md) — the limit on the reports in
  flight
- [Catching up from far back](far_back_catch_up.md) — how a catch-up leaves out the reports the WAL holds

---

Back to [High availability](../availability/README.md).

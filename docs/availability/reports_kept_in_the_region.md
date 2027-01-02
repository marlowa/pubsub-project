# A restarted matching engine sends the reports the WAL never received {#reports_kept_in_the_region}

**Status: built.** It answers [BUG-0378](../bug_list.md#bug_0378). Andrew decided on 28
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

**A second mapped file holds the engine's most recent reports**, beside the open-order region, with
`.reports` added to the region's name, and surviving the process in the same way. It is a ring of records
of any length (`pubsub_itc_fw::MappedRecordRing`), because a report can be as large as the order it
answers, up to 32 KiB, which a ring of fixed-size slots could hold only by giving every slot that size.

- **Writing.** Each report the engine sends is copied into the ring before it is handed to the
  connection: the encoded report, keyed by the command that produced it, with the command it answers and
  the session it is for. When the ring is full, each record written takes the place of the oldest. The
  writer never reads the oldest record to make room: each record is followed by its own length, so a
  process opening the ring again finds the records by walking back from the newest. A death part way
  through writing a record loses that record and nothing else: before writing, the writer records how far
  its writing is about to reach, and a reader trusts no record those bytes may have written over.
- **The order of steps** for a command becomes: change the order in the open-order region, copy the
  report into the ring, hand the report to the connection, publish the position. A death before the
  publish is handled as before, by the command being applied again. A death after it finds the report in
  the ring.
- **Recovery.** The engine that is to send reports, which is one catching up to lead or, with high
  availability off, the one instance, sends at the first catch-up of its process, once R is known and
  before any report the catch-up produces, every report in the ring whose command is after R and at or
  before N, oldest first, each marked as a possible repeat, as a promoted engine sends the reports it
  kept. A restarted engine that follows its peer sends none: the peer took the lead with the reports it
  kept while following. A report whose command is after R may already be in the WAL, because R is the
  last command of which the WAL holds every report, not the last of which it holds any. Such a report is
  sent twice, marked as a possible repeat, which is the safe direction: a member can recognise a repeat,
  but cannot recover a report it is never sent.
- **Which commands the ring holds every report of.** A new region is given a new ring, which holds every
  report from the first command. A ring that cannot be used, or that belongs to another trading day, is
  replaced by a new one, with a warning, and holds every report only of the commands after N. Once the
  ring has written over a record, it holds every report only of the commands after the oldest it still
  holds a report of, because that command's earlier reports may be among those written over.
- **When the ring has not held enough.** If a command after R and at or before N comes before the first
  command the ring holds every report of, its reports may never have reached the WAL and cannot be sent.
  The engine says so in one line at Critical, which reaches syslog and so an operator, naming the
  commands, and carries on: the reports it does hold are still sent. It also sends the test event
  `RecentReportsSent`, saying so, which it sends in every case with the number of reports sent.

**The size of the ring is a required setting**, `[order_book] reports_kept_bytes`, as every setting is:
a whole number of 32 bytes. It must hold the reports of every command whose reports can be on their way at
once. The engine limits that: it stops reading commands when 4,096 of its reports, or 16 MB of them, have been
sent and not yet handed to the kernel ([pacing_the_engines_reports.md](pacing_the_engines_reports.md)). It works
out from that how many bytes can be on their way, and refuses to start if this setting is smaller.

**The same setting sizes the other three places the engine keeps reports**: those it can send again when a connection
closes, those it holds until it knows whether it may send them, and those it compares with the leading engine's while
it follows. So an engine uses four times the setting. The files supplied set 160 MB, 640 MB in all. Each
place keeps up to 100,000 reports, and 160 MB holds that many if they average no more than 1,600 bytes. A venue
whose reports are larger should raise it.

The ring is locked in memory with the open-order region, and
is removed with it: by `devenv.py --fresh-book`, by `ha_test.py` before each scenario, and at the end of
the day, when it is archived with the region.

## 4. What it costs, and how it is tested

**The ordinary path does one more copy for each report**: a few hundred bytes into memory already
mapped, locked and touched, a 24-byte header before them and their length after them, and two stores to
the ring's header. `mapped_record_ring_bench` measures this for a record of 300 bytes, about the size of a
usual report, in a ring of 64 MB that is locked in memory and already full. Pinned to one core, each of
three runs gives a median of 19 ns for each report, and 23 to 24 ns at the 90th percentile. In a ring of
1 MB, which fits in the processor's caches, the median is 14 to 15 ns, so the rest is the cost of writing
to main memory. An order takes about 98 microseconds to cross the venue, so this adds about one part in
five thousand.

**Tests.**

| What | What it requires |
|---|---|
| Unit tests of the ring, `MappedRecordRingTest` | records of any length survive the ring being opened again, oldest first; a full ring holds the newest records with none missing between them; a record too large is refused; a ring of another capacity or format, or a file that is not a ring, is refused and left as it was; a record left unfinished by a death is not held, nor is an older record it may have written over, even after a smaller record is written |
| Scenario 167, `reports_kept_through_a_restart` | with one engine, `[test_events] stop_sending_reports_after_cl_ord_id` makes it hold every report after a named order, so that three orders are applied, and their positions published, with their reports never reaching the WAL. The engine is killed and started again, must say in `RecentReportsSent` that it sent at least the three and that none may be lost, and the member must be sent each order's acceptance once, marked PossResend. The scenario's check that replaying the WAL produces the reports the WAL holds must pass |

The engine's part, which reports it sends from the ring, is tested by the scenario and not by unit tests:
the matching engine's thread is not built in the unit tests.

## 5. Why a ring of fixed size, and not an acknowledgement

The ring frees nothing when the WAL takes a report: it relies on its size to hold every report that can
be on its way, and it says so when that was not enough. The alternative is for the leading sequencer to
tell the leading engine, as it writes the engine's reports, the last command whose reports the WAL now
holds. The engine would then free each record exactly when it is no longer needed, and could never lose a
report to the ring being too small. But it adds a message from the sequencer to the engine on the
ordinary path, and a ring is still needed to hold the reports until that message arrives.

**Andrew chose the ring sized by a setting, with a line at Critical when it was not enough**, because it adds
nothing to the messages of the ordinary path, and a ring some fifty times the engine's own limit on reports in
flight is not expected ever to be too small.

## See also

- [Recovering the open orders after a process restart](../durability/open_order_checkpoint.md) — the
  open-order region, and the order of steps on the hot path
- [Pacing the matching engine's reports](pacing_the_engines_reports.md) — the limit on the reports in
  flight
- [Catching up from far back](far_back_catch_up.md) — how a catch-up leaves out the reports the WAL holds

---

Back to [High availability](../availability/README.md).

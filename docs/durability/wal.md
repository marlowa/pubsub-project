# Write-Ahead Log (WAL) {#wal}

The WAL is the framework's one durable, append-only record of things that have happened.
It is a **primitive**, reused by two otherwise-unrelated subsystems:

- the **sequencer**, where it is the authoritative order log that leader-follower high
  availability is built on (see [WAL and High Availability](../availability/wal_and_ha.md)); and
- the **matching engine publisher**, where it is the retained backlog that pub/sub subscribers
  stream from and replay (see [Pub/Sub](../pubsub/pubsub.md)).

This document describes the WAL as a data structure — its format, its guarantees, and the
cursor/replay model. The two subsystems that build on it are documented separately.

---

## Design principle

The WAL exists to **separate the irreversible decision from its replayable effects.** A
record, once appended, is a fact: it happened, it has a sequence number, and it will read
back byte-for-byte forever. Everything downstream — matched trades, execution reports,
published topic pages — is a *reconstructable function of the log*. Nothing downstream is
allowed to be the source of truth for anything the WAL already records.

Two consequences follow, and they shape the whole design:

1. **Reading is trivial and total.** Recovery, replication, and pub/sub replay are all the
   same operation at bottom: read records from sequence number *N* onward. The library has one
   way of doing it, on a thread of its own: a follower sequencer's repair, the matching engine's
   catch-up and the publishers' subscriptions all use it
   ([following_the_wal.md](../availability/following_the_wal.md)).
2. **Appending is the only privileged act.** Whoever may append is a policy decision that
   lives *outside* the log (leadership, for the sequencer; leadership again, for the
   publisher). The log itself does not know or care who the writer is — it only guarantees
   that what was written reads back intact.

---

## On-disk format

Each WAL entry is a 24-byte header, the payload, and a checksum (`WalWriter.cpp`):

```
[ magic : 4 | length : 4 | seq_no : 8 | reserved : 8 | payload | checksum : 4 ]
```

- **magic** — a fixed marker (`0xFEEDFACE`) that begins every entry; lets a reader recognise a
  record boundary and detect where a torn write ends.
- **length** — the payload byte count, so a reader can find the checksum and the next entry
  without parsing the payload.
- **seq_no** — the record's sequence number, assigned by the writer. Monotonic and gap-free
  within a WAL.
- **reserved** — eight bytes, always zero.
- **payload** — opaque bytes. The WAL does not interpret them; what goes in the payload is
  the writer's convention (see *Payload conventions* below).
- **checksum** — a CRC-32C covering the entry, computed with the processor's `crc32` instruction. A reader that fails the checksum treats this
  entry, and everything after it, as *never having happened*.

### Replay is scan-from-zero, stop-on-damage

Replay scans from offset 0. On any checksum or bounds failure it **stops** and reports the
last good sequence number. Entries past the failure point are treated as "did not happen".

This makes the failure modes clean and symmetrical:

- **Tail corruption** (a torn final write after a crash) is *identical in effect to a clean
  crash before that entry committed.* The prefix up to the last good record is authoritative;
  the torn tail is discarded. No special-casing.
- **Mid-log corruption** is a genuine fault — a hole in an otherwise-valid log. The reader
  halts rather than skipping it; recovery is to promote a replica whose prefix is clean (a
  sequencer-HA concern, covered in [wal_and_ha.md](../availability/wal_and_ha.md)).

### Segmentation

A WAL is not one growing file but a sequence of fixed-size segments (`wal_000001.log`,
`wal_000002.log`, …). Each segment can be archived on its own.
Segmentation:

- **localises corruption** to a single segment,
- makes **truncation** a matter of deleting whole segments that are fully behind a safe
  point rather than rewriting a file, and
- makes the **disk-full** case predictable — a bounded, countable set of files.

---

## The writer

The WAL is **single-writer**. Exactly one thread appends to a given WAL, so no locking is
needed on the append path and `seq_no` is trivially monotonic and gap-free. Who that writer
*is* can change (a follower is promoted; a publisher gains leadership), but at any instant
there is one. On a following sequencer, too, the sequencer's thread writes every record the
leader sends. Builds with thread checks refuse an append from any other thread.

**`seq_no` continues across a change of writer; it does not restart.** A follower moves its
counter past every record it writes, and a sequencer that takes the lead numbers from the
highest record it holds plus one, so the sequence spans the failover unbroken. This is what
makes `seq_no` alone the total order over the log's whole life. The leader epoch, the epoch of
the leadership that numbered the record, is not part of the WAL frame and not part of the order
key. It is written in the small header at the front of each record's payload (see *Payload
conventions* below), and the library's replicated WAL reads it from there to build its table of
epochs, which it uses only to repair a rejoining follower's log
([follower_log_repair.md](../availability/follower_log_repair.md)). The sequencer's `WalRecord`
envelope also carries a copy of it, as `WalRecord.leader_epoch`. A record is located by `seq_no`
and nothing else. Restarting the numbering on promotion, or ordering by
`(epoch, seq_no)`, would both break this.

**No `fsync` per record.** Forcing each append to physical disk would cost tens to hundreds
of microseconds and is not how durability is achieved here. The log is written into
memory-mapped segments, and the operating system writes them back to disk in the background;
nothing in the venue syncs them while it runs. Where stronger durability is required
it comes from *replication to a second machine*, not from `fsync` on one — a WAL that exists
on two disks is safer than one `fsync`'d to a single disk that can still fail as a unit. The
cross-machine durability protocol is a sequencer-HA concern; see
[wal_and_ha.md](../availability/wal_and_ha.md).

---

## The cursor and replay model {#wal_cursor_replay}

A reader does not consume the WAL destructively; it holds a **cursor** — a position — and
advances it. This is the single mechanism behind recovery, replication, and pub/sub replay.

- A cursor is opened at a position and reads the next record on demand
  (`WalCursor::read_next(record_id, payload, size)`), yielding the sequence number and the
  payload bytes.
- Reaching the end simply means *caught up to the current head*. A cursor can be re-opened at
  its last position to pick up records appended since — so "wait for more" and "replay from
  the past" are the same code path, distinguished only by how far behind the head the cursor
  starts.
- **A lagging reader costs a cursor, not memory.** Because the backlog lives in the WAL on
  disk, a slow or replaying consumer holds only an integer position. There is no per-consumer
  buffer to grow; the retained WAL *is* the buffer, shared by every reader.

This last point is why the WAL is the natural backing store for topic pub/sub: fan-out to
many subscribers at different positions is just many cursors over one log. See
[Pub/Sub](../pubsub/pubsub.md).

### Retention and truncation

**The WAL is never trimmed.** It is kept whole for the whole trading day: no segment is deleted
while the venue runs. This is a decision, taken by Andrew on 25 December 2026 and recorded in the
[roadmap's decision log](../roadmap.md), not a gap waiting to be filled. The snapshot both the sequencer and
the publisher take (`Wal::take_snapshot`) records where the log has reached and deletes nothing.
`Wal::truncate_below`, which deletes the segments wholly below a sequence number, is used only by the
library's own tests and a benchmark, never by the venue. Every trading day starts with an empty log, so a log holds one day (principle V12), and at
the end of the day it is archived.

The reasons. The WAL is the venue's record of the day: it is archived, a past day is replayed from it,
and `wal_replay_check` replays the whole of it. And a matching engine whose saved open orders cannot be
read rebuilds its book by replaying the day's WAL from the start, which trimming would make impossible.

So the disk is sized to hold a day's WAL. Measured with `perf_run.py` at a cancel ratio of 0.88, each command, a
new order or a cancel request, adds about 833 bytes to the WAL, its execution report included, and an order is about
1.88 commands, so about 1,566 bytes. That is about 63 GB for one sequencer in a day of 40 million orders and 125 GB on
a machine running both sequencers. The figure changes whenever the set of messages sequenced for each order changes,
and is measured again then, by dividing a WAL's bytes by the commands it holds.

**Each sequencer checks its disk at start-up.** Once the WAL is open, the sequencer compares the free space on its
disk with what the busiest day it is configured for needs: the commands the record of command identifiers is reserved
for, twice `most_new_orders_in_a_day`, at `wal.bytes_for_each_command` bytes each, less what the WAL already holds
when the sequencer is started part way through the day. It logs the answer, at Warning when the space is short, and
starts either way: the figure is for the busiest day the venue could have, and a typical day is far smaller.

**Each sequencer warns when its disk is running short.** On its WAL check timer (`check_interval_seconds`)
each sequencer instance, leader and follower alike, compares the free space on the disk holding its WAL
with what the rest of the day needs, and logs a Warning when the free space is less (`WalDiskRoom`). What
the rest of the day needs is worked out from two things the sequencer already knows. The record of
command identifiers has a fixed capacity, and trading halts before it fills, so the commands the venue can
still take today are that capacity less the commands recorded so far. Each of them will add to the WAL
about what each command so far has added: the WAL's bytes so far divided by the commands recorded, a
figure that includes the execution reports recorded for each command. Nothing is judged until 10,000
commands are recorded, because before then the start-of-day records make each command look far more
expensive than it is. The Warning is logged once, when the answer changes, and an Info line follows if
room is made.

**If the disk fills anyway, the sequencer stops, and nothing already recorded is lost.** Each segment is
written out in full before anything is appended to it, so a full disk shows when a new segment cannot be
written out, never part way through a record. The WAL's helper thread, which makes segments ready ahead of
time, fails first; the sequencer's thread then tries to make the segment itself, and when that fails too
the append throws. The thread does not catch it: the failure is logged at Error and the process stops,
returning the status that says it stopped for a failure. The record that could not be appended is not in
the WAL, and every record before it is whole, so once room is made the sequencer can be started again and
replays them. `WalClassTest.AnAppendTheDiskCannotHoldThrowsAndLeavesEveryEarlierRecordWhole` checks this.

---

## Payload conventions

The WAL frame carries opaque payloads. `Wal::append`, which both the sequencer and the
matching engine publisher use, puts a small header at the front of every record's payload:

```
[ wall_time_ns : int64 ][ leader_epoch : int32 ][ pdu_id : int16 ][ pdu payload... ]
```

so a subscriber's page can carry the record's publish timestamp and its message type without
a separate catalog lookup, and so that the library knows which leadership numbered each record
without reading the application's message. `WalEntryContents.hpp` is the one place that knows
this layout: every reader of the log calls `read_wal_entry_contents` instead of counting out the
header itself. The DSL-encoded PDU follows. A reader that only wants to skip a
record needs nothing but the WAL frame's `length`; a reader that wants to *route* it reads
this header. For the sequencer, the PDU is the `WalRecord` envelope around an order, a cancel
or an execution report.

`Wal::append` writes the header on its own stack and gives it and the caller's bytes to
`WalWriter::append` as two pieces, which are copied one after the other straight into the mapped
segment, with the checksum computed over both. A record is therefore copied once, and nothing is
allocated from the heap, whatever its size (principle F5).

### `wall_time_ns` is data, never an ordering key

The timestamp in that payload header records *when* the writer stamped the record. It says
nothing about **order** — that is `seq_no`'s job, and only `seq_no`'s.

The distinction matters because `wall_time_ns` comes from `WallClock`, which in production is
`std::chrono::system_clock`. That clock is not monotonic: NTP can step it backwards, so two
records can carry timestamps that disagree with the order in which they were appended.
Sorting or comparing records by `wall_time_ns` is therefore always wrong, however sensible it
looks in a debugger. Downstream code treats the stamp as an opaque value to carry (FIX
`TransactTime`, a subscriber page's publish time) and never as something to order by.

The related rule for consumers of the stamp is in [replay.md](replay.md): any
`now() - recorded_timestamp` is meaningless under replay, because the recorded side may be
hours stale.

---

## See also

- [WAL and High Availability](../availability/wal_and_ha.md) — the sequencer's use of the WAL: two-tier
  commit, replication, snapshots, leader election, and failover.
- [Pub/Sub](../pubsub/pubsub.md) — the matching engine publisher's use of the WAL as a fan-out backlog.
- [Sequencer](../venue/sequencer_app.md) — the sequencer application.
- [Serialisation DSL](../framework/serialisation_dsl.md) — the encoding used for record payloads.

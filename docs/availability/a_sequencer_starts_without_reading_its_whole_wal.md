# A sequencer starts without reading its whole WAL {#a_sequencer_starts_without_reading_its_whole_wal}

**Status: proposed, for Andrew's review.** The design for [BUG-0121](../bug_list.md#bug_0121). Nothing in it is built.
The questions for Andrew are in section 7.

## 1. The problem

A sequencer whose process dies is restarted by its supervisor. If the restarted process takes part again within its
peer's lease, 3 seconds, the leader does not change, and a death costs only a short pause. Today it cannot do that on a
long day, because it reads every record of its WAL before it takes part.

Reading takes about half a microsecond a record: a WAL of 4.3 million records took about 2 seconds
([BUG-0121](../bug_list.md#bug_0121)). A trading day of 50 million records would take about 23 seconds, worked out from
that measurement, not measured. So within the first hour or so of a real day, any restart of the leader hands the lead to
its peer.

## 2. What the sequencer reads every record for

`ReplicatedWal::open` reads the WAL from its first record, and for each one:

1. **The table of epochs** (`LogEpochTable`): the record at which each run of records from one leadership begins. A
   rejoining follower and its leader use it to find the last record their logs agree on
   ([follower_log_repair.md](follower_log_repair.md)).
2. **The check for a gap:** each record's number must be one more than the last. A gap is repaired by discarding from it
   onwards and being sent the records again, or, with high availability off, refused.
3. **The facts of the venue** (`VenueStateFromTheWal`): the trading day and the phase, the day's schedule, whether trading
   is halted, the voided commands, and the highest command a report answers.

The record of command identifiers, `LoggedCommandIdentifiers`, also needs every command of the day, but it is already
built on a thread of its own, from the segments, while the sequencer starts work, and does not hold startup back.

## 3. The design in one paragraph

From time to time the sequencer writes a small file, the **state at a record**, holding everything in section 2 as it
stood after one record, and the position of the record after it in the WAL. At startup, a sequencer with a valid state
file loads it, reads only the records after it, and carries on from there; one without a valid file reads the whole WAL,
as today. A restart then costs the time to read the records written since the last file, which is bounded by how often
the file is written, not by the length of the day.

## 4. The state at a record

**What it holds.**

- The number of the last record it covers, and the position of the next record in the WAL, as `Wal::take_snapshot`
  records them in `snapshot.bin`.
- The trading day it belongs to.
- The table of epochs up to that record: a handful of entries, one for each change of leader.
- The venue's facts: the latest phase and whether trading is halted, the latest schedule, the voided commands, and the
  highest command a report answers. The voided commands are few, a handful in a day; the schedule is a few phases.
- A checksum over all of it.

**When it is written.** Every so often by records, for example every million records, which at half a microsecond a
record bounds the reading at startup to about half a second. Written by the leader and the follower alike, each from
its own WAL, so that either can restart quickly.

**How it is written.** Atomically, by writing a temporary file and renaming it over the last one, as `snapshot.bin` is.
Writing it is not done on the thread that sequences orders, where a file system call is not allowed (principle F4): the
sequencer's thread copies the facts, which are small, and a background thread writes the file, as statements are
recorded in the background ([recording_statements_in_the_background.md](recording_statements_in_the_background.md)).
The copy is taken between two records, so it is the state after exactly one record.

**When it is no longer valid.** A follower that repairs its log discards records from a point onwards
([follower_log_repair.md](follower_log_repair.md)). If that point is at or before the last record the file covers, the
file is deleted at once, before the discarding, so that a restart never starts from state that no longer matches the
log. A file for another trading day, one whose checksum is wrong, or one whose position is past the end of the WAL is
ignored, and the whole WAL is read.

## 5. Startup

1. Load the state file. If it is missing or not valid (section 4), read the whole WAL, as today.
2. Otherwise set the table of epochs and the venue's facts from the file, and open the WAL from the file's position
   (`WalOpenMode::UseSnapshot`).
3. Read the records after it, continuing the table of epochs, the check for a gap and the venue's facts from where the
   file left them. The first record read must be the one after the last the file covers; if it is not, there is a gap,
   handled as one is today.

The records before the file's point were checked for a gap when they were read or written, and nothing changes them
afterwards except the discarding in section 4, which deletes the file. So checking only the records after it finds every
gap there can be.

## 6. Tests

- A unit test that writes a state file and reads it back, and one for each way a file is not valid: another day, a wrong
  checksum, a position past the end.
- A test that a log repair discarding at or before the file's point deletes the file first.
- Scenario 27, the restart of the leading sequencer within its peer's lease, run on a WAL of many millions of records,
  where it fails today: the restarted sequencer must take part again within the lease, and keep the lead.
- Every HA scenario, in both orders of starting, since every scenario restarts or starts sequencers.

## 7. Questions for Andrew

1. Is the state file written every million records, bounding startup's reading to about half a second? A smaller
   interval costs more files written; a larger one, more time at startup.
2. Is it a file of its own beside `snapshot.bin`, as proposed, rather than a larger `snapshot.bin`, which the matching
   engine publisher also uses?
3. The matching engine has the same problem, reading its WAL from the start at a restart (the section "The matching
   engine has the same problem" of [BUG-0121](../bug_list.md#bug_0121)). Is it designed with this, or after it?

# Sending each member its missed reports only as fast as it reads them {#pacing_each_members_reports}

**Status: a design agreed by Andrew on 28 December 2026. Steps 1 and 2 of section 10 are built; steps 3 to 5 are not.** It answers
[BUG-0379](../bug_list.md#bug_0379), and also [BUG-0393](../bug_list.md#bug_0393) and
[BUG-0394](../bug_list.md#bug_0394). Sections 4 and 5 are in the code. Sections 6, 7 and 8 are not.

A member that logs on again is sent the execution reports it missed. A member that asks for a resend is sent earlier
messages again. This document says how the venue sends each member those messages only as fast as that member reads
them, without one member delaying another, without holding a growing amount of memory, and without losing a report.

Read [A member's reports read off the thread that sequences orders](member_reports_read_off_the_order_thread.md) first:
it describes the WAL reading thread, which does this work.

## 1. What Andrew has decided

On 28 December 2026:

1. **Each member is paced on its own.** A slow member never delays another member's missed reports or resends.
2. **A member that stops reading is disconnected**, after its connection has taken nothing for a set number of
   seconds, which is a required setting. It can log on again and is sent the rest.
3. **A member that is slow but still reading carries on**, however long it takes.

## 2. What happens now

The WAL reading thread, in the leading sequencer, reads a member's missed reports from the WAL and sends them as fast as
the member's connection takes them, as sections 4 and 5 describe. Three things still go wrong.

- **A member that falls behind while trading is disconnected.** Its reports arrive live, and when 65,536 messages are
  waiting for one connection, the framework closes it (BUG-0379).
- **New reports can be dropped.** While a member is sent its missed reports, the sequencer holds the member's new
  reports, so that a newer report never arrives before an older one. It holds them in a room of 32,768 reports, shared
  by every member. When the room is full, the oldest report in it is dropped, whoever it belongs to, and the member is
  not told (BUG-0394). A slow member that carries on for minutes would make this likely.
- **A change of leader loses the rest.** A gateway asks for missed reports only when a session opens. If the leading
  sequencer dies part way through sending them, the member is still connected, so nothing asks the new leader for the
  remainder (BUG-0393).

The last two mean that pacing alone is not enough. It makes a slow member's answer last longer, which makes both of them
more likely.

## 3. The idea

**At any moment a member is sent its reports in one of two ways: live, or from the WAL.**

- **Live** is the ordinary path, and it does not change. The sequencer sends each report to the member's gateway as
  soon as it may.
- **From the WAL** is for a member that is behind, for whatever reason. The reading thread reads the member's reports
  from the WAL and sends them a batch at a time, and sends the next batch only when the member's connection has taken
  the one before. The sequencer sends that member nothing live meanwhile, and holds nothing for it. It does not need to,
  because every report is already in the WAL before it is sent to anyone.

A member goes back to live when it has caught up. A member that never catches up stays on the WAL all day, and costs
the venue one connection and a place in the WAL.

## 4. How a member is paced

1. The reading thread sends a batch of at most 256 reports, then a small message, `MemberBatchEnd`, naming the request and
   the epoch the sequencer leads in, so that an answer meant for an earlier leader is not taken for one to this one.
2. The gateway passes the reports to the member's connection. On `MemberBatchEnd` it asks the framework to tell it when
   everything waiting for that connection has been written (`request_writable_notification`, which exists already).
3. When it is told, it sends `MemberBatchTaken` to the sequencer, whose thread passes it to the reading thread as a
   command.
4. The reading thread sends the next batch.

The last batch of an answer has no `MemberBatchEnd`, because nothing waits for it. When the member disconnects, or logs on
afresh, or the connection its reports are sent on is lost, the sequencer stops what was being sent, so that the member's
next request does not wait behind one that nobody will confirm.

So at most one batch waits in the gateway for a member being sent its reports from the WAL. A member that reads quickly
is not slowed much: each batch costs one exchange of messages between the gateway and the sequencer, so 100,000 reports
take about 390 exchanges. How long that takes is to be measured. For the thread that sequences orders, it is one small
message for every 256 reports.

**"Taken" means taken by the operating system on the gateway's machine.** Its buffer for a connection can hold several
megabytes, which is thousands of reports, that the member has not yet read. If the connection breaks, those reports are
lost on the way, as they are now. A FIX member sees the gap in its sequence numbers and asks for them again. A binary member is
covered once it names the last report it received
([BUG-0046](a_binary_member_names_the_last_report_it_received.md)).

## 5. Several members at once

The reading thread keeps one place in the WAL for each request, and works on every member's request in turn. After a
batch, or after reading 4,096 records, it turns to the next. It still answers only one request at a time **for the same
member**, because the gateway numbers a member's messages in the order they arrive, and two mixed answers would be
numbered wrongly.

**It does not gather an answer in memory before sending it.** The reports of a member that missed 100,000 would take tens
of megabytes, and working on hundreds of members at once would multiply that. Instead:

- **For missed reports**, it finds the segment that holds the first record wanted, and reads forwards from there,
  sending as it goes.
- **For a FIX resend**, which asks for a number of reports counted back from the newest, it first reads backwards and
  only counts the member's reports, until it knows where the first one wanted is. Then it reads forwards and sends.
  This reads the records twice. The second reading will usually come from the operating system's memory rather than the disk.

The memory for each request is then one place in the WAL and one batch, however long the answer is. The cost that
remains is reading: each request reads past every other member's records in its range, as it does today. Reducing that
belongs to the recovery service ([BUG-0113](../bug_list.md#bug_0113)).

## 6. Going back to live without losing or reordering a report

While a member is sent its reports from the WAL, the sequencer keeps one number for it: the WAL record number of the
newest report it would otherwise have sent live. It keeps this instead of holding the reports.

1. When the reading thread has sent every report up to the end of its range, it tells the sequencer's thread.
2. If a newer report has been passed over since, the sequencer asks for another round, from there to the newest.
3. A member trading quickly would always have a newer report, so the rounds would never end. When the reports remaining
   are few, at most 1,024, the sequencer therefore starts to hold the member's new reports in the room, and asks for one last round.
4. When the last round has been taken, the reading thread sends `MemberReportsComplete`. The sequencer then sends the reports it
   held, and the member is live.
5. If more than 1,024 reports are held for the member before that, or the room is full, the member is simply not ready.
   What was held for it is discarded, and it goes back to step 2. **Nothing is lost, because every one of those reports is in the WAL.**

The room can no longer drop a report belonging to a member that is catching up. Only reports held for a
different reason, because a gateway has not yet announced its sessions, still follow the old rule
([Reports held until sessions are announced](reports_held_until_sessions_are_announced.md)).

A report is passed over only at the moment it could have been sent, which is after the follower sequencer holds its
record. So a member never receives from the WAL a report it could not yet have been sent live.

## 7. A member that falls behind while live

A member can also become slow while trading, or be sent many reports at once, such as the cancels of all its orders.
Nothing in section 4 helps it, because its reports arrive live, and today it would be disconnected at 65,536 messages.
Decision 3 says that it should carry on, so it moves to the WAL as well.

1. The gateway counts the reports it has sent to each member since it last knew that all of them had been taken. It asks
   the framework only once in every 1,024 reports, so that the ordinary path does no extra work for almost every report.
2. When the count passes a required setting, `member_reports_waiting_maximum`, proposed as 32,768, the gateway sends
   the leading sequencer `MemberFellBehind`, with the record number of the last report it passed to the member.
3. From then on the gateway ignores live reports for that member. They are in the WAL, after the number it named.
4. The sequencer sends the member its reports from the WAL, starting after that number.

The same rule covers the live reports a FIX gateway holds in its own memory during a resend, which have no limit today.
When they pass the setting, the gateway discards them, and asks for them from the WAL once the resend is done.

**A change of leader.** The gateway remembers which of its members are being sent reports from the WAL. When a new
leader announces itself, the gateway asks it to carry on for each of them, after the last report passed to the member.
Batches still arriving from the old leader name a request the gateway no longer recognises, and are ignored. FIX resends are already asked for again
in this way.

**A member that disconnects.** The sequencer tells the reading thread to stop that request. What the member was not sent is
sent when it logs on again, as now.

## 8. A member that stops reading

A connection that has data waiting, and has taken nothing for `member_not_reading_disconnect_seconds`, is closed, with
a line in the Quill log and a test event. This is a required setting of each gateway.

**"Taken nothing" is measured from the operating system's count of the bytes the member's machine has not yet
acknowledged** (`SIOCOUTQ`), looked at on the reactor's regular check, and only for connections with data waiting. It
cannot be judged by whether the gateway managed to write. Linux reports a connection as writable again only when about a
third of its send buffer is free, which can be more than a megabyte, so a slow member could look as if it had stopped.

The framework's limit of 65,536 waiting messages stays as a last protection for every connection, including those between the
venue's own components. A member's queue is kept well below it by sections 4 and 7, and no longer reaches it by being slow.

## 9. Decisions

Andrew decided each of these on 28 December 2026.

1. **A member that falls behind while trading moves to the WAL**, as section 7 describes, so that a slow member is treated in
   one way whether it is returning or trading. Going on disconnecting it at 65,536 waiting messages would have been
   less work, and would have treated the same slow member in two different ways.
2. **A member whose connection takes nothing for 30 seconds is disconnected**, in the shipped files. It is a setting, so
   each installation can choose its own. A shorter time would disconnect a member whose network has a brief fault.
3. **BUG-0393 and BUG-0394 are fixed as part of this work**, in step 3 below, because fixing them on their own
   first would mean building something that is then replaced.

## 10. The order of building, and the tests

Each step leaves the venue working, and passes the developer loop on its own.

| Step | What is built | How it is shown to work |
|---|---|---|
| 1 | The reading thread reads forwards instead of gathering, and works on several members' requests at once | Unit tests: two requests for different members both progress; two for the same member are never mixed; a resend gives the same records as before. Scenarios 22, 23, 40, 131, 132 and 134 still pass |
| 2 | `MemberBatchEnd` and `MemberBatchTaken`, in both gateways | A new scenario: one member logs on again and reads slowly, and a second logs on again meanwhile. The second is sent all its missed reports without waiting for the first, and the first is sent every one of its own |
| 3 | Live and from the WAL (section 6), and asking a new leader to carry on | A new scenario: the leader is killed while a slow member is part way through, and the member is sent every report once, in order. Another: more than 32,768 new reports are produced for members that are catching up, and none is lost |
| 4 | A live member that falls behind (section 7) | A new scenario: a member stays connected, reads slowly while more than 65,536 reports are produced for it, and is sent every one without being disconnected |
| 5 | The test for a member that has stopped reading (section 8) | A framework test with a peer that reads a little at a time and is kept, and one that reads nothing and is closed. A new scenario for a member that stops, is disconnected, logs on again and is sent the rest |

Every new scenario is made to fail on purpose before it is trusted. The time an order takes is measured before and after
steps 3 and 4, three runs each, because those two touch the ordinary path.

## See also

- [A member's reports read off the thread that sequences orders](member_reports_read_off_the_order_thread.md)
- [Following the WAL](following_the_wal.md) — how a component is caught up from the WAL and then handed over, which
  section 6 follows
- [Pacing the matching engine's reports](pacing_the_engines_reports.md) — the same idea between the engine and the sequencer

---

Back to [High availability](../availability/README.md).

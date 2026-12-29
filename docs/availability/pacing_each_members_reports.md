# Sending each member its missed reports only as fast as it reads them {#pacing_each_members_reports}

**Status: agreed by Andrew on 28 December 2026, and built.** It answers
[BUG-0379](../bug_list.md#bug_0379), and also [BUG-0393](../bug_list.md#bug_0393) and
[BUG-0394](../bug_list.md#bug_0394).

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
the member's connection takes them, as sections 4 and 5 describe, and goes back to live as section 6 describes. A member
that falls behind while trading is moved to the WAL in the same way, as section 7 describes. A member that has stopped reading altogether is disconnected, as
section 8 describes.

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
lost on the way, as they are now. A FIX member sees the gap in its sequence numbers and asks for them again. A binary member
names the last report it received when it logs on again, and is sent the rest
([A binary member names the last report it received](a_binary_member_names_the_last_report_it_received.md)).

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

While a member is sent its reports from the WAL, the sequencer passes over each new report for it: it keeps the WAL record
number of the newest, and how many there have been, instead of holding the reports. `MembersSentFromTheWal` holds these figures and
decides what is done with each report.

**A returning member starts on the WAL.** From the moment the leading sequencer records that a member is connected, it sends
the member nothing live. The member's gateway asks for its missed reports once the logon is settled, as both gateways do at
every logon. So no report is sent both ways, and no newer report reaches the member before an older one.

1. The sequencer tells the gateway that the reports are starting (`MemberReportsStart`), and has the reading thread send the
   first round: every report after the last the member was delivered, up to the last record the follower sequencer holds.
2. When the round has been sent, and a newer report has been passed over, the sequencer asks for another round, from there to the
   newest. No round goes past the last record the follower holds. If the follower does not yet hold the next report, the round waits
   until it does.
3. A member trading quickly would always have a newer report, so the rounds would never end. When at most 1,024 reports were passed
   over during a round, the next round is therefore the last, and the reports produced during it are held in the room for
   held reports.
4. When the last round has been sent, the sequencer tells the gateway that the member has caught up (`MemberReportsComplete`), and
   sends the reports it held. The member is live.
5. If more than 1,024 reports are held for the member before that, or the room is full, the member is simply not ready.
   What was held for it is discarded, and another round follows. **Nothing is lost, because every one of those reports is in the WAL.**

The room never drops a report belonging to a member that is catching up. Only reports held for a different reason, because a
gateway has not yet announced its sessions, follow the rule that the oldest is dropped
([Reports held until sessions are announced](reports_held_until_sessions_are_announced.md)).

**The gateway passes on only what belongs to the present answer.** It gives each request a number, and passes on no report for the
member until `MemberReportsStart` repeats that number. The reading thread
sends `MemberReportsStart`, just before the first report of the answer, so nothing it sent of an earlier answer can arrive after it
([BUG-0396](../bug_list.md#bug_0396)). From then until `MemberReportsComplete` it passes on only the reports that
arrive on the same connection. A report it does not pass on is in the WAL, and reaches the member from there
(`MemberReportSource`).

**The commands of a member that goes on trading are answered at once, as far as its gateway is concerned.** A gateway stops
reading every member while 16,384 of its commands are unanswered
([A gateway limits its unanswered commands](a_gateway_limits_its_unanswered_commands.md)), and the answers to a member that is
behind reach the gateway only as fast as that member reads. So when the sequencer passes over or holds a report that answers a
command, it sends the gateway `CommandAnswered`, naming the command. One slow member then never stops the others.

## 7. A member that falls behind while live

A member can also become slow while trading, or be sent many reports at once, such as the cancels of all its orders.
Nothing in section 4 helps it, because its reports arrive live, and at 65,536 waiting messages the framework would close its
connection. Decision 3 says that it should carry on, so it moves to the WAL as well.

1. The gateway counts the reports it has sent to each member, and their bytes, since it last knew that the member's connection
   had taken all of them (`ReportsNotYetTaken`). It asks the framework to tell it when they have been taken only once in every
   1,024 reports, so that the ordinary path does no extra work for almost every report.
2. The member has fallen behind when more reports than the required setting `[members] reports_waiting_maximum`, 32,768 in the
   shipped files, may be waiting for it, or more bytes than half of what the framework allows one connection. The setting may be
   at most half of the framework's limit on waiting messages, which leaves room for the other messages the member is sent.
3. From then on the gateway passes on no live report for that member. They are all in the WAL. It says so in its Quill log and
   with the test event `ClientFellBehind`.
4. When the member's connection has taken everything that was waiting, the gateway asks the leading sequencer for the member's
   reports, naming the last one it passed on. This is the request a gateway makes when a member logs on
   (`UndeliveredReportsRequest`), so the sequencer does nothing new: it sends the reports from the WAL, as sections 4 to 6
   describe, until the member has caught up and is live again.

**The gateway waits until the connection has taken everything** because the reports are then added to an empty queue. If it asked at
once, a member that reads a little and stops, over and over, could be sent more each time than it had taken, and its queue could
still reach the framework's limit.

**During a resend**, a FIX gateway holds a member's live reports in its own memory until the resend is done. The same two limits
apply to them. When they are passed, the gateway discards the reports it holds, and asks for them from the WAL once the resend is
done. It keeps the refusals it made itself, which are not in the WAL, and sends those.

**A change of leader.** The gateway remembers which of its members are being sent reports from the WAL. When a new
leader announces itself, the gateway asks it to carry on for each of them, after the last report passed to the member. It
asks again in the same way when a connection to a sequencer is made again, because a request, or word that a batch was taken, may have
been lost with the earlier one. What is still arriving for an earlier request is ignored. FIX resends are asked for again
in this way too.

A new leader cannot tell which of the newest reports the old leader had passed on, so it writes those into the WAL again and
sends them marked as possible repeats (R-0122). A member that is behind is sent both copies, the second marked, as a live
member is.

**A member that disconnects.** The sequencer tells the reading thread to stop that request. What the member was not sent is
sent when it logs on again, as now.

## 8. A member that stops reading

A member's connection that has data waiting, and has taken nothing for `[members] taking_nothing_disconnect_seconds`, is closed. This
is a required setting of each order gateway, 30 in the shipped files. A Warning in the gateway's Quill log says why, and so does the
reason in the test event `ConnectionChanged`. The member can log on again and is sent the rest.

The framework does it, for any listener whose application sets `ReactorConfiguration::peer_taking_nothing_maximum`. It leaves alone
the listeners that are exempt from the idle timeout, whose peers are the venue's own components. The drop copy gateway does not set it:
it holds only about a page of reports for a slow client.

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
3. **A returning member is sent nothing live from the moment it is recorded as connected** until it has caught up from the
   WAL, as section 6 describes. Starting only when its gateway asks for its missed reports would leave a moment in which a new
   report could be sent live ahead of older ones, or be sent both live and from the WAL.
4. **BUG-0393 and BUG-0394 are fixed as part of this work**, in step 3 below, because fixing them on their own
   first would mean building something that is then replaced.

## 10. The order of building, and the tests

Each step leaves the venue working, and passes the developer loop on its own.

| Step | What is built | How it is shown to work |
|---|---|---|
| 1 | The reading thread reads forwards instead of gathering, and works on several members' requests at once | Unit tests: two requests for different members both progress; two for the same member are never mixed; a resend gives the same records as before. Scenarios 22, 23, 40, 131, 132 and 134 still pass |
| 2 | `MemberBatchEnd` and `MemberBatchTaken`, in both gateways | A new scenario: one member logs on again and reads slowly, and a second logs on again meanwhile. The second is sent all its missed reports without waiting for the first, and the first is sent every one of its own |
| 3 | Live and from the WAL (section 6), and asking a new leader to carry on | Scenario 170: the leader is killed while a member is part way through, and the member is sent every report in order, and a second time only if marked as a possible repeat. Scenario 171: 40,000 reports are produced for a member during its last round, more than there is room to hold, and none is lost. Scenario 169: a member that reads nothing places 40,000 orders, and another member of the same gateway goes on trading. Each was seen to fail with a fault put in the code on purpose |
| 4 | A live member that falls behind (section 7) | In each scenario a member stays connected and reads nothing while it places 100,000 orders, and is sent every report without being disconnected. Scenario 172: a FIX member. Scenario 173: a binary member. Scenario 174: a FIX member that has asked for 40,000 messages again. Scenario 175: the leading sequencer is killed after the member fell behind, and before it reads. Each was seen to fail with a fault put in the code on purpose |
| 5 | The test for a member that has stopped reading (section 8) | Framework tests: a peer that takes a little at a time is kept, and is closed once it takes nothing; one for which nothing waits is kept, and so is one of the venue's own components. Scenario 176: a FIX member stops reading while it places 100,000 orders, is disconnected, logs on again and is sent every report once. Each was seen to fail with a fault put in the code on purpose |

Every new scenario is made to fail on purpose before it is trusted.

**The ordinary path is no slower.** Steps 3, 4 and 5 touch the path of an ordinary order, so three versions of the venue were
timed on 28 December 2026: before step 3, before step 4, and with all five steps. Each was run six times, in a varied order, each
time on a fresh venue, with 10,000 orders from one member at 1,000 a second through each gateway. The figures are the median of
the six runs' average round trips, as the gateway measures them, with the lowest and highest run in brackets:

| Gateway | Before step 3 | Before step 4 | All five steps |
|---|---|---|---|
| Binary | 109.5 µs (108.4 to 110.2) | 109.6 µs (108.3 to 112.8) | 109.8 µs (107.7 to 112.3) |
| FIX | 108.8 µs (108.4 to 109.9) | 108.8 µs (107.5 to 112.9) | 109.0 µs (108.4 to 109.9) |

The largest difference between versions, 0.3 µs, is smaller than the difference between two runs of the same version. The 99th
percentiles, about 141 µs and 130 µs, do not differ either. A cost of less than about half a microsecond would not show in these runs.

## See also

- [A member's reports read off the thread that sequences orders](member_reports_read_off_the_order_thread.md)
- [Following the WAL](following_the_wal.md) — how a component is caught up from the WAL and then handed over, which
  section 6 follows
- [Pacing the matching engine's reports](pacing_the_engines_reports.md) — the same idea between the engine and the sequencer

---

Back to [High availability](../availability/README.md).

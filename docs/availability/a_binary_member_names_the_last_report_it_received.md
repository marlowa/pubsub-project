# A binary member names the last report it received {#ha_binary_member_names_the_last_report}

**Status: a design, not yet built.** It answers [BUG-0046](../bug_list.md#bug_0046). Nothing described
here as what the venue does is in the code yet, except where a section says it is already so.

When a binary member logs on, it tells the venue the number of the last execution report it received,
and the venue sends it every report for its session that came after that one. This document says why
the member must say this itself, what it sends, and what the venue does with it.

Read [Session binding](session_binding.md) first if `SessionUnbound`, `SessionSequenceUpdate` and
`UndeliveredReportsRequest` are not already familiar, and
[Sending each member its missed reports only as fast as it reads them](pacing_each_members_reports.md) for how the
reports are sent once the venue knows where to start.

## What is not recovered without it

When a binary member logs on again, the venue sends it the reports for its session that it has not
been delivered ([BUG-0391](../bug_list.md#bug_0391)). The venue decides where to start from a figure
its gateway reports: the WAL record number of the last report the gateway sent the member. The gateway
reports that figure when the session ends, and every two seconds while it is open.

That figure is the gateway's view, not the member's, and it is wrong in two cases.

**The connection breaks while reports are on their way.** The gateway counts a report as delivered
when it hands the report to its connection for sending. The report may then sit in the gateway's
queue of bytes waiting to be written, in the kernel's buffers at either end, or on the network. If
the connection breaks then, for any reason, the report never reaches the member, but the gateway has
already counted it. When the member logs on again, the venue starts after the last report it believes
was delivered, so the reports that were lost on the way are never sent. **This is a loss of reports,
and it can happen whenever a connection breaks, not only when a gateway dies.** The more reports are
flowing at the time, the more are lost.

**The gateway dies.** A gateway that dies cannot report the session ending, so the venue has only
the figure from the last two-second update. Every report sent in the last two seconds before the
death is sent again when the member logs on, marked as a possible repeat. Nothing is lost, but the
member is sent reports it already has, and a binary member is not yet shown that mark
([BUG-0392](../bug_list.md#bug_0392)).

Both cases have one cause: only the member knows what it received. A figure the venue keeps can only
say what the venue sent.

## What the member already receives

**Each execution report a binary member is sent already carries its WAL record number.** It is in the
`seq_no` field of the framework's PDU header, which the binary gateway fills with the report's record
number when it passes the report on. This is already so: `binary_client` prints it as `seq=`. The
numbers rise but are not consecutive for any one member, because the WAL holds every member's reports
and commands in one sequence. A member that keeps the highest number it has received therefore knows
exactly where it has got to, and nothing in the ordinary path needs to change for it to know.

A report the gateway makes itself is not in the WAL, and carries zero in that field. That happens when
the gateway refuses an order before it reaches the venue. A member ignores zero when keeping its
highest number.

## What changes on the wire

The binary `Logon` gains two fields, both required:

| Field | What the member puts in it |
|---|---|
| `last_report_received` | the highest non-zero `seq_no` of any execution report or order cancel rejection it has received, or zero if it has received none |
| `last_report_trading_day` | the trading day, as `YYYYMMDD`, on which it received that report, or zero if none |

The trading day is needed because WAL record numbers start again each day: every trading day starts
with a new WAL. A number from yesterday could be lower than today's last record, and if the venue took
it as today's it would skip every report for the member up to that number. The member learns the
trading day from the `TradingSessionStatus` it is sent when it logs on, whose `trading_day` field it
already carries.

Both fields are required, so a member cannot leave them out by accident. A member that has kept
nothing, such as one that has just been restarted and lost its state, sends zero for both, and is sent
every report for its session since the start of the day.

## What the venue does with it

1. **The gateway checks the day.** If `last_report_trading_day` is not the trading day the gateway was
   started for, the member's number belongs to another day, and the gateway takes it as zero. A negative
   number is taken as zero too.
2. **The gateway passes the number on.** `UndeliveredReportsRequest` already has a field for the WAL
   record to carry on after, `last_report_passed_on`. The gateway puts the member's number in it at a
   logon, and always sets it, so that zero means every report since the start of the day. The gateway
   also takes the number as its own record of how far the member has got. When it has to ask again on
   the same connection, because the member fell behind or the leading sequencer changed, it names the
   last report it has sent since, as it does now. The FIX gateway goes on leaving the field out at a
   logon, because a FIX member recovers by its own sequence numbers and a `ResendRequest`
   ([Resend provenance](resend_provenance.md)).
3. **The leading sequencer starts after the member's number, not its own figure.** This is already what
   it does when the field is present. The reports are not marked as possible repeats, because the
   member has said it does not have them.
4. **A number the venue cannot have sent is not trusted.** If a request from a binary gateway names a
   number higher than the last record in the leading sequencer's WAL, the member is mistaken about what
   it holds. The sequencer then sends every report for the session since the start of the day, marked as
   possible repeats, and logs a Warning naming the member and both numbers. Sending too much is the
   safe direction: the member can recognise a report it already has, but cannot recover one it is
   never sent.

A binary member cannot see the mark until [BUG-0392](../bug_list.md#bug_0392) is done. Until then it
recognises a repeat by the report's `ExecID`, which is the same each time the report is sent.

The rest is as it is now. The member is sent nothing live until it has caught up; it is sent its
reports only as fast as it reads them; and the WAL reading thread does the reading, away from the
order path.

## Why the gateway's figure is no longer needed for a binary member

With the member's own number in every logon, the figure the binary gateway reports is never used for
a binary session: the sequencer always has the better number. The binary gateway therefore stops
sending `last_report_delivered`, both in `SessionUnbound` and in its two-second
`SessionSequenceUpdate`; since that update tells the sequencers nothing else about a binary session, the
binary gateway stops sending it altogether. The FIX gateway goes on sending it, because a FIX member names no number at
logon.

## Why this cannot have the numbering problem that FIX has

A FIX resend must know which outbound sequence number carried which report, because FIX numbers every
message, including heartbeats and other session messages, and a member asking for a range of numbers
must be given on each number what that number carried. The binary protocol puts no numbering of its
own over the reports. The number a binary member names is the venue's own number for the report, the
one it was sent with, so the venue needs no record of what the gateway did with each number. This
is the property [Resend provenance](resend_provenance.md) requires of a binary mechanism.

## What it costs

The ordinary path does not change: the gateway already fills the header field, and the member only
keeps a maximum. The cost is in the logon, where the WAL reading thread reads the WAL from the member's
number onwards. For a member that sends zero, that is the whole day's WAL, read on the WAL reading
thread and not on the order path. How long that takes on a full day's WAL is to be measured when it is
built.

## What the venue's own clients do

Every program that logs on to the binary gateway has to keep its number, or it is sent the whole day's
reports each time it logs on:

- **`binary_client` and `binary_load_client`** keep the trading day and the highest number they have
  received for each comp id in a small file, named by an option. They read it before logging on and
  write it before they leave. Without the option they send zero for both fields.
- **The Java test client** keeps both in memory, for each comp id, for as long as it runs. Its display of
  orders is lost when it stops, so being sent the day's reports after a restart is what it wants.

## Tests

| What | What it requires |
|---|---|
| Unit tests of the check on the member's number | a number from another day, or a negative one, is taken as zero; a number no higher than the last record is used as it is, and the answer is not marked; a higher one starts from the beginning of the day and is marked |
| A scenario that kills the binary gateway while reports are flowing | the member keeps sending orders, the gateway instance holding it is killed, and the member logs on at the other instance with its number. It must receive every report for its session exactly once: none missing and none twice, checked by the WAL record numbers |
| A scenario in which reports are lost on the way | the member stops reading while the venue sends it many reports, so that they queue in the gateway, and the gateway is then killed. The gateway has counted the queued reports as delivered. The member logs on again with its true number and must be sent them |
| A scenario with a number from another day, and one the venue cannot have sent | the member logs on with each, and must be sent every report for its session today both times |

## Decisions

Both were decided by Andrew on 28 December 2026.

1. **A number the venue cannot have sent** is answered by sending every report for the session since
   the start of the day, marked as possible repeats, with a warning in the Quill log, as described
   above. The logon is not refused, because a refused member would get nothing until its operator
   acted.
2. **The binary gateway stops reporting `last_report_delivered`**, in `SessionUnbound` and in
   `SessionSequenceUpdate`, because the sequencer never uses it for a binary session once the member
   names its own number.

## See also

- [Session binding](session_binding.md) — how a session outlives its connection
- [Resend provenance](resend_provenance.md) — how a FIX member is sent its reports again
- [Reports held until sessions are announced](reports_held_until_sessions_are_announced.md) — what
  happens to a report for a session the venue cannot place yet

---

Back to [High availability](../availability/README.md).

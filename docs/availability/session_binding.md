# Session binding: how a session outlives its connection {#ha_session_binding}

A member's session is not its TCP connection. The connection dies often — a network blip, a
gateway restart, a gateway being killed — and the session is supposed to carry on across that,
with its sequence numbering intact and its resting orders untouched. This document describes the
protocol the gateways and the sequencer use to make that true, and what each message in it is for.
Both gateways bind their sessions this way; the sequence numbering and the resend are the FIX
gateway's alone, because the binary protocol has neither.

It is the layer underneath [Resend provenance](resend_provenance.md) and the implementation half
of [Gateway High Availability](gateway_ha.md). Read this first if either of those does not make
sense.

## What a session is

**A session is a comp id and a protocol.** Not a socket, not a process, not a gateway instance.
`fix_common::SessionIdentity` is that pair, and it is what the venue files everything under:
a member's resting orders in the matching engine's book, its destination in the sequencer, and its
sequence numbering.

The triple `(protocol, instance, connection id)` is not a session: it names *a socket on a
process*. It dies when the socket does, is renumbered on reconnect, and is a different number at
another gateway instance, so orders filed under it could not be cancelled by the returning member.
The triple is how a report is **delivered**, to wherever the session is bound now; it is not what a
session **is**.

## Why the sequencer holds the session's state

Because it is the only component that every instance of every gateway talks to.

A gateway knows where a session's numbering has reached while it holds the session, and knows
nothing about it before or after. When a member reconnects — to the same instance or, after a
failure, to a different one — the gateway taking it on has no idea what number to use. Somebody has
to remember across that change, and the sequencer is the only candidate that is still running.

So the gateways **report** and the sequencer **remembers**. That direction matters and is not
arbitrary: the sequencer cannot derive the numbering itself. A FIX outbound sequence number counts
*every* message the member is sent, and the heartbeats, Logons, Logouts and session-level rejects
among them never come near the sequencer.

### The same argument applies to a member's standing instructions

A member states, when it is admitted, whether its resting orders should be cancelled if its
connection ends and how long the venue should wait first. Those instructions arrive once and are
acted on later, possibly by a different gateway instance, and possibly when the member is no
longer connected to state them again.

They belong in `SessionBoundAck` alongside the sequence numbers, for the reason above and no
other: the gateway taking a session on cannot know them, and the sequencer is the only component
still running that could have been told. R-0103 in `docs/book` requires them to outlive the
component that received them. **This is not built:** `SessionBoundAck` carries the sequence numbers
and nothing else, so a restarted gateway does not know a member's instructions
([BUG-0090](../bug_list.md#bug_0090), [BUG-0091](../bug_list.md#bug_0091)).

**Carrying them in `SessionBoundAck` would close the restart case and not the gateway-death case.** A gateway that restarts learns
the instructions when the member binds again, because binding is what asks. A gateway that dies
holding live sessions is not asked anything, and nothing binds on behalf of a member that never
reconnects — so the instruction that was supposed to fire at exactly that moment still has to be
carried out by whatever owns the orders. That is R-0113, and it needs a mechanism of its own
whatever `SessionBoundAck` carries.

So building the first does not solve the second.

## The messages

Nine PDUs, defined in `libraries/pubsub_itc_fw/include/pubsub_itc_fw/venue_messages.dsl`. The binary
gateway sends only `SessionBound`, `SessionUnbound` and `SessionsAnnounced`; the others serve the FIX
gateway's numbering and resend.

| Id | Message | Direction | What it says |
|---|---|---|---|
| 120 | `SessionBound` | gateway → sequencer | this session is now mine, at this connection |
| 122 | `SessionBoundAck` | sequencer → gateway | here is what the venue remembers about it |
| 126 | `SessionSequenceUpdate` | gateway → sequencer | here is where it has got to (every 2s) |
| 121 | `SessionUnbound` | gateway → sequencer | its connection has gone; here is the final state |
| 123 | `SessionReplayRequest` | gateway → sequencer | give me this session's reports, so I can answer a resend |
| 124 | `SessionReplayRecord` | sequencer → gateway | one report from that replay |
| 125 | `SessionReplayComplete` | sequencer → gateway | that is all of them |
| 115 | `MemberBatchEnd` | sequencer → gateway | that is one batch of a member's reports from the WAL; say when its connection has taken them |
| 116 | `MemberBatchTaken` | gateway → sequencer | the member's connection has taken that batch; send the next |
| 128 | `UndeliveredReportsRequest` | gateway → sequencer | the session is established again; send me the reports produced for it while it had no connection. Sent again, naming the last report passed on, when a new sequencer leads before the member has caught up |
| 102 | `MemberReportsStart` | sequencer → gateway | the reports that follow for this member, on this connection, are read from the WAL |
| 105 | `MemberReportsComplete` | sequencer → gateway | the member has caught up, and its reports are sent live from now on |
| 106 | `CommandAnswered` | sequencer → gateway | this command of a member that is behind has been answered, though the report has yet to reach the member |
| 129 | `SessionsAnnounced` | gateway → sequencer | I have now told you of every session I hold, on this link |

### The ordinary life of a session

```
   member                gateway                        sequencer
     |                      |                               |
     |--- Logon ----------->|                               |
     |                      |--- SessionBound (120) ------->|   "CLIENT/FIX is on
     |                      |                               |    instance 1, conn 9"
     |                      |<-- SessionBoundAck (122) -----|   "next number is 4065,
     |                      |                               |    and these numbers
     |<-- Logon (34=4065) --|                               |    held reports"
     |                      |                               |
     |--- NewOrderSingle -->|                               |
     |<-- ExecReport -------|                               |
     |         ...          |--- SessionSequenceUpdate ---->|   every 2 seconds
     |                      |          (126)                |
     |                      |                               |
     |    [connection drops]|--- SessionUnbound (121) ----->|   "conn 9 is gone;
     |                      |                               |    final state is ..."
```

**The Logon reply cannot go out until `SessionBoundAck` comes back**, because it is itself a
numbered message and the gateway does not yet know what number it should carry. Between binding and
the ack the session is authenticated but not established, and nothing may be sent to the member.

### `SessionUnbound` (121), which is the one to understand

It says: *the connection carrying this session has gone.* It does **not** say the session is over.
The identity and its orders outlive the connection — that is the whole point of keying on the
identity — so the sequencer stops addressing reports at a connection that no longer exists, and
keeps everything else.

It carries these beyond the identity, each for a reason:

- **The connection id.** So a late unbind cannot tear down a newer binding. A member that
  reconnects fast enough for its new `SessionBound` to overtake the old connection's
  `SessionUnbound` — two gateways racing, which is exactly what a failover produces — would
  otherwise be unbound a moment after binding, and would sit there receiving nothing while
  appearing perfectly connected. The sequencer ignores an unbind that does not name the current
  binding.
- **`outbound_seq_num`.** Where the member's numbering had reached, so the next gateway to hold
  the session carries on from there instead of restarting it at 1. A member whose numbers reset on
  every reconnect sees a break it cannot reconcile.
- **`inbound_seq_num`.** The next number the venue expects from the member, so the next gateway
  goes on checking the member's numbering from where it was.
- **`report_seq_nums`.** Which of those numbers held an execution report, and where those reports are in the WAL. This is the subject of
  [Resend provenance](resend_provenance.md); the short version is below.
- **`last_report_delivered`.** The log sequence number of the last execution report delivered to
  the member, so the sequencer knows which reports the member has not been given (below). Only the FIX gateway
  reports it.

`SessionSequenceUpdate` carries the same fields, every two seconds, so that the sequencer still has
them, two seconds stale at most, if the gateway dies without unbinding.

### The two ways a session ends, and why they differ

**Cleanly.** The connection closes, the gateway sends `SessionUnbound`, and the sequencer's record
is exact. A returning member is resumed at precisely the right number.

**Uncleanly.** The gateway is killed. It sends no unbind at all, so the sequencer's record is
whatever the last `SessionSequenceUpdate` left — up to two seconds stale.

This is why the update on a timer exists. If the number were reported only at unbind, a killed
gateway would report **nothing**, the sequencer would treat the session as new and start the
returning member at 1, and a member whose own store had also restarted would see no gap: both sides
at 1, the member silently resynchronised, and its orders live on the book without its having been
told anything.

So after an unclean death the sequencer resumes the member's outbound numbering **deliberately
high**: the last reported number, plus the reports it forwarded since, plus a fixed allowance for
the admin traffic it cannot see (`unclean_resume_admin_allowance`). The inbound number is handed back
exactly as last reported, with no allowance. Too high and too low are not symmetrical errors. Too high leaves a **gap**, which the member
closes with a `ResendRequest` and the venue answers. Too low sends the member a number below what it
expects, which FIX requires it to treat as fatal — it drops the session, and no amount of replay
helps.

## When a link to a sequencer comes up

A sequencer keeps where each session is connected only in memory. A sequencer that restarts
therefore knows of no session, although members are still connected to the gateways, and it would
drop every report for them if it took the lead
([BUG-0182](../bug_list.md#bug_0182)). A link between a gateway and a sequencer can also come up
again without the sequencer having restarted, after a break in the network between them.

So whenever one of its links to a sequencer comes up, each gateway sends `SessionBound` down that
link for every session it holds:

- **A session established already** is announced with `still_connected` set. The sequencer records
  where the session is connected, and does nothing else. It sends no `SessionBoundAck`, because the
  session's numbering is settled and the gateway must not be handed it again. It does not read a
  binding it already holds as a sign that the previous connection died, because nothing died; so the
  number the session resumes from is not raised. Both gateways do this.
- **A FIX session still waiting for its numbering** is announced as at its logon, without
  `still_connected`, so that the sequencer answers it with `SessionBoundAck`.

After the last of them, and even when it holds no session, the gateway sends `SessionsAnnounced`,
which says it has now told the sequencer of every session it holds.

It goes down the one link that came up, not to both sequencers, so that a sequencer whose link did
not break is not sent the announcement a second time.

**Until every configured gateway instance has sent `SessionsAnnounced`, a leading sequencer holds a
report for a session it does not know of**, because the session may be connected after all, and
sends it when the session is announced. A sequencer that restarts quickly can take the lead before
every gateway's link to it is up, and without this it would drop those reports. The design, and
what happens to a held report when its session is bound by a logon instead, is
[reports_held_until_sessions_are_announced.md](reports_held_until_sessions_are_announced.md)
([BUG-0190](../bug_list.md#bug_0190)).

Once every gateway instance has announced, a report the sequencer still cannot route, because the
session is connected to no gateway that has told it so, is dropped, as below, and counted in the
metric `sequencer_reports_dropped_unbound`. The
first report dropped for a session since it was last connected is logged as a Warning naming the
session, and the rest at Debug. A member that is away has its reports dropped in the ordinary way
and is sent them when it logs on again, so the count is not always 0; a Warning for a member that is
connected means the member was never told.

## Reports produced while the session had no connection

A report produced while a session is bound nowhere cannot be delivered, and is dropped at the time.
When the session is established again, its gateway sends `UndeliveredReportsRequest`: the FIX
gateway once the session's numbering has been restored, the binary gateway once it has accepted the
logon. The leading sequencer sends each report for that session from the log after a starting point: its
own `last_report_delivered` for a FIX session, and for a binary session the last report the member says in its `Logon` that it received
([A binary member names the last report it received](a_binary_member_names_the_last_report_it_received.md)). Each is sent as an ordinary report, to wherever the session is now bound. The member is told what
became of its orders without having to ask ([BUG-0088](../bug_list.md#bug_0088) for FIX and
[BUG-0391](../bug_list.md#bug_0391) for the binary gateway, both fixed). The FIX gateway asks, rather
than the sequencer sending the reports when the session binds, because the reports travel on a
different connection from the `SessionBoundAck` that restores the numbering, and sent unasked they
could arrive first and be numbered wrongly.

Until the member has been sent all of them, it is sent nothing live
([Sending each member its missed reports only as fast as it reads them](pacing_each_members_reports.md), section 6).

The FIX gateway tells the sequencers its sessions' `last_report_delivered`: the WAL sequence number of
the last report it sent the member. It sends it when the session ends (`SessionUnbound`) and every
two seconds while the session is open (`SessionSequenceUpdate`). The
regular update matters when a gateway dies without unbinding its sessions: the reports sent after
the last update are then sent again, marked as possible repeats, when the member logs on. The binary gateway
does not report the figure, because the member's own is better. A member's number that is higher than any record in the WAL
cannot be right, and the member is then sent every report for its session since the start of the day, marked as
possible repeats. A binary member is shown the mark by being sent the report inside a `PossibleRepeat` message.

## Answering a resend

When a member notices a gap it sends a `ResendRequest`. The gateway cannot answer it from memory:
it keeps no store of the messages it has sent, deliberately, because the messages in question may
have been sent by a different gateway instance entirely.

So it asks the sequencer, whose write-ahead log already holds every execution report with the
session it belongs to stamped on it. `SessionReplayRequest` (123) names the session and how many
reports are wanted; the reports come back as `SessionReplayRecord` (124) PDUs; `SessionReplayComplete`
(125) ends it, and is sent even when nothing matched, because otherwise the gateway could not tell
"nothing to send" from "still coming". The gateway sends the request to both sequencers, and only the
leader answers; the other sends a `SessionReplayComplete` marked as declined. Why, and what the
gateway does when no sequencer leads, is in [Resend provenance](resend_provenance.md).

**The WAL holds reports and nothing else.** Every other message the member was sent — the Logon,
the heartbeats, the rejects — also took an outbound sequence number, and none of them can be
produced again. FIX's rule is that those numbers are skipped with a `SequenceReset-GapFill` rather
than resent, and to obey it the venue has to know which numbers they were. That is what
`report_seq_nums` on the three session PDUs is for, and why it travels through the sequencer rather
than living in the gateway: after a failover the instance answering the resend is not the instance
that sent the messages. See [Resend provenance](resend_provenance.md).

## Where this lives in the code

| | |
|---|---|
| The identity | `applications/fix_common/SessionIdentity.hpp` |
| Gateway side | `FixOrderGatewayThread::announce_session_bound`, `announce_session_unbound`, `announce_sessions_on_new_link`, `report_session_sequence_numbers`, `handle_session_bound_ack`; `BinaryOrderGatewayThread::announce_session_bound`, `announce_session_unbound`, `announce_sessions_on_new_link` |
| Sequencer side | `SequencerThread::handle_session_bound`, `handle_session_unbound`, `handle_session_sequence_update`, `handle_session_replay_request`, `handle_undelivered_reports_request`, which decode each message and hand it to `MemberSessions`, the part of the sequencer that holds where each session is connected and what is remembered about it |
| The remembered state | `MemberSessions::SequenceState`, and the allowance for administrative messages after an unclean death, `MemberSessions::unclean_resume_admin_allowance` |
| Tested by | `ha_test.py` scenarios 21, 22, 23 and 40; and 14, 27 and 36 for a sequencer that restarts |

## See also

- [Resend provenance](resend_provenance.md) — which of a session's numbers held a report, and why a resend needs to know
- [Gateway High Availability](gateway_ha.md) — session identity, provisioning, and what a member sees across a failover
- [FIX sequence numbers, gaps and gap fill](../fix/sequence_numbers_and_gaps.md) — the protocol rules this serves

---

Back to [High availability](../availability/README.md).

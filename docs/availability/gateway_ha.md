# Gateway High Availability {#gateway_ha}

How a member keeps trading when a gateway dies, and what it does and does not get back.

This document covers the order-entry gateways only. Sequencer and matching engine high
availability are in [WAL and High Availability](wal_and_ha.md).

The arrangement in one paragraph: each gateway protocol, FIX and binary, runs as two instances,
`a` and `b`. A member may log on to any instance of the protocol it speaks, so members can be
spread across the instances to share the load. A member's session is identified by its comp id and
protocol, not by the instance or connection it happens to be using, so a member that reconnects, to
the same instance or to another, finds its orders still its own, can cancel them, and receives their reports there. A FIX
member continues its message numbering across the reconnect and can ask for the execution reports
it missed. When a member's connection drops, its orders are held for a grace period before they
are cancelled, so that a reconnect cancels nothing. The venue, not the gateway, cancels them, so this
holds when the gateway has restarted or died too.

---

## What a member experiences when things fail

*Written for a reader who does not know FIX. Everything in the tables is behaviour the venue has
been observed to produce, and the last column says which `ha_test.py` scenario checks it.*

### Two facts about FIX that govern everything else

**1. Every message to a member is numbered, and the two directions of error are not alike.**

A FIX session numbers each message it sends: 1, 2, 3, and so on. The member tracks what it
expects next. Two things can go wrong, and their consequences are very different:

| | What the member does |
|---|---|
| The venue's number is **higher** than expected | Assumes it missed messages. Asks for them with a **ResendRequest**. Recoverable. |
| The venue's number is **lower** than expected | Treats it as a broken session. **Disconnects.** Not recoverable. |

This is the most important thing to know here. When the venue is unsure where a session had
reached, it must guess **high**. Guessing high costs the member a round trip; guessing low ends
the session. Much of the design below is that rule, applied.

**2. FIX has no "disconnect" message.**

The session-layer messages are Logon, Logout, Heartbeat, TestRequest, ResendRequest, Reject and
SequenceReset, and that is all. A polite shutdown is a *Logout*; a process being killed is just a
TCP connection closing, carrying nothing.

So when a gateway is killed, no message is produced, and the venue has nothing it could send one on. The
member is not left knowing nothing, though: its end of the connection closes, or the gateway's Heartbeats stop
and its TestRequest goes unanswered, so within a heartbeat interval or two its own software knows the session has
gone, and should show it. It also knows its grace period, so it knows that its day orders will be cancelled at the
end of it unless it is back first; and when it logs on again, at the other instance if need be, it is sent the
execution reports of whatever was cancelled while it was away. The London Stock Exchange (MIT202, section 2.8) and
Euronext (Optiq OEG client specifications, section 3.2) publish the same arrangement.

That is also why nothing in the venue relies on a dying process to tell anyone anything. A gateway reports the state
the venue needs from it continuously, not only when it shuts down.

### What each failure looks like from the member's seat

| What fails | What the member sees | What its orders do | Checked by |
|---|---|---|---|
| **Its own connection drops**, the gateway survives | Nothing until it reconnects | Held, not cancelled, for a grace period (30 seconds by default, set per member). If it reconnects inside the period, **nothing is cancelled**; if not, the venue cancels them when the period ends | Scenarios 19 and 109 |
| **The gateway process is killed** | The connection closes, with no message (fact 2) | Held for the grace period, as for a dropped connection: the leading sequencer sees the gateway go, and cancels them when the period ends unless the member logs on again, through either instance | Scenarios 107, 18 and 23 |
| **The gateway is restarted**, and the member logs on to it again | A normal Logon | Still live; when the member later drops, they are cancelled after the grace period | Scenario 106 |
| It **reconnects to the other instance** | A normal Logon, numbered where the session had reached, not restarted at 1 | Still live, and still its own | Scenario 23 |
| It **cancels an order it left resting**, from the new connection | A cancel report, on the new connection | Cancelled | Scenario 21, and `OrderKeyTest` for the key |
| It **asks for what it missed** | Its execution reports, sent again with `PossDupFlag=Y`, and a gap fill for the administrative messages | Unchanged | Scenario 22 |
| **The matching engine** fails over | A pause, and then the reports of orders it sent meanwhile | **Stay live on the book.** The engine that takes over has applied every command from the sequencer's log, so it holds every resting order and cancels none | Scenarios 16 and 21 |
| **No matching engine can trade for longer than the venue recovers by itself** (10 seconds) | A cancel report for every resting order, and refusals of new orders while trading is halted | Cancelled, and the member is **told** of each | Scenario 18 |

### Orders that were in flight when the gateway died

"In flight" covers five different situations, and they do not share a fate:

| Where the order was | What becomes of it |
|---|---|
| 1. Still in the member's socket, unread | **Gone.** It never reached the venue |
| 2. Read by the gateway, not yet forwarded | **Gone.** It died with the process |
| 3. Forwarded, on its way to the sequencers | Usually arrives and is sequenced |
| 4. Sequenced, no report produced yet | **A live order** |
| 5. Report produced, addressed to the dead gateway | **A live order**, and a report that could not be delivered |

Cases 4 and 5 are the ones that matter: the order is real, resting on the book, and the member has
not heard of it. Its reports are in the sequencer's log, tagged with the member's session. A
report the sequencer forwards while the member is connected somewhere is recoverable with a
ResendRequest, because it was given a number in the member's sequence. A report produced while
the member was connected nowhere is not given a number, so the member sees no gap and has nothing
to ask for. Instead, when the member's FIX session is established again, the gateway asks the
sequencer for the reports produced while it had no connection, and they are delivered as ordinary
reports ([Session binding](session_binding.md), requirement R-0005,
[BUG-0088](../bug_list.md#bug_0088), fixed). A binary member is sent every
report after the last one it says it received, when it logs on
([A binary member names the last report it received](a_binary_member_names_the_last_report_it_received.md)).

**Cases 1 and 2 are not recoverable, and cannot be made so.** Nothing distinguishes an order that
died in a socket from one that was never sent; that is what "in flight" means. The FIX answer is
for the member to ask the venue what it holds, with an Order Status Request or an Order Mass Status
Request, and this venue answers neither ([BUG-0089](../bug_list.md#bug_0089)). Until it does, a
member cannot fully reconcile its orders after a gateway death.

A change of *sequencer* leader is a different failure, with its own losses; see
[change_of_sequencer_leader.md](change_of_sequencer_leader.md).

### What a member does when its gateway instance is down {#member_changes_instance}

The instances of a gateway are equals: a member may log on to any instance that speaks its protocol, and the venue sends it the
reports it missed whichever one it chooses. So a member needs the address of more than one, and this is what it should do:

1. **Notice that the instance has gone.** Usually its connection closes. When the instance's machine or network is lost nothing
   closes, and the member sees only silence. The venue sends every member something at least once in each heartbeat interval, so
   a FIX member that has received nothing for longer than that sends a TestRequest, and takes the instance to have gone if
   nothing answers. A binary member takes it to have gone when nothing has arrived for more than twice the interval.
2. **Close the connection and try another instance first**, then alternate between the instances until one accepts the logon.
3. **Limit how long each attempt may take**, to a few seconds. A machine that is running refuses a connection to a program that is
   not, at once; a machine that is gone refuses nothing, and leaves the attempt waiting for as long as the member lets it.
4. **Leave a few seconds between attempts on the same instance.**

A member should do the same when a logon is refused because the gateway is not yet ready. It should not when the refusal is about
the member itself, such as a wrong password, which every instance would refuse.

Other exchanges say much the same. Eurex tells the participants of its FIX LF interface to start with the other gateway after a
connection is lost, and then to alternate. The London Stock Exchange has a client make three attempts on each gateway, at least
three seconds apart (MIT202, section 3.4).

### What this venue does not do

Each of these is a real limit, and each is recorded:

- **No order status enquiry.** A member cannot ask what the venue holds for it
  ([BUG-0089](../bug_list.md#bug_0089)).
- **Only execution reports can be sent again.** They are the only messages to a member that are in
  the sequencer's log; administrative messages are gap-filled, which FIX permits. There is no
  separate store of what was sent to each member.
- **How far back a member can recover depends on the sequencer's log.** The log is kept whole
  for the trading day and never trimmed ([wal.md](../durability/wal.md), "Retention and truncation"), so a member can recover anything
  sent to it that day. Resends are to be served by a recovery service with a store of its own, the most
  recent 100,000 messages for each comp id ([BUG-0113](../bug_list.md#bug_0113)).
- **The remembered sequence positions do not survive a restart of the sequencer pair.** They are
  held in the sequencers' memory.
- **A binary member can have reports sent again only by logging on again.** Its protocol has no session
  layer to build a resend on. Its `Logon` names the last report it received, and the venue sends every one after it
  ([A binary member names the last report it received](a_binary_member_names_the_last_report_it_received.md)).
- **A comp id may hold a session only once venue-wide, and that is not enforced.** The sequencer
  logs when an identity binds while it is already bound elsewhere; refusing the second session is
  recorded in the [roadmap](../roadmap.md), under gateway availability, fairness and identity.
- **Disaster recovery is not modelled**: it is an open design question in the [roadmap](../roadmap.md).

---

## The two decisions this rests on

**A member may log on to any instance of a gateway it is permitted to use.** The instances of one
protocol are interchangeable, and members are spread across them to share the load. What a comp id
is permitted to use is the kind of gateway, not the instance: each comp id's gateway types, held in
the database, name the kinds it may log on to, `order` for the FIX and binary gateways and `drop_copy`
for the drop copy service, and every instance of a gateway refuses a comp id without its kind
([authentication service](../venue/authentication_service.md)). No instance holds state that
another cannot get: what a session needs on a reconnect, its FIX message numbering and the record of
which numbers carried execution reports, is kept by the sequencer and handed to whichever instance
the member logs on to, as the sections below on keeping a FIX member's message numbering and on
sending it the reports it missed describe. So nothing has to name in
advance which instances a member will use.

**Execution reports in flight survive the reconnect.** A member that reconnects, to the same
instance or to another, is brought up to date: reports for orders it placed earlier reach it on the new
connection, and reports it missed can be asked for. This is the expensive decision, and most of
what follows is about paying for it.

---

## How it works

### Instance identity on every order

Every order envelope (`WalRecord`) carries two fields that together say which gateway it came
from:

- `origin_gateway_id` — which *protocol*: `fix_order_gateway = 1` or `binary_order_gateway = 2`
  (`GatewayIds.hpp`).
- `gateway_instance_id` — which *instance* of that protocol, numbered from 1.

Each gateway process carries its `gateway.instance_id` in its configuration and stamps both
fields on every order it sends. Both fields are optional in the message definition, because not
every `WalRecord` came from a gateway: replication records and some execution reports have no
gateway origin, and an absent field says so.

Two fields rather than one number, because protocol and instance are separate axes, and because a
record then describes itself: the sequencer can choose a report's encoding, and a person reading
the log can see which gateway an order came from, without consulting configuration.

*Considered and rejected: attributing an order from the connection it arrived on,* with an
announcement message sent when a gateway connects. The sequencer accepts every gateway on one port
and cannot otherwise tell instances apart. Since every order already carries its origin, the
announcement would only stop a gateway misreporting its own identity, a weak argument between the
venue's own components, at the cost of a protocol addition and state per connection. The one
benefit worth keeping, a point at which a misconfiguration is noticed, is kept without it: the
sequencer logs an error once for each `(protocol, instance)` pair it receives orders from and has
no configured endpoint for, naming the pair and the likely cause.

### The sequencer's gateway endpoints

Each sequencer's configuration has a `[[gateway]]` entry for every gateway instance, each with
`protocol`, `instance`, `host`, `port` and `enabled`. A duplicate pair is refused when the
configuration is loaded. The sequencer opens a connection to every enabled entry and sends each
execution report to the instance where the member's session is now bound.

The development environment runs all four: `fix_order_gateway_a` and `_b`, and
`binary_order_gateway_a` and `_b`. In the other environment files the sequencers' entries enable
only `fix_order_gateway_a`; the other three are present with `enabled = false`, so adding an instance
is a configuration change rather than a template edit. Those files still list
`binary_order_gateway_a` among the components to deploy and start.

Instances are named `a` and `b`, not primary and secondary, because nothing elects a gateway: a
member chooses which instance to connect to. The suffix is on the component name and its
configuration file; there is one program and one `etc/` directory per protocol.

### Session identity, and where a report goes

**A session is identified by `(comp id, protocol)`.** The instance is not part of it, because a
failover moves a session between instances of one protocol. The protocol is, because a FIX and a
binary session under one comp id are two sessions and must not share a book or each other's
reports.

The sequencer keeps two maps rather than one:

- sequence number of an order → the session that placed it;
- session → where that session can be reached now (instance and connection).

The destination is looked up when a report is sent, not remembered when the order arrived, so a
member that has reconnected while a report was on its way still receives it.

The gateways tell the sequencer where each session is with `SessionBound`, sent when a session is
established, and `SessionUnbound`, sent when it goes away. The sequencer cannot work this out for
itself: a member that reconnects and sends no order would never announce itself. `SessionUnbound`
carries the connection id and is ignored if it does not name the current binding, so an unbind
that arrives after the reconnect it raced with cannot undo it.

Two consequences:

- **The matching engine's book is keyed on the session identity** and the `ClOrdID`
  (`OrderKey`), which is what lets a member cancel, from a new connection, an order it left resting.
- **The matching engine stamps whose report it is, never where it goes.** The sequencer resolves
  the destination. The engine has no way to know where a member is. When a `CancelBook` command
  cancels every order on the book, for example, the orders were placed over many connections, some
  of which no longer exist, so any address the engine had remembered for an order could be out of
  date.

### Keeping a FIX member's message numbering across a reconnect

A reconnecting FIX member continues its numbering rather than starting again at 1. The sequencer
hands the session's outbound sequence number back to the gateway in `SessionBoundAck`. It cannot
count that number itself, because it covers every message sent to the member, including heartbeats
and rejects that never reach the sequencer, so the gateway reports it.

Because a gateway can die without warning, three things work together, each covering another's
blind spot:

- The gateway reports its outbound sequence number **periodically**, in `SessionSequenceUpdate`, as
  well as in `SessionUnbound`, so an abrupt death leaves a recent figure rather than nothing. The
  sequencer keeps the highest figure it has been sent and never lowers it.
- The sequencer **counts the execution reports it forwards** to each session after that figure. It
  resolves a destination for every report already, so the count is exact, and reports are most of
  what a member is sent.
- On an **unclean** rebind, recognised because the identity is still bound when the new
  `SessionBound` arrives, it resumes at the highest figure, plus the reports it has forwarded since,
  plus a small allowance for administrative messages it cannot see.

Every unknown is resolved **upward on purpose**: overstating leaves a gap the member closes with a
ResendRequest, which is answered with the real reports and a gap fill for the rest; understating
ends the session (fact 1).

A member that logs on with `ResetSeqNumFlag=Y` is asking to start again at 1, and by its own account
has nothing missing, so the venue does as it asks. Ignoring the flag would lock the two sides into a
resend loop neither could end.

### Sending a FIX member the reports it missed

When a member sends a ResendRequest, each number in the range it asks for is answered according to
what it carried. A number that carried an execution report is sent again, with that report,
`PossDupFlag=Y` and `OrigSendingTime`. A number that carried a session-level message, such as a
Logon or a heartbeat, cannot be produced again and is skipped with a `SequenceReset-GapFill`; a run
of such numbers is covered by one gap fill. That is the split FIX prescribes.

- **The gateway knows which numbers carried reports.** It records each number as it sends a report
  on it, and the record travels to the sequencer with the session's state and comes back when a
  gateway takes the session on, so the instance answering a resend after a failover has the record
  even though it sent none of the messages. How it is recorded and kept is in
  [Resend provenance](resend_provenance.md).
- **The gateway names the reports it wants.** `SessionReplayRequest` asks the sequencer to skip the
  *s* most recent reports for the session and return the next *n*, oldest first, where *s* is the
  number of report-carrying numbers above the range and *n* the number within it. Neither side needs
  to know the other's numbering: a ResendRequest's `BeginSeqNo` is a number in the member's sequence
  and the log is numbered by the venue's own.
- **A number the venue cannot vouch for is gap-filled, never guessed at,** whether it carried a
  session-level message or is older than the record reaches.
- **The range is answered in one pass,** and a second ResendRequest arriving while one is being
  answered is ignored rather than restarting it. Answering one message at a time, or restarting on
  each request, sets off a loop of requests that freezes the session.
- **The reports come from a scan of the sequencer's log.** Every report is already there, tagged
  with its session, so nothing is stored twice. Measured: 18 ms to scan a 4 MB log and return 3,223
  records for one session. The replay uses no index, deliberately: an index would put work on the
  path every order takes so that a rare reconnect could be quicker. (The replicated WAL's record of
  the commands it holds serves a different purpose: checking whether a command a gateway sends again
  is already in the WAL.)

The `PossDupFlag` is not decoration. A report sent again carries a lower number than the member
expects, and FIX requires a member to treat that as fatal unless the flag is set.

### Cancel-on-disconnect, per comp id, with a grace period

When a member's connection drops, the venue can cancel its open orders, so that nothing stays live
on the book behind a session nobody is managing. The grace period is what makes this compatible with
gateway failover: if cancellation waits long enough for a member to reach another instance, a gateway
failure becomes a reconnect and a book still standing, rather than every member on the failed
instance having its book flattened.

**Carried out where the orders are**
([cancel_on_disconnect_where_the_orders_are.md](cancel_on_disconnect_where_the_orders_are.md)). The
gateway cancels nothing itself. When a session ends, the gateway tells the sequencers
(`SessionUnbound`, with whether the member logged out cleanly); when a gateway is lost, the leading
sequencer treats every session it held as ended without a clean Logout. The leading sequencer writes
the end into its WAL with the grace period that applies (`SessionEnded`), writes a withdrawal if the
session binds again in time, through either instance (`SessionEndWithdrawn`), and when the period
runs out writes a command, `CancelSessionOrders`, which each matching engine applies to the session's
resting orders. A session with many orders is cancelled by several such commands, with other members' orders
applied between them. Being in the WAL, a pending cancel survives a change of sequencer leader, and the
cancel is applied alike by both engines and by a catch-up.

- **On by default, with a 30-second grace period,** set in each gateway's
  `[cancel_on_disconnect]` section (`enabled`, `grace_period`). The gateway binding a session states
  its own settings to the sequencer (`SessionBound`), which applies them to a member that has not
  said.
- **Settable per comp id.** `cancel_on_disconnect_enabled` and
  `cancel_on_disconnect_grace_period_seconds` travel from the database to the gateway with the member's
  credential, through `db/export_credentials.py`, `credentials.toml`, the authentication service and
  the `AuthenticationResult` message, and arrive with the session, and the gateway passes them on to the sequencer, which keeps them with
  the session and hands them back to a gateway that takes the session on (`SessionBoundAck`). An
  empty grace period means the member expressed no preference and the default applies; zero means
  cancel at once. The two are kept distinct at every step: an empty database column, an omitted TOML
  key, an optional message field, and `std::optional` in the session.
- **A dropped session's orders are held, not cancelled.** If the same comp id logs on again inside
  the grace period, nothing is cancelled at all.
- **GoodTillCancel and GoodTillDate orders are never cancelled on disconnect,** because they are
  meant to outlive the session. The matching engine leaves them on the book when it applies
  `CancelSessionOrders`.
- **A clean FIX Logout cancels at once,** because the member has said what it wants. The binary
  protocol has no logout message, so every disconnect there takes the full grace period.
- **`enabled = false` leaves every order resting** and gives the member full responsibility for them.

What venues do, and what this follows: cancel-on-disconnect is configured per session or comp id
when the member is provisioned, on by default, with a grace period comfortably longer than a
reconnect, persistent order types excluded, and a clean logout treated differently from a dropped
connection.

---

## Tests

| Scenario | What it requires |
|---|---|
| 16, `primary_me_death` | The leading matching engine is killed. The engine that takes over resumes as leader holding the resting orders and cancels none of them, and the gateway drops no execution report for want of a session |
| 18, `fix_gateway_a_death` | FIX instance `a` is killed. The matching engine is then stopped for twelve seconds, longer than the venue recovers by itself (five seconds in this scenario), so the sequencer writes the commands that halt trading and cancel the book, and the restarted engine cancels the orders `a`'s members placed. Nothing is elected, instance `b` keeps running, and, with instance `a` never restarted, the leading sequencer holds every cancel report for it, drops none, and sends none to `b` ([BUG-0202](../bug_list.md#bug_0202), fixed). A member that reconnected would be sent them ([BUG-0088](../bug_list.md#bug_0088), fixed); this scenario does not reconnect one |
| 19, `cancel_on_disconnect_grace` | With the gateway running, a dropped member's orders are held for the provisioned grace period, the number itself and not the gateway's default, and a reconnect inside it cancels nothing: the matching engine reports no cancel of the member's orders. It fails if the grace period is zero |
| 106, `cancel_on_disconnect_after_gateway_restart` | The member's gateway is restarted; the member logs on again within its grace period of 8 seconds, keeps its 1,000 orders, and drops. Every order is cancelled once the period has run out, and none before |
| 107, `cancel_on_disconnect_after_gateway_death` | The member's gateway is killed and the member does not come back. Every order is cancelled once the grace period has run out, and none before |
| 108, `kept_orders_after_gateway_restart` | As 106, for a member that asked to keep its orders: none is cancelled |
| 109, `cancel_on_disconnect_after_grace_period` | The member drops for good, its gateway up throughout. Every order is cancelled once the grace period has run out, and none before |
| 21, `reconnect_then_engine_death` | 1,000 orders rest, the member reconnects on a new connection, and the gateway announces the new session to the sequencer. The leading matching engine is then killed, and the checks are those of scenario 16. No execution report is produced after the reconnect, so this scenario does not show a report reaching the new connection |
| 22, `resend_recovery` | With a client that does not reset its numbering, the numbering resumes, the member asks for what it missed, real reports come back carrying `PossDupFlag=Y` as received by the client, and a heartbeat placed inside the gap is gap-filled rather than given a report |
| 40, `bounded_resend` | A ResendRequest for a range in the middle of the session's history is answered with the reports that were sent on those numbers, not the most recent ones |
| 23, `inflight_gateway_death` | A gateway killed with orders in flight; the member returns to the other instance numbered where it had reached, with its orders still live |

The binary gateway's cancel from a new connection, across instances, has been checked by hand with `binary_client`; `ha_test.py` drives these scenarios through FIX.

---

## What this does not solve

**Access latency is not equalised.** Ordering is fair, because the sequencer's number, not the
gateway an order arrived at, decides the order in which orders are processed. But the time to
*reach* the sequencer is not equal across instances or network paths. That is answered with
symmetric paths, identical hardware per instance and enough capacity per gateway, which is how
venues meet the obligation. It is not a sequencing problem and the sequencer cannot fix it.

**A gateway instance is still a single point of failure for the sessions logged on to it,** until
those sessions reconnect to another instance. Spreading members across the instances bounds how many
one failure affects; it does not remove the interruption, which is a reconnect measured in seconds.

**Nothing here raises the limit on one session's throughput.** One reactor per gateway carries all
of its inbound TCP, decoding and dispatch. More instances raise the venue's total capacity, but a
session is still served by one instance.

---

## Open questions

- **Should the log scan become an indexed lookup?** A replay is linear in what the log holds:
  18 ms for 4 MB, which is comfortable for a reconnect and would not be for anything frequent. A
  cursor per session, or skipping segments, would trade work on the order path or memory for it,
  and neither is worth paying while a replay is rare.
- **Disaster recovery.** A second site is not a third gateway instance. It is an open design question in the
  [roadmap](../roadmap.md).
- **What happens to members' orders when their gateways are down for longer than the grace period?** They are cancelled, as for any other
  lost session. The next section gives the reasons, and says how an operator is told.

### When the gateways are down and the rest of the venue is not

A gateway instance that dies is restarted by its launcher, and its members reconnect to another instance. While
no instance of a member's protocol is serving, that member cannot reach the venue, although the sequencers and matching
engines may be working normally. This is a loss of access for those members, not a market halt.

The sequencer already treats every session a lost gateway held as ended without a clean Logout, and starts each one's
cancel-on-disconnect grace period. If the member logs on again within it, through either instance, its orders stay.
If not, the sequencer writes `CancelSessionOrders` and the matching engines cancel the session's orders, other than
GoodTillCancel and GoodTillDate orders. The sequencer does this whatever the reason the session ended.

**The question.** When a member's gateways are down because of a fault in the venue, not in the member, should the
grace period go on running, so that the member's day orders are cancelled if the gateways take longer than the grace
period to come back, or should it stop, so that the orders stay live although the member cannot see or change them?

**Decided (22 November 2026): the grace period goes on running, whatever the cause.**

1. A member asks for cancel-on-disconnect so that it never has live orders it cannot manage. That risk is the same
   whether the member's network failed or the venue's gateways did. Stopping the grace period leaves the member's
   orders live in a market the member cannot see, which is what the member configured the venue to prevent. A member
   that wants orders to outlive an outage already has the means: GoodTillCancel and GoodTillDate orders are never
   cancelled on disconnect, and cancel-on-disconnect can be turned off for the member.
2. The venue cannot reliably tell when the fault is its own. The sequencer sees only that connections from gateways
   were lost. It cannot tell gateways that died from a fault in the network between the gateways and the sequencers
   while the gateways still serve their members, and a rule that depends on telling those apart will one day decide
   wrongly. The question is also not only about every gateway at once: a member whose protocol has every instance
   down is in the position of a venue-wide outage while members using the other protocol are unaffected.
3. The sequencer does this already. Stopping the grace period would need a new state in the WAL that both matching
   engines, every catch-up and every replay must apply alike.
4. It makes the halt simpler. By the time the venue concludes that no gateway is coming back, the orders that
   cancel-on-disconnect cancels have been cancelled, and what stays on the book are the orders members chose to keep.
   So a halt for a total loss of the gateways can be the ordinary halt, which leaves the book as it is, rather than
   the halt after a failed recovery of a matching engine, which cancels the book
   ([engine_absence_after_a_restart.md](engine_absence_after_a_restart.md)).

**What it costs.** An outage of the venue's gateways longer than the grace period, 30 seconds by default, cancels the
members' day orders. If that proves too harsh, the remedy is a longer default grace period, not stopping it.

**What it depends on.** After reconnecting, a member must be able to learn which of its orders were cancelled while it
was away. A FIX member can, by a ResendRequest, and a binary member is sent the reports it missed when it logs
on ([A binary member names the last report it received](a_binary_member_names_the_last_report_it_received.md)).

**When no instance of a gateway is up, an operator is told (R-0256).** The members on
it are told by their own sessions dropping, as above. The venue as a whole must also be told, because a whole class of
members cannot trade, and that needs a person to decide what to do. The venue does not halt by itself: it cannot tell
an outage of its own gateways from a fault in the network outside them, and a halt would stop the members who can
still trade as well.

1. **The leading sequencer notices.** Every configured gateway instance (`[[gateway]]` in its configuration) keeps a
   connection to it, so it knows at any moment which are up, and it is the one place that sees every gateway at once.
2. **The outage is every instance of one protocol down at once,** both FIX gateway instances, for example. One instance
   down is a loss of resilience, reported as it is now: its members can log on at the other.
3. **After a short wait, set in the sequencer's configuration** as `[recovery] gateway_outage_alarm_after_seconds`, 10 seconds, so that an instance restarted at once,
   or a sequencer that has just taken the lead and is waiting for the gateways to connect, does not raise it.
4. **How the operator is told.** One line at Critical, which reaches syslog, where production monitoring raises its
   alarms: it names the protocol, how long every instance has been down, and how many members' sessions were bound to
   the last instances. It is logged once when the outage begins, not repeatedly, and a second line at Critical says when the first
   instance is back and how long the outage lasted. Beside it, a gauge of the protocols with no instance up,
   `sequencer_gateway_protocols_down`, for
   dashboards and alert rules where Prometheus is used, and a test event, so that a scenario can check it. Metrics are
   never the only way an operator hears of it, because Prometheus is optional.
5. **The venue does nothing else.** It trades on for every member still connected; members' grace periods run on, as
   decided above; an operator who decides to halt uses the venue-wide halt that exists.
6. **The end of the day is not an outage.** Once the end-of-day end is in the WAL the gateways stop, as they should, and the sequencer
   reports nothing about them.
7. **A new leading sequencer** starts the wait again. If the outage is still going on when the wait is over, it reports it too, because an
   operator may be watching only that sequencer.

`GatewayOutageRule` in `applications/sequencer` decides what is reported and when. `ha_test.py` scenario 186 kills one FIX gateway instance,
which must raise nothing, then the other, which must be reported after the wait, and then starts them again.

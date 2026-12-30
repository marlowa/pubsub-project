# Drop copy {#venue_drop_copy}

**Status: design agreed, not built.** What must change in the existing code before the drop copy service can be built
is in section 10, and the order of work in section 12.

---

## 1. What this document covers

A member firm places orders through one or more FIX or binary sessions, each with its own comp id. Each session
receives the execution reports for its own orders, and for no one else's. A **drop copy** is a further, read-only FIX
session that receives a copy of the reports for a set of comp ids: for example every comp id of one firm. It places
no orders.

This document describes the drop copy service the venue is to have: what it sends, to whom, how a drop copy session
recovers what it missed, what happens when the service fails, and what has to change in the existing code to build
it.

## 2. Who uses a drop copy, and why

- **A firm's back office and its risk systems.** A firm with many order entry sessions, often run by different
  trading desks or different software, needs one place that sees every order's outcome: each acceptance, each fill,
  each cancel and each refusal. Without a drop copy, the firm has to collect the reports from every trading session
  itself, and a session whose software fails takes its reports with it.
- **A firm that gives its clients direct electronic access.** A member firm may let a client send orders to the venue
  under the member's name, through the client's own session. Where the client's orders go straight to the venue
  without passing through the member's own systems, this is called sponsored access, and the member firm is called the
  sponsoring firm. The sponsoring firm remains responsible for those orders, and must monitor them as they happen. A
  drop copy of the client's sessions is how it sees them.
- **Reconciliation.** At the end of the day, the firm compares what it believes happened to its orders with what the
  venue says happened. The drop copy is the venue's own account, received during the day.

Today the venue has no drop copy. The sequencer sends each report only to the session whose command it answers, so,
for example, the Java test client's blotter, logged on as `LOADCLIENT`, sees nothing of the orders that
`LOADCLIENT-1` places.

## 3. What other exchanges do

Four exchanges' drop copy specifications are kept in `external_documentation/` and summarised, with section numbers,
in its README under "What a drop copy service sends, and how a member firm recovers what it missed". In short:

| | London Metal Exchange | London Stock Exchange | Eurex | Euronext |
|---|---|---|---|---|
| Protocol | FIX | FIX | binary, with a session layer of its own | not stated |
| Execution reports | yes | yes | yes, as each change to an order | yes, for orders and trades |
| Refusals of a cancel (OrderCancelReject) | no | not in its list of what is copied | not stated | yes |
| Copy marked as a copy | `CopyMsgIndicator (797) = Y` | not stated | not stated | not stated |
| Whose order it was | not stated | `OnBehalfOfCompID (115)` | not stated | not stated |
| Scope of one drop copy session | not stated | the firm, or chosen trader groups | not stated | member codes, or chosen order entry connections |
| Several drop copy sessions with the same reports | not stated | yes, for redundancy | not stated | not stated |
| Reports missed while disconnected | sent on reconnection, the same day | asked for by the client | asked for by application sequence number | not stated |
| A failed gateway | if numbers reset to 1, earlier messages remain recoverable | numbers jump by 5,000; repeats carry `PossResend (97) = Y` | no automatic failover; log on at another gateway | not stated |
| Open orders | not stated | on request: Order Mass Status Request (AF) | every active order restated when a session starts | not stated |
| Sponsoring firm's control of its client | not stated | "monitoring user": client's orders refused while the sponsor is not logged on | not stated | sponsor's absence can suspend the client and remove its orders |

"Not stated" means the summary in `external_documentation/README.md` does not say, not that the exchange does not
do it.

The London Metal Exchange's drop copy sends one application message, the execution report, and copies no refusals:
only changes to orders that the venue accepted. That is a
consistent choice, but it means a firm reading the London Metal Exchange's drop copy cannot see that one of its sessions is having its
orders or cancels refused, which is exactly the kind of fault a risk system watches for. Euronext copies both.

## 4. Decisions

### 4.1 A separate program, subscribing to the publishers' topics

The drop copy gateway is a program of its own, `drop_copy_gateway`, built from `applications/drop_copy_gateway`, not a
part of the FIX gateway. It publishes nothing. It is a subscriber, using the project's own publish and subscribe
([pubsub.md](../pubsub/pubsub.md)), to the `execution_reports` topic that both matching engine publishers serve. Each
publisher sends each of its subscribers the topic's records over a TCP connection of that subscriber's own, from a
position in the publisher's WAL that belongs to that subscriber alone.

**Each drop copy session has a subscription of its own.** While a session's client is logged on, the gateway holds one
subscription to the topic for that session, on a connection of its own to each publisher of the pair, starting after
the last record that session has looked at, which its file of numbers records. Sessions log on at different times and
read at different speeds, so each is at a different place in the WAL, and each subscription is at that session's
place. A client that reads slowly holds back only its own subscription: the gateway stops reading that subscription's
connections until the client can take more, and the publisher keeps that subscriber's place as a position in its WAL,
not as messages held in memory. While a client is not logged on, its session has no subscription; when the client logs
on again, a new one starts from where the session was.

Each subscription is the framework's `TopicSubscriberChannel`, which `DropCopyThread` drives itself. The channel asks
each publisher for the records after the session's position, is served by whichever publisher leads while the other
answers that it does not lead and waits, and discards a record it has already had by its number, so that records that
arrive from both publishers around a change of leader are copied once. The thread does not derive from the framework's
`TopicSubscriberThread`, which subscribers such as `applications/topic_probe` use, because that class holds one
subscription for the whole thread, at one position fixed when the thread is made, and the drop copy gateway needs one
for each session, each starting at its own position and each started and stopped as its client logs on and off. The
second subscription a session holds while it answers a resend request (section 4.2) is a channel too.

Reasons:

- **It is off the order path.** The sequencer, the gateways and the matching engines are unchanged in what they do for
  each order. The drop copy service can be slow, stopped, or restarting, and trading is not affected.
- **The publishers already exist for this purpose.** They serve the venue's outcomes to subscribers outside the
  order path. A drop copy is one more such subscriber.
- **The FIX code that does not depend on the gateway is shared, not copied.** The parser that frames and checks each
  inbound message, the serialiser that writes each outbound one, the message types, and the checks of an inbound
  message's sequence number are in a library, `applications/fix_session`, that both the FIX gateway and the drop copy
  service link, so that a fault fixed in one is fixed in both. The link to the authentication service is already shared,
  in `applications/fix_common`.
- **The FIX session layer is the gateway's.** The handling of the logon, of each inbound sequence number, of
  heartbeats, test requests, logouts and resend requests is a class in the same library, `fix_session::FixSessionLayer`,
  which the FIX gateway and the drop copy service both use ([session_layer.md](../fix/session_layer.md)). The class asks
  each program for what only that program knows. The FIX gateway binds each session to the sequencer and asks the
  sequencer for a session's reports; the drop copy service needs none of that. Its messages are numbered by the drop
  copy service alone, the numbers are kept in its file of numbers, and a resend is answered from the publishers'
  records (section 4.2).

### 4.2 No store of the messages sent

The drop copy service keeps no copy of the messages it has sent. For each drop copy session it keeps two things:

1. how far its outbound sequence numbers have got; and
2. which topic record the message on each outbound number carried, if it carried a report.

To answer a resend request, it reads the reports again from the publisher, by their record numbers, and sends them
again with `PossDupFlag (43) = Y`. Every outbound number in the range that carried no report (a logon, a heartbeat, a
test request) is covered by a gap fill (`SequenceReset (4)` with `GapFillFlag (123) = Y`). This is how the FIX gateway
already answers a member's resend request: the gateway records which outbound numbers carried which reports, the
sequencer keeps that with the session's state, and the reports are read again from the WAL
(`applications/sequencer/MemberSessions.hpp`, `SequenceState::report_seq_nums`;
[resend provenance](../availability/resend_provenance.md)).

**The numbering cannot be worked out from the topic alone.** The session messages, the logon, heartbeats, test
requests and logout, take outbound numbers too, and they are not in any WAL. So the record of numbers is written
down, not recomputed.

The record of numbers is kept in a file of the drop copy service's own for each session and trading day,
`<comp id>.<trading day>.numbers`, in the directory its configuration names under `[numbering]` (`var/drop_copy_gateway_a` and
`var/drop_copy_gateway_b` under the installed directory in development, one for each instance). The service appends one line for each change, before the message the line
describes is sent:

| Line | Meaning |
|---|---|
| `O <outbound number> <record number>` | A message was sent on that outbound number. The record number is that of the topic record the message carried, or 0 for a session message. |
| `I <number>` | The sequence number expected next from the client. |
| `P <record number>` | Every topic record up to this one has been looked at. Written before the service acknowledges a page of records (`TopicAck`), so that a restart between the two cannot lose a record the publisher counts as delivered. |
| `Z` | The client's Logon carried `ResetSeqNumFlag (141) = Y`: both directions start again at 1. How far through the topic the session has looked is kept. |

The first start of a trading day writes a file `drop_copy.<trading day>.started` beside them. A start after that, with
the file there, expects every session's file to be there too, and does not start if one is missing (section 9).
The files are written, not synchronised to the disk, for each message. A failure of the machine itself can lose the
last lines, and then the client has seen numbers the file does not hold; the client refuses the lower numbers it is
sent next, and an operator resets the session's numbers with the client.

The files belong to the trading day and are archived with its other files at the end of the day
([the start and end of the day](start_and_end_of_day.md), section 2.1). The service learns of the end of the day from the
`technical_events` topic, which it subscribes to on both publishers. When the end of its own trading day arrives, it records it in its
last-state file (`[end_of_day] last_state_file`), sends each logged-on client a Logout saying the trading day has ended, and stops,
closing each connection once its Logout is written. Scenario 163 of `ha_test.py` checks this with a client logged on to instance a:
the Logout's `Text` (58), the connection closed, and both instances stopping for the end of the day. A
service started again after that finds the end in the file and exits at once. A development run started on a fresh WAL
clears them (`devenv.py --fresh-wal`), because the new WAL numbers the topic's records from 1 again.

A resend can reach back to the start of the trading day, because the venue keeps the whole day's WAL and never
trims it ([wal.md](../durability/wal.md), "Retention and truncation"), and every trading day starts with a new one. A subscription can start from any
record number (`TopicSubscribeRequest`, `from_seq_no`), so a resend opens a second subscription from the first record
wanted, and closes it when the range is sent.

While a resend is answered, the session's ordinary subscription is not read and no heartbeat is sent, so that no new
outbound number is used until the resend is done. Every message the session layer would send meanwhile, such as the
answer to a test request, is held and sent when the resend is done. A second resend request that arrives while one is
being answered is not acted on, and is logged; the client asks again for what it still lacks.

A client whose own numbers skip ahead is asked for the messages missing, and asked again every five seconds, three
times in all, after which the session is ended with a Logout. A message from a logged-on client that fails the FIX
checks is answered with a session-level `Reject (3)`.

### 4.3 Two instances, either of which a client may use

There are two instances of the drop copy gateway, `drop_copy_gateway_a` and `drop_copy_gateway_b`, as there are of each
order gateway. Each listens on a port of its own and serves every drop copy session; both read the one file of
sessions. A client logs on to either, and if the one it uses stops, it can log on to the other at once rather than wait
for `launch.py` to start the first again. The two instances do not talk to each other and share no state.

Each instance keeps its own file of numbers for each session, in a directory of its own (`var/drop_copy_gateway_a` and
`var/drop_copy_gateway_b` under the installed directory in development). So each instance numbers a session's messages
from 1 on the session's first logon to it that day, and a client that moves from one instance to the other starts its
numbering again, as it would with a different counterparty. If an instance stops, `launch.py` starts it again; on
starting it reads its files of numbers, and a session that logs on to it again finds its numbering where it was.

An instance cannot know which reports the other has already sent a session. So when a session logs on, every report
that was already published by that moment, and that this instance sends it for the first time, is sent with
`PossResend (97) = Y`: the client may have it already, from the other instance, and can discard any whose `ExecID (17)`
it has seen. Reports published after the logon cannot have been sent by anybody, and are sent unmarked. Nothing is
lost, and the client is never left to guess whether a report is new.

The logon starts the session's subscription to the topic, and the publisher that leads accepts it with a
`TopicSubscribeAck` that says the newest record in its WAL at that moment, counting the records it recovered when it
started as well as those it has written since. That record is taken as the moment of the logon
(`ReportsPublishedBeforeLogon.hpp`): the copy of every report numbered at or below it is marked, and of every report
after it is not. A report published between the logon and the acknowledgement is marked too. That is harmless, because
the mark only says that the client may have the report already. Until the acknowledgement has come, every copy is
marked, so that a report published before the logon is never sent unmarked. A later acknowledgement while the session
stays logged on, from a publisher that has taken the lead, does not move the boundary. A client that logs on before
any report of its scope has been published is sent every report unmarked.

The record the publisher names must be no older than any the client can have been sent through the other instance, or some of those
would be sent again unmarked. The two publishers each follow the leading sequencer's WAL, and one that was started again
may hold little of the day when the other dies. So a publisher that takes the lead does not accept subscriptions at once. It
asks the leading sequencer again for every record after its last, and accepts them once that request has been answered in full. The other
publisher sent only records it had been sent by a sequencer before it lost the lead, and the leading sequencer's answer
holds all of those. Until then each subscriber is told that the publisher does not lead, and its request is kept and answered as soon as
the publisher has caught up. If no sequencer leads, that is once one does; the reports wait, and trading does not depend on them.

The rule applies to every logon, to either instance, so a client that logs out and on again to
the same instance is also sent its missed reports marked: the instance does not try to tell the two cases apart.

While both instances are down, no drop copy session receives anything, and trading carries on. Reports are not lost:
they are in the WAL, and each session is sent them when it logs on again, the same day.

`ha_test.py` scenario 140 checks that the reports a client missed while logged out are marked when it logs on again,
and scenario 146 that a client moving from instance a to instance b is sent every report, those published before the
logon marked, with the `ExecID` instance a sent, and a report published afterwards unmarked. Scenario 185 does the same when the leading publisher
has died and the one that takes the lead holds none of the day's records.

### 4.4 What is copied: execution reports and refusals of a cancel

A copy has every field of the report the member was sent. The report that accepts an order therefore tells the client every field of
the order ([fix_order_gateway.md](fix_order_gateway.md)).

A drop copy session receives:

- **every execution report** for an order placed by a comp id in its scope: acceptance, refusal, fill, cancel, and
  the cancels the venue makes itself, such as at the end of the day; and
- **every refusal of a cancel** for such a comp id: the matching engine's answer when it refuses a cancel, for example
  because the order has already been filled or cancelled. The engine records it as a rejected execution report that
  carries the `OrigClOrdID` of the order the cancel named, so it is on the `execution_reports` topic with the other
  reports. Both gateways send such a report to the member as an `OrderCancelReject (9)`, recognising it with
  `fix_common/CancelRejection.hpp` (`is_cancel_rejection`), and the drop copy service does the same.

The reason for including refusals is that a firm should see every answer the venue gives its sessions. A drop copy of
reports alone shows only what happened to orders; it cannot show that a session's cancels are being refused, which
leaves an order on the book that the session believes it has asked to remove. The drop copy cannot show the cancel
request itself, because requests are not copied, but it shows the refusal, which is enough to make the fault visible.
Euronext copies both for this reason.

Not copied:

- **Requests** (NewOrderSingle, OrderCancelRequest). Every request that reaches the matching engine produces a report
  or a refusal, and that is what is copied.
- **A gateway's own refusals**: the session-level Reject or Business Message Reject that a gateway sends without the
  request reaching the sequencer, for example a malformed message or a throttle. These never reach the WAL, so the
  drop copy service cannot see them. If they are wanted later, the gateways would have to write them somewhere a
  subscriber can read them.
- **Trade capture reports.** These belong to a separate post-trade service. The London Stock Exchange sends them from
  a post-trade gateway of their own (MIT201), not from its drop copy. They need a trade identifier that joins the
  buying side and the selling side of a trade, which the venue does not have: the dictionary has no `TrdMatchID` and no
  `TradeCaptureReport`. See section 11.

## 5. The messages a drop copy session receives

Each copied message is the venue's own `ExecutionReport (8)` or `OrderCancelReject (9)`, with the same fields as the
member's session receives, and these differences in the header:

- **`CopyMsgIndicator (797) = Y`**, as the London Metal Exchange sends, so that software that handles both trading
  sessions and drop copy sessions can tell a copy from a report on its own order.
- **`OnBehalfOfCompID (115)`** set to the comp id whose order it is, as the London Stock Exchange does. This is the
  field a drop copy session reads to tell which of its firm's sessions the order came from.

Both are header fields, which the FIX dictionary the venue generates its codec from already has; the encoder of
execution reports in `applications/fix_session` (`FixErEncoder.hpp`) writes them when it is given the comp id of the
order, which only the drop copy service does.
- **`PossResend (97) = Y`** on a report the session may already have been sent: a report the venue sent again after a
  change of leader, as on a member's own session (R-0122), and every report published before the session logged on,
  which the other drop copy gateway instance may have sent it (section 4.3).
- **`PossDupFlag (43) = Y`** on a message sent again in answer to a resend request, as on every FIX session.

**Reports with no member's order behind them.** Every report the matching engine sends names the comp id whose
command it answers, which the engine takes from the command itself, and the sequencer writes it on the report's
envelope (`SequencerThread.cpp`, where the routing identity is worked out). The sequencer logs a report that carries no
comp id, at Info, and forwards it to no session. The drop copy service does the same: a report with no comp id
belongs to no firm, is copied to no drop copy session, and is counted. The first version's tests are to confirm that
no report about a member's order arrives without its comp id, including the venue's own cancels at the end of the day
and after a change of leader.

## 6. Which reports each drop copy session receives

### 6.1 Scope

Each drop copy session is configured with its scope:

- **one or more firms**: every comp id of each firm named; or
- **chosen comp ids**: for a sponsoring firm that monitors only its clients' sessions, or a desk that monitors its
  own.

Several drop copy sessions may have the same scope, or overlapping scopes. Each receives its own copy, with its own
numbering. This serves redundancy, two copies of the same feed to two of the firm's machines, and different consumers,
the back office and the risk system.

### 6.2 How a report is matched to a scope

A report's comp id is its envelope's `sender_comp_id`: the comp id the gateway authenticated when the session logged
on, written on the order by the gateway and carried to the report by the matching engine and the sequencer. The drop
copy service decides which sessions receive the report from that alone. It never uses fields that the member fills in
itself, such as `Account (1)` or a party identifier: a member can put anything there, and a drop copy decided by them
would let one firm see another's reports.

The firm of each comp id comes from the same place the sequencer learns it for the firms' shares: the file
`db/export_credentials.py` writes from the database at the start of each day (`applications/sequencer/FirmShares.hpp`). A comp id
the file does not name belongs to no firm, and is copied only to a drop copy session that names it as a chosen comp
id.

### 6.3 Configuration

The drop copy sessions and their scopes are configuration, held in the environment file and not in the database.
Each is a `[[drop_copy_session]]` entry: the comp id its client logs on with, a list of firms and a list of comp ids,
at least one of which must name something. `scripts/deploy.py` writes them to `etc/drop_copy_gateway/drop_copy_sessions.toml`,
a `[[session]]` table for each, and stops the deployment if an entry has no comp id or names nothing. The drop copy
service reads the file at startup, named by `[scope] sessions_file` in its configuration, and refuses to start
without it; a file with no session gives a service with none. Adding or changing a session means a change to the
environment file and a deployment; a change during the day is not provided for.

What a drop copy session needs from the database is its comp id's credential, which the authentication service checks
at logon (section 6.4), and permission to use the drop copy service: its comp id is an ordinary row of the `comp_id`
table, with a password and a firm, and a row of `comp_id_gateway_permission` naming `drop_copy`, exported with the
members' credentials. The development environment has one session, `DROPCOPY1`, password
`stubpassword`, receiving firms TEST and APM; the comp id is in the database's test fixtures for its credential
alone.

### 6.4 Logon

A drop copy session logs on with a comp id and a password, which the drop copy service checks through the
authentication service, as the FIX gateway does for a trading session ([authentication service](authentication_service.md)).
The drop copy service refuses a Logon from any comp id that is not one of its sessions. Each comp id also has the
kinds of gateway it may log on to, held in the database's `comp_id_gateway_permission` table and sent with its
credential ([authentication service](authentication_service.md)). The drop copy service refuses a comp id whose kinds
do not include `drop_copy`, and the FIX and binary gateways refuse one whose kinds do not include `order`. A drop
copy session's comp id is given `drop_copy` alone, so it cannot log on to a gateway and place orders. Scenario 144 of
`ha_test.py` checks both refusals.

The publishers' topic ports stay inside the venue's network. Their subscription request (`TopicSubscribeRequest`)
carries no credentials, so a member must never be able to reach them; the drop copy service is the only way a member
reads the reports of more than one session.

## 7. A drop copy session that falls behind

Nothing is queued in memory for a drop copy session that does not keep up. Each session reads the topic for itself:
while its client is logged on, it has its own subscription, on a connection of its own to each publisher of the pair,
starting after the last record it has looked at. After the service has sent the client the reports of a page of
records, it stops reading that subscription's connections until the client's connection can take more. So a session
never has more than about a page waiting in the service, and a client that reads slowly slows only its own
subscription. The publisher keeps a slow subscriber's place as a position in its WAL, not as messages in memory.
While the client is not logged on, the session has no subscription, and is sent what it missed when it logs on again.

Each session's connections to the publishers are made to services named for the session
(`drop_copy_live_<n>_primary` and the like, and `drop_copy_resend_<n>_...` for a resend), because the reactor keeps one
connection, and connects it again after a loss, for each service name.

A session that falls behind is never disconnected. Eurex disconnects a drop copy client that does not keep up, and the
London Metal Exchange may, because a server that queues the messages waiting for a slow client must throw the queue
away before it runs out of memory. Here there is no queue: a session that falls behind costs nothing but its own
position, and disconnecting it would only make it log on again, still as far behind, and ask for a resend.

A session that is connected but far behind looks, from outside, the same as a healthy one, so the service reports it.
For each session it knows how many reports it is behind: the newest record number the publisher has, less the last
record number sent to the session. When that number goes above a limit set in the service's configuration, the service
writes one Quill record at Warning naming the session's comp id, how far behind it is and the limit; when the session
is back under the limit, one record at Info saying it has caught up. A session that stays behind all afternoon
therefore writes two records, not one for each report. Warning, not Critical, because a slow drop copy session is
almost always a fault on the firm's own machine, trading is unaffected, and the venue's operators have nothing of
their own to put right; the records are there when the firm asks why its copy is late. The service also offers a
Prometheus gauge for each session with the same number, so that a session drifting behind can be seen before it
reaches the limit. Prometheus is optional, so the Quill records are what can be relied on.

**Built.** Each `TopicPage` carries `newest_seq_no`, the newest record number in the publisher's WAL when it sent the
page, which `TopicSubscriberChannel::publisher_newest_seq_no()` keeps. After each page of a session's ordinary
subscription, the service takes that less the last record the session has looked at, which counts the records of every
topic, not only reports, so a session that is up to date can be a record or two behind while an order waits for its
report. The limit is `[falling_behind] limit_records` in the service's configuration, 10,000 in development. The gauge
is `drop_copy_session_records_behind`, its scope the session's comp id with any character other than a letter, a digit
or an underscore written as an underscore. A session whose client has gone is set to 0, and reported afresh if it logs on
still behind. A publisher that has appended nothing since it started knows its newest record only from what it has
read, so the figure is low until the venue next writes a record.

## 8. What the drop copy service can promise

- **Every report and refusal in the WAL for a comp id in the session's scope is sent to the session, once, in WAL
  order**, or sent again marked `PossResend` or `PossDupFlag` as section 5 says.
- **Not earlier than the member's own session.** The publisher serves a record once the sequencer has written it and
  sent it to its follower. The member's own session can receive its report sooner.
- **A report forwarded at the moment of a change of leader.** The sequencer sends an ordinary report to the member's
  gateway once the record of the order it answers is committed, without waiting for the report's own record
  (`SequencerThread.cpp`, the comment above the report's envelope). If the leader stops in between, the member can have
  a report whose record is not in the new leader's WAL. Whether the matching engine then sends the report again to the
  new leader, so that it reaches the WAL after all marked `PossResend`, is to be settled by a test before the drop copy
  service promises every report the member received. If it does not, that is a defect of the WAL, not of the drop copy
  service, and is to be recorded and fixed as such.

  What scenario 143 shows. The following sequencer keeps a copy of each report the engine sends it, and discards a copy
  only once a record written at least 100 milliseconds later shows the leader forwarded it
  ([change_of_sequencer_leader.md](../availability/change_of_sequencer_leader.md), section 4.4). When it takes the lead it
  forwards every copy it still holds, marked `PossResend`, and writes each to its WAL. In scenario 143 nothing was
  written after the first five acknowledgements before the leader was killed, so the new leader forwarded all five
  again and wrote them to its WAL a second time; the drop copy session was sent each a second time, marked
  `PossResend` (97) = Y, with the ExecID of its first copy. So a report the follower holds a copy of reaches the new
  leader's WAL. The case named above, where the member has a report whose record the new leader's WAL does not hold,
  is not forced by any test: scenario 143's reports were already in the WAL before the second copy was written.

## 9. Failure

| What fails | What happens |
|---|---|
| One drop copy gateway instance stops | Trading carries on. The sessions logged on to it are disconnected. Each can log on to the other instance at once, which sends it every report published before the logon marked `PossResend` (section 4.3). `launch.py` starts the stopped instance again. |
| A publisher stops | The service is served by the other publisher, once it has taken the lead and caught up with the leading sequencer (section 4.3). |
| Both publishers stop | The service waits. Drop copy sessions stay logged on and receive heartbeats, and nothing else, until a publisher returns. |
| The file of numbers is lost or damaged | The service does not start, and says why, at Critical, so that the record reaches syslog and an operator. Starting with numbering from 1 would send each client messages numbered below what it expects, which FIX requires it to treat as fatal; the operator decides, for each session, whether to reset its numbers with the client. |
| The sequencer changes leader | The publishers follow the new leader's WAL, and the session stays logged on. Reports the new leader forwards again are copied again, marked `PossResend`. See section 8, and `ha_test.py` scenario 143. |

## 10. What must change in the existing code

1. **The publishers keep the identity of each report. Built.** The matching engine publisher writes each record into
   its WAL as the sequencer's envelope, byte for byte, and `TopicRecord`
   (`libraries/pubsub_itc_fw/include/pubsub_itc_fw/topics.dsl`) carries the envelope's `sender_comp_id`, its
   `origin_gateway_id`, which names the gateway protocol, and its `poss_resend` mark. A subscriber built on
   `TopicSubscriberThread` receives them by overriding `on_topic_record`.
2. **Nothing changes for the refusals of a cancel.** The engine records each as a rejected execution report, which
   the `execution_reports` topic already carries (section 4.4); the drop copy service sends it as an
   `OrderCancelReject`, as the gateways do.
3. **The parser, the serialiser, the message types, the inbound sequence number checks and the encoder of execution
   reports are in a library**, `applications/fix_session`, that the FIX gateway and the drop copy service both link
   (section 4.1). **Built.** So is the SCRAM client proof both compute, in `fix_common/ScramClientProof.hpp`.
4. **Nothing changes in the FIX dictionary**: it already has `CopyMsgIndicator (797)` and `OnBehalfOfCompID (115)`.
   The encoder writes them for a drop copy message (section 5). **Built.**
5. **The database gains nothing for drop copy** beyond an ordinary comp id row for each session's credential (section
   6.3): which sessions exist is configuration, in the environment file.
6. **The environment files gain the drop copy gateway's two instances. Built** for development (`environments/dev.toml`
   and its `[drop_copy_gateway_a]` and `[drop_copy_gateway_b]` sections).
7. **The Java test client can log on as a drop copy session**, to either instance, from its session page. The
   session's messages are added to `BlotterStore`, so that the Messages page, which reads that store through
   `GET /api/messages` every second, shows the orders of the comp ids the session is configured for: for example an
   order placed by the Python FIX client appears on the page once the venue reports it as New, or refuses it. While
   the session is a drop copy session the page offers no order entry. **Built** ([FIX test client](fix_test_client.md)).

## 11. Later, each as an entry of its own in the bug list

- **The open orders on request.** A drop copy client that starts during the day needs to learn which orders are open
  without reading every report since the start of the day. The London Stock Exchange answers an Order Mass Status
  Request (AF) with an execution report for every open order; Eurex restates every active order at each logon. The
  matching engine holds the open orders; the drop copy service would have to ask it.
- **A sponsoring firm's control over its client.** At the London Stock Exchange a sponsoring firm can be made a
  "monitoring user", so that its client's orders are refused while the sponsor is not logged on to the drop copy
  (MIT205, section 3.2); at Euronext the sponsor's absence can suspend the client and remove its orders (Optiq drop
  copy specification, section 1.2). Either would put the drop copy service on the order path, because a gateway would
  have to know whether a sponsor is logged on before it accepts the client's order. That changes section 4.1's reason
  for a separate program, and needs a design of its own.
- **Trade capture reports**, from a separate post-trade service, once trades have an identifier that joins the two
  sides (section 4.4).
- **Showing an order before its outcome.** A drop copy shows an order once the venue has answered it. Showing it on
  arrival as well would need the `orders` topic too, merged with `execution_reports` into one stream in WAL order, and
  is not part of this design.

## 12. Order of work

1. The publisher keeps each report's identity, and `TopicRecord` carries it (section 10, item 1), with a test that a
   subscriber receives the comp id of each report.
2. Nothing (item 2): the refusals of a cancel are already on the `execution_reports` topic.
3. The parser, the serialiser, the message types and the inbound sequence number checks moved into a library, with
   the FIX gateway's tests unchanged and passing (item 3).
4. The drop copy service: one session, configured by comp ids, from the file of numbers to the resend; then firms
   as scope, from the exported file. **Built**, in `applications/drop_copy_gateway`. `scripts/ha_test.py` scenario 140 checks
   a session's copies, what it is sent after logging on again, and a resend from 1; firms as scope are checked by the
   service's unit tests.
5. The Java test client's drop copy session, logged on from its session page, so that an order placed by the Python
   FIX client can be seen on the Java client's page as soon as the service exists. **Built**.
6. The sessions' configuration: from the environment file's `[[drop_copy_session]]` entries, written out by
   `scripts/deploy.py` (section 6.3). **Built**. The database holds no list of drop copy sessions.
7. High availability scenarios: a drop copy session receiving every report under load; the drop copy service
   restarted during the day; a resend reaching back to the start of the day; a change of leader during the day
   (section 8). **Built**, as `scripts/ha_test.py` scenarios 141 to 143; the resend from the start of the day is
   scenario 140's resend from 1.
   - Scenario 141: the member sends 500 new orders without waiting for their answers. The session must be sent a copy
     of each acknowledgement, once, numbered one after another.
   - Scenario 142: the service is killed after five copies. The member's next three orders must be accepted while it is
     down. The service is started again, and the client, logging on and continuing its numbering, must be sent the
     three reports it missed, numbered on from its last copy.
   - Scenario 143: the leading sequencer is killed after five copies, the follower takes the lead, and the member, still
     logged on to its gateway, places five more orders. The session must be sent each of the ten acknowledgements once
     without a mark, with no gap in its numbering. Any report sent a second time must be marked `PossResend` or
     `PossDupFlag` and carry the ExecID of its first copy.
8. Each comp id's kinds of gateway, so that a drop copy session's comp id cannot log on to a gateway and place orders
   (section 6.4). **Built**: the drop copy service requires `drop_copy` and the FIX and binary gateways require
   `order`. `scripts/ha_test.py` scenario 144 checks that FIX gateway a refuses `DROPCOPY1`, that the drop copy service
   refuses a configured session whose comp id may use only the order gateways, and that each logs on where it is
   permitted.

---

Back to [the venue](../venue/README.md).

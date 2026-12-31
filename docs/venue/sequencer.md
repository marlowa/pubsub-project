# Sequencer Design

## Role

The sequencer puts every command the venue accepts into one order. It gives each order and cancel a
sequence number, writes it to its write-ahead log, sends it to the matching engine, and delivers the
engine's execution reports back to the member that placed the order. It is the one place every
gateway instance of every protocol reports to, so it also holds what the venue must remember about
each member session across a gateway's death: where the session is connected, how far its message
numbering has got, and which session placed each order.

Two sequencers run, a leader and a follower. Only the leader numbers commands and sends them to the
matching engine. The follower writes the leader's records into its own log, so the two logs are
identical, and it keeps the reports the engine sends, in case it has to take over. Which of the two
leads is decided by leases; see
[Deciding leadership by majority, with leases](../availability/majority_leases.md).

This document describes what the sequencer does with commands and reports. The ports, the
configuration and how to run it are in [Sequencer Application](sequencer_app.md). How leadership
changes hands, and what each side guarantees while it does, are in the documents under
[availability](../availability/README.md).

---

## A command from a gateway

A gateway sends each order and cancel to both sequencers, wrapped in a `WalRecord` envelope (PDU id
103). The envelope carries the command itself (a `NewOrderSingle` or `OrderCancelRequest`, left
encoded), the identity of the session that sent it (its comp id and gateway protocol, and the gateway
instance), its `ClOrdID`, and the time the gateway read it from the member.
`SequencerThread::on_framework_pdu_message()` decodes only the envelope; the command inside is never
decoded or copied.

What happens next depends on the sequencer's role.

**A follower discards it.** A follower writes its log only from its leader's records, so the gateway's
copy is thrown away before a number is taken.

**The leader**, in order:

1. **Checks the command against the log.** Every command is checked, with high availability on or
   off, against a table of the identity of every command in the log (comp id, protocol and
   `ClOrdID`), reserved for twice the venue's daily capacity for new orders (`[commands] most_new_orders_in_a_day`), an
   entry for each new order and one for its first cancel, and filled from
   the log in the background when the sequencer starts. A command the log does not hold goes on to
   step 2. One the log holds is not written again:
   - if its gateway marked it as sent again, because nothing answered it across a change of leader or
     after its connection to the sequencer was closed and opened again, it is answered: when the log
     holds a report answering it, that report is sent to the member again, marked as a possible
     repeat, and otherwise the matching engine answers it by the ordinary path
     ([Commands during a change of leader](../availability/commands_during_a_change_of_leader.md));
   - if not, the member has used the `ClOrdID` before today, and the leader refuses it: it sends the
     gateway `CommandRefused` on the connection the command came by, and the gateway rejects the
     command with reason 6, "ClOrdID already used today"
     ([One check against sequencing a command twice](../availability/one_check_against_sequencing_twice.md)).
2. **Numbers it and stamps it.** The envelope is given the next sequence number and the current wall
   clock time (`wall_time_ns`), and the leader's epoch. That one time is used wherever the time of
   sequencing is needed: it is written to the log, and it is the `TransactTime` the matching engine
   puts on the reports, so a report produced again from the log carries the same time as the first.
3. **Writes it to the log** (`append_envelope_to_wal`). What is written is the whole stamped
   envelope, so the record in the log, the record sent to the follower and the record sent to
   downstream subscribers are the same bytes.
4. **Remembers which session placed it**, under its sequence number. What is remembered is the
   session's identity, not the connection it arrived on, because by the time a report is ready the
   session may be connected somewhere else.
5. **Sends it to the matching engine, at once or after the follower holds it.**
   - With high availability off, it is sent at once.
   - With a follower connected and keeping up, the record is sent to the follower and the command is
     held until the follower acknowledges the record (`WalAck`). Only then is it sent to the engine,
     so the engine never acts on a command the follower does not hold. Up to 16,384 commands are held
     in memory (`[commands] orders_held_at_most`); beyond that they wait in the log and are sent from
     there, in order.
   - With no follower keeping up, the leader runs alone: it tells a voter that the follower may not
     lead, and holds commands until that statement is confirmed. See
     [A follower behind does not lead](../availability/a_follower_behind_does_not_lead.md). The leader
     decides the follower is not keeping up when the follower disconnects, when no acknowledgement
     has come for 100 milliseconds while commands are waiting, or when the store of held commands
     fills.
   - While no matching engine leads, the command is held, and sent to the engine that next leads,
     oldest first; that engine has caught up from the log before it leads (below). The sequencer
     logs a Warning every five seconds while it has no engine, not a line for each command. Once no
     engine has led for five seconds (`[recovery] orders_held_at_most_seconds`), it tells the gateways
     to refuse new orders until one leads; the orders already held stay held. If no engine could be
     trading within the longest recovery the venue does by itself, trading halts (see
     [When no matching engine can trade](#sequencer_absence)).
6. **Sends the record to the follower and to every downstream subscriber**, whether or not an engine
   took the command.

---

## A report from the matching engine

The engine sends each execution report to both sequencers, wrapped in a `WalRecord` envelope that
carries the sequence number of the command it answers and the identity of the session the order
belongs to.

**A follower keeps it** (`KeptReportStore`), in case it takes the lead before the leader has
forwarded it. The records the leader sends the follower say how far through the engine's reports
the leader has forwarded, and the follower discards what it holds up to that point.

**An engine that connects asks which report arrived last** (`ReportsReceivedQuery`), and sends every later one. Both instances answer, from what they have received, or from the WAL if they
have been started since (`ReportsFromEngines`). From then on a report still arriving on that engine's earlier connection is passed over, because the engine sends it again on the new one.

**The leader forwards it**, in `forward_report_from_engine()`:

1. **Finds the session.** Ordinarily the report's sequence number finds the session that placed the
   order. A report with no originating sequence number, such as the cancel of each order a
   `CancelBook` command removes from the book, which no member placed, or a report kept while this
   sequencer was following, is routed by the session identity on its envelope.
2. **Gives the report a sequence number of its own and writes it to the log**, sends it to the
   follower and streams it to downstream subscribers, as for a command. An order can have several
   reports, so they cannot share the order's number.
3. **Waits for the follower before releasing it** (`ReportForwarding`, which holds the reports waiting). A report is released to the
   gateway only once the follower has acknowledged the record of the order it answers, so a member is
   never told of an execution the follower does not know the order for. A report with no originating
   order waits instead for the acknowledgement of its own record. When no follower keeps up, the
   waiting reports are released once a voter has confirmed that the follower may not lead, together
   with the held commands.
4. **Sends it to wherever the session is connected now**, found from the session's identity at the
   moment of sending. A session connected nowhere has its report dropped, and the gateway asks for
   undelivered reports when the session binds again (below).

The report is marked as a possible repeat when the engine says it is one, and always when it is a
report the follower kept, because the new leader cannot know whether its predecessor forwarded it.
The gateway writes that mark as `PossResend`.

---

## Sessions

A session is a comp id and a gateway protocol together. The gateways tell the sequencers about each
session with these messages, sent on the order connection:

| Message | Meaning |
|---|---|
| `SessionBound` | The session has logged on at this gateway instance, on this connection. The sequencer answers with `SessionBoundAck`: how far the session's message numbering had got in each direction, and which of its outbound message numbers carried reports, so that a gateway that has never seen the session can carry on its numbering and answer a resend |
| `SessionUnbound` | The session has gone from this connection |
| `SessionSequenceUpdate` | How far the session's numbering has got. Never lowered, so a late update from the instance that has just lost the session cannot wind it backwards |
| `UndeliveredReportsRequest` | Send the reports produced while the session was connected nowhere; or, after a change of leader, carry on sending them after the one named |
| `SessionReplayRequest` | Send the session's reports from a point in its history, to answer a member's resend request; the reply ends with `SessionReplayComplete`. Only the leader answers; a sequencer that does not lead sends a `SessionReplayComplete` marked as declined, with no records |

See [Gateway High Availability](../availability/gateway_ha.md) and
[Session binding](../availability/session_binding.md).

The leader also tells every gateway whether the venue is accepting orders (`OrderAcceptance`), which
depends on whether a matching engine is reachable. Only the leader sends it. See
[Order acceptance](../availability/order_acceptance.md).

---

## The matching engine's catch-up

An engine catches up from the leader's log before it acts, whether it has just started or has just
been promoted. It sends `WalFollowRequest` with the position it has reached and a request number. The
leader's reading thread sends it `WalFollowStarted`, echoing the number, and then every command after that
position, up to the last one released, without holding up the sequencer's own thread, and the leader then
sends `WalFollowCaughtUp` saying where it stopped, how many records it sent and the request's number, so
the engine can check it received them all and tell this answer from an earlier one still on its way. A sequencer that does not lead
declines with `WalFollowDeclined`, and sends `WalLeaderChanged` when it takes the lead, so that the
engine asks again at once ([following_the_wal.md](../availability/following_the_wal.md)). See
[Matching Engine](matching_engine.md).

A new leader also asks the leading engine, with `EnginePositionQuery`, which commands it has
received, and sends it any command the log holds that the engine never got.

## When no matching engine can trade {#sequencer_absence}

R-0117: when no matching engine could trade for longer than the venue recovers by itself, trading
halts, the orders open at the time are cancelled, each member told, and the orders held meanwhile are
rejected. The rule is about the venue, not one engine, so the leading sequencer measures it, because it
routes orders only to the engine that leads and so knows when it has none to route to. About once a
second, and whenever it takes the lead, it notes whether it has an engine to route to
(`EngineAbsenceRule`, held by `EnginePresence`, which `EnginePresence::check_absence` asks).

The limit is `[recovery] automatic_recovery_limit_seconds` (10 seconds). In the same check, the
leading sequencer adds to the time it has had no engine how long the catch-up under way will still
take, worked out from how far its reading thread has sent the catch-up and how fast that moved over
the last second (`RecoveryLimitRule`). When the two together pass the limit, or the time so far alone
does, it writes three commands into the WAL, in order (`HaltAndVoidRequests::recovery_halt`):

- a `VoidCommands` naming the new orders it holds, which no engine has been sent, with the reason
  `HeldWhenTradingHalted`, so that the engine that next leads rejects each instead of applying it.
  The cancels it holds are carried out;
- a `CancelBook` with reason `RecoveryTooLong`, which cancels every order on the book, each reported
  to its member;
- a `TechnicalEvent` that halts trading, with reason `RecoveryTooLong`.

The three are held like the orders before them and sent to the engine that next leads. The sequencer
then tells the gateways it is not accepting orders, with the reason `RecoveryTooLong`, so that they
refuse new orders and cancels saying the venue is halted while it recovers. Once an engine leads again,
trading stays halted: the gateways are told so with the reason `Halted`, under which they refuse new
orders and pass cancels on, and a person lifts the halt (below). See
[voided_commands.md](../availability/voided_commands.md), section 5.3, and
[far_back_catch_up.md](../availability/far_back_catch_up.md), section 5. The halt is written once for
each absence, only by the leader, and never into an empty WAL.

### The trading day and its phases

Each sequencer is started for one trading day, given on its command line as `--trading-day YYYYMMDD`
(`sequencer <logfile> <config.toml> --trading-day 20261116`); it never works the day out from its
clock. The first record of the day's WAL is the `TechnicalEvent` that enters the start of day, and it
fixes the trading day of every later record (`WalRecord.trading_date`). The sequencer keeps the trading
day and the phase from the `TechnicalEvent` records in its WAL (`TradingPhaseState`), in the same three
ways as it keeps whether trading is halted.

**The venue accepts members' orders and cancels in pre-open and open only.** In any other phase the
leading sequencer refuses each one with `CommandRefused`, giving the reason, and both gateways answer
the member with the matching text. An order is given OrdRejReason 2, exchange closed; a cancel is
answered with an order cancel reject carrying the same text.

| When | Reason | What the member is told |
|---|---|---|
| the WAL holds no start of day yet | `TradingDayNotStarted` | "the trading day has not started" |
| start of day | `MarketNotOpen` | "the market is not open" |
| closed | `MarketClosed` | "the market is closed" |
| end of day | `TradingDayEnded` | "the trading day has ended" |

The refusal is decided from the phase in the sequencer's own WAL, whatever the gateway believed when
it passed the command on. Because members' commands are refused in the start of day, every record
before pre-open is one the sequencer wrote itself, which the rule for entering pre-open below depends
on. Nor, before the start of day, does the sequencer write anything of its own: no `SessionEnded`, no
halt and no void, because the start of day must be the first record. Outside pre-open and open, a
member's session ending writes no `SessionEnded`, and a cancel still pending for an earlier session is
not carried out: before pre-open the member has no order, and from the close on, the close has
cancelled every order still open.

**The close cancels every order still open.** Each matching engine, applying the `TechnicalEvent` that
enters closed, cancels every order on its book and sends a report of each to the member that placed it
([matching_engine.md](matching_engine.md)). Each report answers the close: the sequencer finds no
member's session under the close's sequence number, so it routes the report by the session on its
envelope, and writes it into the WAL with the close's sequence number as `answers_seq_no`. A reader of
the WAL, and a replay, can so tell the close's cancels from a member's.

An operator, or the procedure that starts the venue, moves the venue from one phase to the next with
`scripts/trading_phase.py`, which sends a `TradingPhaseRequest` (168) to both sequencers over each one's
listener for operators, as `operator_halt.py` does. Only the leader acts, and it answers every request
from its current state with a `TradingPhaseAnswer` (169), so a request sent again does no harm. The
phases are entered one at a time, in the order start of day, pre-open, open, closed and end of day:

- **Start of day** is written only for the day the sequencer was started for, and only on a WAL that
  holds no record. A WAL that holds records but no start of day belongs to no trading day, and must be
  archived. The request carries the day's schedule, which is written straight after it as a
  `TradingSchedule` record; see "The day's schedule" below.
- **Pre-open** is written only from the start of day, and only once the leading matching engine has
  said, in answer to an `EnginePositionQuery`, that it has acted on the start of day. Until then the
  answer is `NotReady`, the engine is asked, and the request is sent again.
- **Open** and **closed** are written from the phase before each, with no further condition.
- **End of day** is written only from closed, and only once every report the close produced is in the
  WAL, so that no order record follows the end of day. The engine's answer to `EnginePositionQuery`
  must show the close applied; it must also show no report held unsent, and the latest report in the
  WAL must be at or after the last one the engine says it sent. The answer travels on the sequencer's
  connection for orders and the reports on the engine's connections for reports, so the answer can
  arrive first. The engine numbers its reports under its epoch, every report record in the WAL carries
  that number, and so every sequencer knows the latest from its own WAL. Until then the answer is
  `NotReady`, the engine is asked again, and the request is sent again. Pre-open is checked the same way,
  although nothing before pre-open produces a report.
- A request for the phase the venue is in, or one it has passed, writes nothing and says so. A phase
  further ahead than the next is refused as `NotNext`.
- A change of phase carries whether trading is halted, so a halt continues into the next phase. The
  phase moves on while trading is halted, except while it is halted because a matching engine cannot
  account for the orders the venue holds: then every request to move on is answered `NotReady` until a
  person has resolved the halt.

`devenv.py start`, `ha_test.py`, `perf_run.py` and `callgrind_run.py` start the day once the venue is
up (`scripts/trading_phase.py start-day`, through `operator_requests.start_trading_day`), asking for the
start of day with no schedule, then pre-open and open in turn. The design is
[trading_day_plan.md](trading_day_plan.md).

#### The day's schedule

The start-of-day request carries the day's schedule: for each phase from pre-open on, the earliest moment, in
nanoseconds since 1970 UTC, at which to enter it, or 0 for as soon as its conditions hold. The entries name
consecutive phases in order, and the times that are not 0 never decrease; a schedule that breaks either rule is
refused as `ScheduleRefused`, and nothing is written. The schedule may stop at any phase, and every phase after
its last entry is entered only on request. An empty schedule is a day run by hand.

The leading sequencer writes the schedule as a `TradingSchedule` record (231) straight after the start of day.
It is a record of the sequencer's own, as `SessionEnded` is, not a command: no matching engine applies it. If
the leader stopped between the two records, the request sent again writes the schedule alone. Every sequencer
keeps the latest `TradingSchedule` in its WAL (`TradingScheduleState`), in the same three ways as it keeps the
phase, so a new leader knows the times.

Once a second, on the timer that carries out cancels on disconnect, the leading sequencer looks up the time the
schedule gives the phase after the current one. When that time has come by its clock, it enters the phase
exactly as a request would, with the same conditions, giving the reason `Scheduled`. If a condition does not
hold, nothing is written, the reason is logged at Warning once, and the next check tries again. When the time
is no more than one check away and the phase waits on the matching engine, the engine is asked how far it has
got then, so that pre-open and the end of day are entered at the check their time comes. A new leader runs the
check as soon as it leads. A change is written only from the phase before it, so a check repeated, a request in
the same second, or a change of leader leaves one record.

An operator replaces the times that remain with `scripts/trading_phase.py schedule --schedule FILE`, which sends
a `TradingScheduleRequest` (232), answered with a `TradingScheduleAnswer` (233). The new schedule must start at
the phase after the one the venue is in; one that names a phase the venue has entered or passed is refused. It
is written as a new `TradingSchedule`, which replaces the one before it from its position in the WAL onwards.

The procedure that ends the trading day, `scripts/trading_day.py end`, asks for the trading state with a
`TradingStateQuery` (234), which writes nothing. The leading sequencer answers with a `TradingPhaseAnswer` whose
outcome is `StateOnly`, giving the trading day, the phase and whether trading is halted; one that does not lead
answers `NotLeader`, with the state its WAL holds. A question is logged at Info, not Warning, because it changes
nothing.

### Whether trading is halted, and the operator's halt and lift

The sequencer keeps whether trading is halted from the `TechnicalEvent` records in its WAL
(`TradingHaltState`), in the same three ways as it keeps the voids: as the replicated WAL reads the
whole WAL when it opens, as it writes records as leader, and as it writes its leader's records as
follower. The latest `TechnicalEvent` says whether trading is halted. With each one it keeps the last
member's new order or cancel written before it. While trading is halted, the leading sequencer tells
the gateways so with `OrderAcceptance`, whether or not an engine leads:

| What the sequencer knows | Reason sent | What the gateways do |
|---|---|---|
| halted for the recovery limit, and no engine leads | `RecoveryTooLong` | refuse new orders and cancels |
| halted, and no engine has led for longer than orders are held | `NoMatchingEngine` | refuse new orders and cancels |
| halted otherwise | `Halted` | refuse new orders, saying the venue is halted, and pass cancels on, which the engine carries out while halted |
| not halted, and no engine has led for longer than orders are held | `NoMatchingEngine` | refuse new orders and cancels |
| not halted otherwise | `Accepting` | pass everything on |

A gateway refusing a new order because trading is halted gives OrdRejReason 2, exchange closed, as the
matching engine does when it refuses one for the same reason.

An operator halts trading, or lifts a halt, with `scripts/operator_halt.py`, which sends an
`OperatorHaltRequest` to both sequencers over each one's listener for operators (`[operator]`). The
listener accepts only TLS, and only a client presenting a certificate signed by the operator's
certificate authority (`tls_ca_path`); deployment makes the authority, each listener's certificate and
the operator's certificate (`[operator_certificates]` in the environment file). Only the leader acts:

- **To halt**, it writes a `TechnicalEvent` that halts trading, with the reason `DeclaredByOperator`,
  and cancels nothing: an operator's halt keeps the book. If trading is halted already, it writes
  nothing and says so.
- **To lift**, it writes a `TechnicalEvent` that does not halt, with the reason `LiftedByOperator`,
  only if a matching engine leads and the WAL holds a report answering the last member's command
  before the halt. The engine sends every report of a command before it applies the next, so that
  report means every order and cancel the venue held has been answered, and every member has been sent
  its rejections and its cancels. Otherwise it declines, saying why (`NoEngineLeads` or
  `ReportsOutstanding`), and the operator asks again.

Before the start of day, the leader answers `TradingDayNotStarted` and writes nothing. A halt carries
the phase the venue is in. A follower answers `NotLeader`. Every request is answered with an
`OperatorHaltAnswer`, saying what was written or why nothing was, and logged at Warning with the operator's name. See
[voided_commands.md](../availability/voided_commands.md), section 6.

When the whole venue was down, the sequencer measures at start-up from the last time it knew of an
engine it routed to, which it writes about once a second into `engine_routed_at`, a file of eight
bytes in the WAL's directory (`EngineRoutedStamp`), and from no earlier than the first record in the
WAL. Both instances write it, since engines announce their role to both. When this instance is told
another leads, the venue was not down as a whole, and what it measured at start-up is dropped. See
[deterministic_matching_engine.md](../availability/deterministic_matching_engine.md), section 4.2.

---

## Downstream subscribers

Other components follow the log over the sequencer's subscriber listener (`[wal_subscriber]`).
The matching engine publishers do so today, in the same way as the matching engine and with the same
messages. A publisher connects to both sequencers and sends each `WalFollowRequest`, naming the last
record it holds and asking for new records too. A sequencer that does not lead declines with
`WalFollowDeclined`, and sends `WalLeaderChanged` if it takes the lead, so that the publisher asks it
again. The leading sequencer's reading thread sends the publisher every record after its position, up
to the last record committed, and the sequencer then sends `WalFollowCaughtUp`, saying how many records
were sent. From then on the sequencer's own thread sends the publisher each record as it is committed
(`WalHandedOverFollowers`), from a copy of the record it kept in memory when it wrote it, and reads the
record back from the log only when there was no room to keep the copy
([publishers_sent_from_memory.md](../availability/publishers_sent_from_memory.md)). A matching engine that
follows the log is sent records in the same way once it has been caught up. So a publisher is sent
only records the venue's record holds, once each and in order, and nothing a leader wrote but never had
committed. A publisher writes into its own log only the record after the last it holds; it sends no
acknowledgement. See [following_the_wal.md](../availability/following_the_wal.md), section 4.3,
[Topology](../framework/topology.md) and the documents under [pubsub](../pubsub/README.md).

---

## The log

The log is the framework's write-ahead log (`Wal`, `WalWriter` and `WalReader` in
`libraries/pubsub_itc_fw`): a series of memory-mapped segment files, `wal_NNNNNN.log`, each 4 MiB
(`[wal] segment_size`). Each entry is:

```
[ header (24 bytes) | payload | CRC-32C (4 bytes) ]

header:  magic 0xFEEDFACE (4) | payload_size (4) | record_id (8) | filler (8)
payload: wall_time_ns (8) | leader_epoch (4) | pdu_id (2) | PDU payload
```

`record_id` is the sequence number. `leader_epoch` is the epoch of the leadership that numbered the
record, which the table of epochs is built from when the log is opened. For the sequencer, `pdu_id` is
always that of `WalRecord`, and the PDU payload is the encoded envelope. The CRC-32C covers the header and the payload. Nothing calls
`fsync` on each write: the operating system writes the mapped pages to disk in the background, which
survives the death of the process but not of the machine. The copy in the follower's log is what
survives the loss of a machine.

The sequencer writes no snapshot of its log: a restarted sequencer reads the whole log, because the
table of epochs needs every record's epoch and the check for a gap needs every record's number
([BUG-0121](../bug_list.md#bug_0121)). The log keeps all of its history: it is never trimmed during the day
([wal.md](../durability/wal.md), "Retention and truncation"). See
[The write-ahead log](../durability/wal.md) and [WAL and High Availability](../availability/wal_and_ha.md).

**The log is the library's replicated WAL** (`ReplicatedWal`, described in
[replicated_wal_in_the_library.md](../availability/replicated_wal_in_the_library.md)). It decides which
sequencer leads, numbers and writes each record on the leader, sends it to the follower, and counts it
as committed once the follower has acknowledged it, or, with no follower keeping up, once a voter has
confirmed that the follower may not lead. The sequencer gives it each order and report to write, holds
each order until its record is committed, and forwards each report once the record it depends on is.

**One thread writes the log, on the leader and the follower alike** (principle F1 in
[design_principles.md](../design_principles.md)): the sequencer's, which owns the replicated WAL. On the
follower, each record the leader sends arrives on that thread as an ordinary message. The replicated
WAL writes it if it is the next record the log needs, and acknowledges it; the sequencer is told, and
notes the command the record holds and the position of forwarded reports it carries. A record the log
already holds is not written again, and one that would leave a gap stops the writing until the follower
has asked its leader again where their logs agree ([follower_log_repair.md](../availability/follower_log_repair.md)).

**A thread of its own reads the log for the components that follow it** (principle F4): the follower
sequencer when it rejoins, a matching engine when it starts or is promoted, and the matching engine
publishers. Each is served by the leader's reading thread (`WalReadingThread`), so that the thread that
sequences orders does not stop while records are read
([following_the_wal.md](../availability/following_the_wal.md)). The sequencer's own thread still reads the
WAL in a few named cases: resends and requests for undelivered reports
([BUG-0113](../bug_list.md#bug_0113)); the duplicate check ([BUG-0122](../bug_list.md#bug_0122)); records
read back, once each, for publishers already caught up ([BUG-0171](../bug_list.md#bug_0171)); and orders counted as deferred
while no matching engine is connected ([BUG-0174](../bug_list.md#bug_0174)). Check 30 of
`scripts/check_standards.py` fails the build on any other read of the log in the sequencer; its table,
`_PERMITTED_WAL_READS`, lists each of these with its reason.

---

## How the code is divided

`SequencerThread` holds the sequencer's connections and timers, decodes each message, writes records into the WAL,
and hands each event to the part it belongs to. Each part is a class that owns the state of one job, runs on the
sequencer's one thread, and asks for what it cannot do itself through an interface the thread implements, so that it
can be tested on its own with a recording stand-in for the thread. Every part's Quill log lines begin with its name.

| Part | Its job |
|------|---------|
| `VenueStateFromTheWal` | The facts the sequencer reads from the WAL: whether trading is halted, the highest command a report answers, the voids, and the trading date |
| `MemberSessions` | Where each member session is connected, how far its numbering has got, and which session placed each order |
| `ReportForwarding` | Sending each report from the matching engine to its gateway once its record is committed, and holding it while the session or the gateway's connection is not there |
| `KeptReports` | The reports a follower keeps in case it takes the lead, and when each is no longer needed |
| `OrderRelease` | Holding each order until it may be sent to the leading matching engine, pausing reading from the gateways while too many wait, and the wait after taking the lead for the engine to say how far it has got |
| `EnginePresence` | Whether a matching engine takes orders, what the gateways are told about taking orders, the limit on the recovery the venue does by itself, and the engine that said it leads |
| `CommandChecks` | The check of each command against those already in the WAL: a ClOrdID used again is refused, and a command sent again is answered from the WAL |
| `HaltAndVoidRequests` | The requests to halt trading or lift the halt, a matching engine's requests to halt or to void the command it died applying, and the halt written when the venue cannot recover by itself |
| `ServingWalFollowers` | What this instance does for those that follow its WAL: the follower sequencer's catch-up, the publishers, and the matching engines caught up to lead or to follow |

What each part holds, and the decisions it makes, are set out in sections 6.7 to 6.16 of
[Dividing the sequencer and the matching engine into parts](dividing_the_sequencer_and_matching_engine.md).

---

## See Also

- [Sequencer Application](sequencer_app.md) — ports, configuration, startup
- [WAL and High Availability](../availability/wal_and_ha.md) — the commit and replication rules, and failover
- [Change of sequencer leader](../availability/change_of_sequencer_leader.md) — what a new leader does
- [Follower log repair](../availability/follower_log_repair.md) — bringing a rejoining follower's log into agreement with its leader's
- [Socket Communications](../framework/socket_comms.md) — how messages reach the sequencer's thread

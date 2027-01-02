# Matching Engine {#matching_engine}

## Role

The matching engine receives sequenced orders and cancels from the leading sequencer, keeps the
book of open orders, and sends an execution report for each command back to the sequencers, which
deliver it to the member that placed the order.

**It does not match.** An order the engine accepts rests on the book until its member cancels it,
or until a failover or a halt cancels it (below). No order is ever filled, partly filled or
expired, and there is no price-time priority. What the engine does implement is everything around
matching that the venue depends on: the book survives the engine's death, a second instance keeps a
copy of it, leadership passes between the two instances safely, and every member is told what
became of each of its orders.

## Orders and cancels

The sequencer sends each command wrapped in a `WalRecord` envelope (PDU id 103), whose `pdu_id`
field says what is inside: a `NewOrderSingle` (1000) or an `OrderCancelRequest` (1001). The envelope
also carries the identity of the session that placed the command (its comp id and gateway protocol),
the time the sequencer sequenced it, and the time the gateway read it from the member.
`MatchingEngineThread::on_framework_pdu_message()` unwraps the envelope and hands the command to
`MatchingEngineStateMachine`, which applies it (`apply_new_order` or `apply_cancel`).

An order is identified on the book by its session and its `ClOrdID` together (`OrderKey`), so two
members, or the same comp id through the two gateway protocols, can use the same `ClOrdID` without
colliding.

### A new order

In order, the engine:

1. **Refuses an order whose sequence number is lower than one it has already handled**, which would
   mean the sequencer had sent the venue's commands out of order.
2. **Refuses an order whose `ClOrdID` is longer than 64 bytes** (`fix_order_limits::max_cl_ord_id_length`).
   Both gateways refuse these already; the engine checks again because the book's key is that size.
3. **Refuses every order while trading is halted**, with OrdRejReason Exchange closed and the text
   "trading is halted". This reply is how a member trading at the time learns of the halt.
4. **Refuses an order whose `ClOrdID` is already open on the book for the same session**, with
   OrdRejReason Duplicate order.
5. **Refuses an order when the book is full**, with OrdRejReason Other and the text "the venue is
   holding as many open orders as it can". The book has a fixed number of records
   (`[order_book] region_capacity`: two million in the development environment, and one hundred
   million in the others), and it is never grown on the engine's thread.
6. **Otherwise accepts it**: the order is written to the book, and the member is sent an execution report with ExecType and OrdStatus New,
   LeavesQty equal to OrderQty, and CumQty 0. The report carries every field the order message has, with the value the
   member sent, including those the engine does not act on, such as `Account`, `StopPx` and `ExecInst`. The exception is
   `TransactTime`, which on a report is the venue's own time. The member can check from it the order the venue holds (R-0238), and the
   recorder of the venue's orders, which sees only the report, can publish the whole order (R-0237).

Every refusal is an execution report with ExecType and OrdStatus Rejected and OrderID "NONE".

### A cancel

The engine looks for the order named by `OrigClOrdID` under the same session. If it is open, the
engine compares the cancel's Symbol and Side with the order's. If either differs, it refuses the cancel and leaves the order open: the
rejected execution report gives the order's `OrderID` and its status, OrdRejReason Other, and text such as "Side differs from the
order's. The order is unchanged" (R-0236). The member may then send another cancel for the order
([another_cancel_after_a_refusal.md](../availability/another_cancel_after_a_refusal.md)). If both agree, the engine removes the order from the book and reports it with
ExecType and OrdStatus Canceled. If it is not open, the engine sends a rejected execution report with
OrdRejReason Unknown order. The gateways turn that report into an `OrderCancelReject` for the member;
see [fix_order_gateway.md](fix_order_gateway.md) and [binary_order_gateway.md](binary_order_gateway.md).

### Identifiers and times

`OrderID` and `ExecID` are made from positions in the sequencer's WAL. An order is named by the
sequence number of the new order that placed it, and a report by the sequence number of the command
that caused it and its place among that command's reports. The two numbers are scrambled with FF1,
with keys derived from a secret both engines hold and the trading date the sequencer writes on each
command, and written as a letter and 16 hexadecimal digits: `O` for an `OrderID`, `E` for an
`ExecID`, for example `E3F9A0C21D4B7E605`. So every engine that applies the same commands names
every report the same, whether it applied them live or while catching up, however often it has
restarted; identifiers are unique for the day; and a member cannot read the venue's sequence numbers
from them. `identifier_to_position` turns one back for support staff. See
[deterministic_matching_engine.md](../availability/deterministic_matching_engine.md), section 3.

`TransactTime` on every report is the time the sequencer sequenced the command, carried in the
envelope, so a report produced again during a catch-up carries the same time as the original. A
command whose envelope carries no time, or no trading date, is a defect in the sequencer: the engine
refuses it, logs the refusal at Error, and writes on the refusal the time the command carried, zero
where it carried none.

### Where the reports go

Each report is wrapped in a `WalRecord` envelope that carries the sequence number of the command it
answers and the identity of the session that placed the order. It is sent to both sequencers' report
listeners: the primary's on port 11021 and the secondary's on port 11022. The leading sequencer
delivers it to wherever that session is connected when the report arrives; see
[Sequencer Application](sequencer_app.md) and [Gateway High Availability](../availability/gateway_ha.md).

A report produced while the engine has no connection to either sequencer is held, and sent when a
connection is established, because the order it reports is in the sequencer's log and on the book,
and the member must be told.

## The book survives the process

The book is a memory-mapped file of fixed-size records (`[order_book] region_path`), and there is one
copy of each order, in that file (`OrderBook`). The engine writes an order's record, then sends the
report, then records in the file that it is current up to that command's sequence number. A death
before that last step leaves the change above the recorded position: a restart ignores it, and the
sequencer sends the command again. See
[Open order checkpoint](../durability/open_order_checkpoint.md).

On starting, an engine that finds the file reads back every order at or below the recorded position.
It then asks the leading sequencer for everything after that position, and applies it (the
catch-up, below). An engine that finds no file holds nothing and never did: it has no position, and
it is placed at the sequencer's current position without a catch-up. An order the sequencer had taken
and no engine had yet applied is not recovered by an engine that starts that way, and both sides log
it.

**A long absence cancels everything.** When no engine could be trading within the longest recovery the
venue does by itself, the leading sequencer writes three commands into the WAL: a `VoidCommands` naming
the orders it held meanwhile, a `CancelBook`, and a `TechnicalEvent` that halts trading. Every engine
that applies them rejects each held order, cancels every order on the book, reports each to its member,
and halts (R-0117). Those orders were priced for a market that moved while their members could not
cancel them. The engine does not measure the absence itself, so an engine
that was down while the other traded cancels nothing. See [Sequencer](sequencer.md#sequencer_absence).

**A file that cannot be used is rebuilt from the WAL.** A file that is damaged, or was written by a
different build, is moved aside and kept, and a new one started (R-0102). The engine asks the leading
sequencer for every record from the first, and where the WAL reaches the first command of the trading
day, the book it rebuilds is exactly the venue's: it keeps it, cancels nothing, and says at Error that
it rebuilt its record (R-0123). The WAL is never trimmed, so it always reaches that far. An engine sent
a WAL that starts later says at Critical that the sequencer has lost records of the day, and stops.

**Whether trading is halted is kept in the file** with the orders, beside the recorded position, so
an engine that restarts after a halt is still halted. It is set and cleared by commands: a `CancelBook`
that asks to halt and cancels an order, and a `TechnicalEvent`, which says whether trading is halted.
While halted, the engine refuses every new order, in the reply to that order, and still carries out
every cancel. Both engines apply the same commands from the WAL, so an engine that follows halts and
lifts the halt at the same commands as the engine that leads.

**The close cancels every order still open.** A `TechnicalEvent` in the closed phase cancels every order
on the book, in the order they were placed, and reports each to the member that placed it, with the
time the sequencer recorded for the close. Each report answers the close: it is sent with the close's
sequence number, and its ExecID is made from that number and the report's place, as for `CancelBook`.
The first such event is the close itself; a later one, such as a halt declared after the close, finds
the book empty, because the sequencer accepts no member's command after the close. The close cancels
whether or not trading is halted. An engine that follows applies the close from the WAL and compares
its reports with the leader's, as for any command. The engine does not otherwise act on the phase: the
sequencer refuses what a phase does not allow, and the engine treats pre-open like open, because it
does no matching ([trading_day_plan.md](trading_day_plan.md)).

**No report is lost when a connection for reports closes.** The engine keeps its most recent 100,000 reports, up to `[order_book] reports_kept_bytes` of them (160 MB in the files supplied), each with its number (`NumberedReports`). When it connects to a sequencer it first asks
which report arrived last (`ReportsReceivedQuery`), and sends each later one, in order, before any new one. The sequencer takes nothing more from the earlier connection once it has answered (`ReportsFromEngines`), so no report
is taken twice. A report the engine can no longer send, because later ones have taken its place, is said at Error if the sequencer leads.

**The engine says how far it has sent its reports.** Its answer to `EnginePositionQuery` gives the
highest command it has acted on, and also the epoch and number of the last report it sent and how many
it holds unsent. The sequencer uses them before writing the end of day, to know that every report the
close produced is in its WAL, because the answer and the reports travel on different connections.

## High availability

With high availability on, two instances run: `matching_engine` (the primary, instance 1) and
`matching_engine_secondary` (instance 2).

- **Both instances start alike**, whichever is configured as primary: in the unknown role, neither
  leading nor following. Each catches up from the sequencer's log when the first sequencer connects,
  and says it leads or follows only once a lease settles which.
- **Leadership is decided by leases.** An instance leads only while a majority of itself, its peer
  and the arbiter pool has granted it a lease; see
  [Deciding leadership by majority, with leases](../availability/majority_leases.md). A sequencer sends
  orders only to the instance that leads (`EngineOrderRouting`).
- **The instance that does not lead follows the sequencer's log.** It asks the leading sequencer to
  catch it up and to go on sending it every committed record, and applies every command as the leader
  does, so its book is the leader's after the same record. It checks that the records' numbers run on
  with none missing, and asks again if not. It sends no reports: it keeps each until the log holds the
  leader's report of the same command, and when it takes the lead it sends those the log lacks, each
  marked `PossResend`. See
  [Both matching engines apply the WAL](../availability/both_engines_apply_the_wal.md).
- **The two instances are linked** (`[peer]`, ports 11025 and 11026 in the development environment):
  the link carries three kinds of message. The first is the requests for a lease and the grants that
  answer them. The second is each engine's region capacity and a fingerprint of its secret for
  identifiers, so that each engine can check that the other's settings are the same as its own. The
  third is used only at start-up: an engine whose previous process died while applying a command asks
  the other engine whether that engine applied the command (`DiedApplyingCheck`, below). Neither
  engine sends the other its role. Which instance leads is decided by leases, and each engine tells
  only the sequencers which role it has.
- **Every engine catches up before it acts**, whether it has just been promoted or has just started.
  It sends the sequencers the position it has reached (`WalFollowRequest`), and the leading sequencer
  sends every command after it, then says where it stopped and how many records it sent
  (`WalFollowCaughtUp`). A sequencer that does not lead declines (`WalFollowDeclined`) and says when it
  takes the lead (`WalLeaderChanged`), and the engine then asks again.
  The engine checks that it received them all before it acts. Each command applied during a catch-up
  is reported to the member that placed it, marked `PossResend`, because the engine cannot tell a
  command an earlier engine already reported from one no engine ever saw. This is what recovers an
  order the sequencer took while no engine was running
  ([BUG-0064](../bug_list.md#bug_0064)).
- **A promotion keeps every order.** The promoted engine followed the log, so an order open before the
  promotion is still open after it and can be cancelled by its member (R-0073).
- **When the book file could not be used**, the engine rebuilds its book from the sequencer's log,
  from the first command of the trading day. The engine is deterministic, so that book is exactly the
  venue's: it keeps it, cancels nothing, and says at Error that it rebuilt its record (R-0123). The
  log is never trimmed, so it always reaches back to the first command; an engine sent one that does
  not says so at Critical and stops, rather than trade on a book that is not the venue's.

A halt stays until a person lifts it with `scripts/operator_halt.py`, and an operator may also declare
one, which cancels nothing. While halted, the engine refuses new orders, with OrdRejReason exchange
closed, and carries out cancels. It reports `Halted` on the test event channel when it applies a halt,
with the reason, and `HaltLifted` when it applies the lift. See
[voided_commands.md](../availability/voided_commands.md), section 6, and
[Trading phases](trading_phases.md).

`ha_test.py` scenario 16 kills the primary engine and checks that the secondary takes over.

## Configuration

`matching_engine_primary.toml` and `matching_engine_secondary.toml`. Ports in the development
environment, primary first:

| Section and key | Purpose |
|---|---|
| `[network] listen_port` | Where the sequencers connect to send commands: 11020 and 11023 |
| `[sequencer_execution_report] host`, `port` | The primary sequencer's report listener, 11021 |
| `[sequencer_execution_report_secondary] host`, `port` | The secondary sequencer's report listener, 11022 |
| `[ha] enabled`, `role` | The venue-wide high availability switch, and which instance this is |
| `[peer] listen_port`, `port` | The link between the two instances: each listens on one and connects to the other's (11025 and 11026) |
| `[ha_instance] instance_id`, `epoch_state_file` | This instance's number, and the file holding the highest leadership epoch it has seen |
| `[arbiter_primary]`, `[arbiter_secondary]` | The arbiters, 11200 and 11201 |
| `[lease]` | The lease period, the allowance for clock drift, and how often a lease is renewed, shared by every component that takes part in leases |
| `[ha_timing] catch_up_retry_seconds` | How long to wait before asking for a catch-up again when no answer came, 15 seconds |
| `[order_book] region_path`, `region_capacity` | The book's file, and the most orders it can hold |
| `[identifiers] secret_file` | The file holding the secret from which the keys for `OrderID` and `ExecID` are derived; both engines of a pair must hold the same secret |
| `[order_book] initial_capacity`, `growth_report_threshold_bytes` | The size reserved for the map from order identity to record, and when its growth is reported |
| `[order_book] reports_kept_bytes` | How many bytes of its most recent reports the engine keeps, in each of the four places it keeps them: 160 MB ([reports_kept_in_the_region.md](../availability/reports_kept_in_the_region.md)) |
| `[order_book] reports_waiting_bytes_maximum` | The engine takes no more commands while this many bytes of reports may still be waiting to be written to the sequencer: 16 MB ([pacing_the_engines_reports.md](../availability/pacing_the_engines_reports.md)) |
| `[reactor] connection_waiting_sends_maximum`, `connection_waiting_bytes_maximum` | A connection with this much waiting to be written is closed, because its peer is not reading: 65,536 sends, or 96 MB |
| `[event_queue_pool]`, `[command_queue_pool]` | The pools the reactor's queues take their entries from |
| `[reactor]`, `[logging]`, `[metrics]` | CPU pinning and waiting, log levels, and the Prometheus endpoint |

## Replaying a WAL to debug the engine

A sequencer's WAL holds every command the venue accepted, in order, and every report the engine that led sent back. The
engine is deterministic: given the same commands in the same order, it produces the same reports. So a copy of the
WAL from a production day is enough to reproduce, offline, what the engine did that day.

`bin/wal_replay_check` does this. It reads the WAL, applies every command to a fresh `MatchingEngineStateMachine`,
and compares each report it produces with the first copy of that report in the WAL, field by field. The first command
whose reports differ is named:

```
wal_replay_check --wal <WAL directory> --region-capacity <records> --secret-file <file> --work-dir <directory>
```

`--region-capacity` and `--secret-file` must be those of the engines that led, because both change what the engine
produces. Give it a copy of the WAL directory rather than production's own. How it works, and what it does not
compare, are in [deterministic_matching_engine.md](../availability/deterministic_matching_engine.md), section 7.
`ha_test.py` runs it after every scenario that passes.

## How the code is divided

`MatchingEngineThread` holds the engine's connections and timers, decodes each message, and hands each event to the
part it belongs to. `MatchingEngineStateMachine` applies each command to the book. The other parts are classes in the
same way as the sequencer's: each owns the state of one job, runs on the engine's one thread, asks for what it cannot
do itself through an interface the thread implements, and is tested on its own. Every part's Quill log lines begin
with its name.

| Part | Its job |
|------|---------|
| `EngineRole` | The engine's role, held as one situation: not yet known, being caught up and for what (to become current, to lead, or to follow again), following, or leading; and whether it has refused to lead because its reports differ from the leader's |
| `EngineCatchUp` | Asking the leading sequencer to catch the engine up, and checking that it was sent every record it was told of |
| `EngineReportSending` | The engine's two connections for reports, the reports held while it does not yet know whether it serves, their numbering, and sending again what a sequencer did not receive |
| `FollowerReportComparison` | Comparing the reports of the commands a following engine applies with the reports the WAL holds from the leader |
| `DiedApplyingCheck` | A command the previous process died applying, found at start-up: the peer engine is asked whether it applied it, and if not the sequencers are asked to void it |
| `PeerSettingsCheck` | Whether the peer engine has the same region capacity and the same secret for identifiers; while they differ, the engine that leads says its peer may not lead |

What each part holds, and the decisions it makes, are set out in sections 6.1 to 6.6 of
[Dividing the sequencer and the matching engine into parts](dividing_the_sequencer_and_matching_engine.md).

## See Also

- [Both matching engines apply the WAL](../availability/both_engines_apply_the_wal.md) — how the follower follows the log, and what a promotion does
- [WAL and High Availability](../availability/wal_and_ha.md) — the sequencer pair and the log
- [Open order checkpoint](../durability/open_order_checkpoint.md) — the book's file, and recovery from it
- [Sequencer Application](sequencer_app.md) — the sequencer that feeds the engine and delivers its reports
- [Trading phases](trading_phases.md) — halting and lifting a halt

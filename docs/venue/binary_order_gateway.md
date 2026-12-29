# Binary Gateway {#binary_order_gateway}

## Role

The binary order gateway is the FIX order gateway's peer: same sequencers, same matching engine, same
book, a different client protocol. Where the FIX order gateway speaks ASCII FIX 5.0 SP2, this one
speaks the internal PDU protocol directly -- clients send the very `NewOrderSingle` the
pipeline already carries and receive the very `ExecutionReport`.

Much of what the FIX order gateway does is translation: parsing FIX text, checking it against a
dictionary, and writing FIX back. None of that is needed here, because the member already speaks
the venue's own message format. What is left is what any gateway must do: authenticate the
member, check each command against the venue's rules, keep the session's state, and route.

That makes it a useful control. Any cost the FIX order gateway carries that this one does not is
the cost of FIX specifically, not of being a gateway.

**What the comparison shows.** Driven at identical rates, the binary gateway decodes an order in
about 0.05 microseconds against the FIX gateway's 3.8, and is faster end to end on every measure,
but only by 1.8 microseconds at the median (103.3 against 105.1), because the round trip is
dominated by what the two share: the sequencer, the matching engine, the log and the report path.
The clearer gain is at the tail, about 12 to 14 microseconds at the 90th and 99th percentiles. The
measurement and its method are in [latency_findings.md](../operations/latency_findings.md). Both
gateways log the same markers at the same rate, which must stay true, or a comparison measures
logging rather than protocol.

## Wire protocol

Every message is a 24-byte `PduHeader` followed by a DSL-encoded payload -- the same framing
the components use between themselves, so the listener is a `FrameworkPdu` one and the
framework does the framing. There is no byte-stream parsing anywhere in this application.

Eight message types are specific to this gateway, defined in `applications/binary_session.dsl`
(ids 700-709):

| PDU | Direction | Purpose |
|-----|-----------|---------|
| `Logon` | client → gateway | `comp_id`, `password`, `target_comp_id`, and the last report the member has received: `last_report_received`, the highest non-zero `seq_no` in the PDU header of any `ExecutionReport` or `OrderCancelReject` sent to it, and `last_report_trading_day`, the trading day it received it on, as `YYYYMMDD`. Both are zero if it has received none. Last, `heartbeat_interval_seconds`, how many seconds either side may send nothing before it must send a `Heartbeat`, at least 1 |
| `LogonAck` | gateway → client | `LogonOutcome`, plus optional text for logs |
| `RequestRefused` | gateway → client | The gateway's answer to a request to cancel it refuses itself: the request's `cl_ord_id`, the refused message's PDU id, a `RefusalReason`, the reason in text, and the field at fault where there is one |
| `TradingSessionStatus` | gateway → client | What the venue is doing: the state as FIX gives it in TradSesStatus (340), whether the trading day has started, the trading day, the phase, whether trading is halted, whether it was sent unasked, the same in words, and the request it answers if any. The counterpart of FIX 35=h |
| `TradingSessionStatusRequest` | client → gateway | A member asks what the venue is doing, naming its request with `request_id`. The counterpart of FIX 35=g |
| `Logout` | gateway → client | The gateway ends the member's session, saying why in `text`. It is sent to every logged-on member at the end of the trading day, before the gateway shuts down, and to a member from which nothing has arrived for too long. The counterpart of a FIX Logout (35=5) sent by the venue |
| `PossibleRepeat` | gateway → client | A report the member may have been sent before. `report` holds the `ExecutionReport` or `OrderCancelReject`, encoded as it is when it is sent on its own, and `report_pdu_id` says which of the two it is. The `seq_no` in the PDU header is the report's, and counts towards `last_report_received`. The counterpart of FIX PossResend (97) |
| `Heartbeat` | both ways | Shows the other side that the sender is still there. `heartbeat_number` counts the sender's heartbeats on this connection. It is not answered. The counterpart of FIX 35=0 |

Everything else is the DD-derived order messages from `fix_orders.dsl` (ids 1000+):
`NewOrderSingle` (1000) and `OrderCancelRequest` (1001) inbound, `ExecutionReport` (1002) and
`OrderCancelReject` (1003) outbound. `OrderCancelReject` answers a request to cancel the matching
engine refuses, with the same fields as FIX's 35=9, and gives the order's status as the engine
reports it rather than reporting the order rejected (R-0151).

The gateway sends a report inside a `PossibleRepeat` when the venue has marked it as one the member may have been sent
before, for example after a change of sequencer leader (R-0122). It sends every other report on its own, with its bytes
unchanged, so the ordinary path does no extra work. A member that has already dealt with the report recognises it by its
`ExecID`, which is the same each time the report is sent. An `OrderCancelReject` has no `ExecID`, and is recognised by its
`ClOrdID`.

A session is: connect, `Logon`, SCRAM exchange with the authentication service, `LogonAck`,
then orders. Any other PDU before the session is authenticated is refused and the connection
closed, so nothing reaches the book from a session that has not proved who it is. The connection is
also closed for a Logon that cannot be decoded, a second Logon on the same connection, a Logon with
an empty comp id, and a Logon for a comp id already logged on, or being authenticated, through this
gateway.

### Authentication

SCRAM-SHA-256 against the same authentication service the FIX gateway uses, and the same
exchange: the gateway sends a client nonce with the comp id, derives a proof from the
password when the challenge returns, and verifies the ServerSignature that comes back — so
the service authenticates itself to the gateway in turn. The password never leaves the
gateway process and is zeroed the moment the proof is derived.

*Considered and rejected: identifying the member by comp id alone,* on the reasoning that the FIX
gateway already authenticates members. That would leave an order-entry port that anyone who could
reach it could trade through, whatever protocol the orders arrived in.

`target_comp_id` is checked rather than merely recorded. Empty means the client did not mind
which venue it reached; a populated value that does not match the gateway's configured
`sender_comp_id` refuses the logon with `WrongTargetCompId`. A client that has connected
somewhere it did not intend should be told, not quietly traded.

### What the protocol deliberately omits

- **No sequence number on every message, and no resend requests.** The framework's PDU transport delivers messages
  framed and in order. FIX numbers every message, the session's own included, because it runs over a bare byte stream it
  must itself keep ordered.

### Heartbeats {#binary_heartbeats}

When a program dies, its machine closes its connections and the other side knows at once. When a machine or a network is lost
nothing closes them, and only silence shows it. So each side sends something at least once in each heartbeat interval, which
the member chooses in its `Logon` (R-0250):

- **The gateway** sends a `Heartbeat` when it has sent the member no report for the interval.
- **A member** may do the same, or send a `Heartbeat` once in every interval whatever else it sends, which is simpler and is what
  the test clients do.
- **Neither side answers a `Heartbeat`.** Any message at all shows that its sender is there.
- **When nothing has arrived from a member for more than twice the interval**, the gateway sends it a `Logout` that says so and
  closes the connection. The member's orders are then treated as they are whenever its connection ends: cancelled after its
  grace period if it asked for that.
- **When nothing has arrived from the gateway for that long**, the member should close the connection and log on to another
  instance, as [What a member does when its gateway instance is down](../availability/gateway_ha.md#member_changes_instance) says.

A `Logon` that asks for an interval of 0 or less is refused with `HeartbeatIntervalNotAccepted`. While the gateway has stopped
reading from its members (`[unanswered_commands] limit`), it does not count their silence, because what they have sent is
waiting to be read. `MemberLiveness` holds the counting for one member.

A connection on which nothing arrives for 600 seconds is closed whatever interval was asked for, so an interval of 600 seconds or more
does not keep a quiet member's session open.

## Order and ER flow

**Every member command is decoded and checked**, as the FIX gateway parses and checks every
order, and then the bytes the member sent are passed on unchanged: the gateway wraps the encoded
payload in a `WalRecord` envelope carrying the routing metadata and forwards that to the
sequencers. Decoding the binary layout reads fields at fixed positions, which costs less than
parsing FIX text, so the binary gateway keeps its advantage over the FIX gateway. Outbound reports
are relayed with `send_pdu_payload` as the bytes that arrived; each is decoded as well, for the
gateway's metrics and to find the matching engine's refusals of a cancel.

**The checks**, in order, each refusing the command if it fails (R-0152):

1. **Every field holds a value its definition allows**: an enumerated field (Side, OrdType,
   TimeInForce and the rest, including inside repeating groups) holds a value the protocol
   defines, and a required string is not empty. This is `first_invalid_field`, generated for each
   message from `applications/fix_orders.dd.xml` alongside the decoder, so the two cannot disagree.
2. **Identifiers, Symbol and OrderQty are no longer than the venue holds**: ClOrdID and
   OrigClOrdID at most `fix_order_limits::max_cl_ord_id_length` (64, the matching engine's book
   key), Symbol and OrderQty at most `[order_limits]` in the configuration.
3. **Every quantity and price is a decimal number**, by the FIX codec's own rule
   (`fix_codec::FixField::is_decimal`).
4. **The phase allows it, a sequencer is connected, and the venue is accepting orders.** Orders and
   cancels are refused outside pre-open and open, with the texts and reasons the sequencer gives
   ("the trading day has not started", "the market is not open", "the market is closed", "the trading
   day has ended"), by the same rule (`fix_common/TradingSession.hpp`). The primary sequencer counts,
   and so does the secondary when `[ha] enabled` is true. The leading sequencer says whether the
   venue is accepting orders, and what it is doing, with an `OrderAcceptance` message, on the
   connection it holds to the gateway, as it does to the FIX gateway.
5. **The session is within its throttle limits** ([gateway_throttles.md](gateway_throttles.md)).
6. **There is room to remember the command.** With high availability on, every command passed on
   is kept until the sequencer answers it, so that it can be sent again to a new sequencer leader
   (`[unanswered_commands]`). When that store is full the command is refused with the text "the
   venue is busy: too many commands are waiting to be answered".
7. **No command with the same `ClOrdID` from this member is still waiting for its answer.** If
   one is, the second is refused with the text "ClOrdID already used today", and not passed on,
   because an answer to it could not be told from an answer to the first.

Checks 1 to 3 are `BinaryCommandChecks.hpp`; 4 to 7 are the gateway thread's. The texts of the
refusals for check 4 are the FIX gateway's. A command whose ClOrdID is empty, or which cannot be
decoded at all, cannot be named in a reply, so it is dropped and logged at Info.

**Refusals** are answered by the gateway: a new order with a rejected `ExecutionReport` whose
OrderID the gateway assigns (`GW-ORD-n`), and a cancel with `RequestRefused`, which refuses the
request and says nothing of the order (R-0151, [gateway_refusals.md](gateway_refusals.md)). A
refused command is never passed on. A new order refused for its `ClOrdID` carries OrdRejReason 6
(duplicate order).

`RequestRefused` gives the kind of refusal as a `RefusalReason`, whose numbers are the ones the FIX
gateway gives in SessionRejectReason (373) for the same refusal, so the two gateways answer alike:

| `RefusalReason` | The gateway refused the cancel because |
|---|---|
| 1, `RequiredFieldMissing` | A required string field is empty; `field` names it |
| 5, `ValueIncorrect` | A field holds a value the protocol does not define, is too long, is not a decimal number, or is text that is not valid UTF-8; `field` names it |
| 99, `Other` | The `ClOrdID` has been used before; the text is "ClOrdID already used today" |
| 100, `ThrottleLimitExceeded` | The session is over its limit on cancels; the text names the limit |
| 101, `VenueUnavailable` | The phase does not allow cancels, no sequencer is connected, the venue is not accepting orders, or too many commands are waiting to be answered |

The binary protocol has no sequence numbers, so `RequestRefused` names the refused request by its
ClOrdID.

**A `ClOrdID` the member has used before today** is refused by the leading sequencer, which sends
`CommandRefused` on the connection the command went out on; the gateway answers the member with the
same answer as above, built from the command the message carries
([One check against sequencing a command twice](../availability/one_check_against_sequencing_twice.md)).

**The matching engine's refusal of a cancel** arrives as a rejected `ExecutionReport` carrying the
OrigClOrdID of the order named. The gateway decodes every report it relays, and sends this one to
the member as an `OrderCancelReject` instead. The
reject carries the order status from the engine's report, and CxlRejReason 1 (Unknown order) when
the engine's report gives OrdRejReason Unknown order, or 99 (Other) when it does not
(`applications/fix_common/CancelRejection.hpp`). Every other report is relayed as the bytes that
arrived.

## Routing

Every order envelope carries `origin_gateway_id` (2 for this gateway, 1 for the FIX gateway; see
`applications/fix_common/GatewayIds.hpp`) and `gateway_instance_id`, and the member's comp id. A
session is identified by its comp id and protocol, so a binary session and a FIX session under the
same comp id are separate sessions with separate books and reports. The sequencer sends each
report to wherever the session is bound when the report is produced, and the matching engine's
book and its replication to the follower engine are keyed on the session too, so a member that
reconnects, to this instance or the other, can cancel what it left resting and receives its
reports there. How this works is in [Gateway High Availability](../availability/gateway_ha.md).

## Instances

Like the FIX order gateway, this one runs as two instances, `binary_order_gateway_a` and
`binary_order_gateway_b`, from one binary and one `etc/binary_order_gateway/` directory.
The suffix is `_a`/`_b` rather than `_primary`/`_secondary` because nothing elects
anything here: a member picks which instance to connect to, so this is caller-selected
redundancy, the same shape the authentication service already uses.

Each instance stamps its own `[gateway] instance_id` onto every order envelope beside the
protocol id. Instance 1 is `_a` and instance 2 is `_b`. A member may log on to either, as for the FIX
gateway, if its gateway types, held in the database, include `order`; otherwise the logon is refused
with `LogonOutcome::NotPermittedToUseThisKindOfGateway`
([authentication service](authentication_service.md)).

Both instances run in the development environment. The preprod, prod and test-1 environment files
carry the settings for instance `a` only, and set the sequencers' `[[gateway]]` entries for both
binary instances to `enabled = false`, so the sequencers send no execution reports to a binary
gateway there. Those three files still list `binary_order_gateway_a` among the components to
deploy and start.

## Configuration

`etc/binary_order_gateway/binary_order_gateway_a.toml` and `..._b.toml`. Ports in the dev
environment:

| Endpoint | Port (`_a`) | Port (`_b`) | Notes |
|----------|------|------|-------|
| Client listener | 9890 | 9891 | The FIX gateway's equivalents are 9879 and 9881 |
| ER listener | 11110 | 11111 | Must match this instance's `[[gateway]]` entry in the sequencer's config |
| Sequencer primary | 11001 | 11001 | Outbound, dialled by the gateway |
| Sequencer secondary | 11002 | 11002 | Outbound, when `[ha] enabled` |
| Authentication service | 11070 / 11071 | 11070 / 11071 | Outbound, for the SCRAM exchange |

`[order_limits] max_symbol_length` and `max_order_qty_length` are the longest Symbol and OrderQty
accepted, 35 and 24 bytes in every environment, the same as the FIX gateway's `[fix_limits]`, and may
not be set above `fix_order_limits::max_symbol_length` and `max_order_qty_length`, the most the
matching engine holds.
The other limits in `[order_limits]`, on the length of every other string field of an order or a cancel
and on the entries of each repeating group, are the FIX gateway's, by the same names and with the same
values ([FIX Order Gateway](fix_order_gateway.md)); the reason given names the field as this protocol does,
for example "text exceeds maximum length of 256". A command whose message is larger than 32 KiB is refused
too, because the gateway passes on the member's own bytes.
`[timeouts] scram_auth_timeout` (10 seconds) is how long the authentication service has to finish
the exchange before the logon is refused with `AuthenticationTimeout`. `[timeouts]
authentication_heartbeat_interval` (30 seconds) is how often a heartbeat is sent to each
authentication service; a connection on which nothing arrives for three intervals is closed and
made again, as described in
[Authentication Service](authentication_service.md#authentication_heartbeat). `[unanswered_commands]`
sizes the store described under check 6: 262,144 commands in 64 MiB. Its `limit`, 16,384, is how many unanswered
commands make the gateway stop reading every member's connection, until the venue's answers bring the number down to
half; orders offered faster than the venue answers them then wait in the members' own sockets
([A gateway limits its unanswered commands](../availability/a_gateway_limits_its_unanswered_commands.md)).

`[binary_session] sender_comp_id` is this gateway's own name (`BINARY-GATEWAY`), checked
against each client's `target_comp_id`. It names the venue, not the process, so both
instances use it.

The sequencer must be told about each instance: a `[[gateway]]` table with `protocol = 2`
and the instance number, in `sequencer_primary.toml` and `sequencer_secondary.toml`.
Setting `enabled = false` on both binary entries stops the sequencers sending reports to the
binary gateway, which is how every environment except development is configured.

**Startup order** is as for the FIX order gateway: it does not matter. The sequencer dials this
gateway's ER listener and retries every two seconds until it answers.

## What the venue is doing

The gateway holds what the leading sequencer last said the venue is doing, in `OrderAcceptance`: whether
the trading day has started, the trading day, the phase, and whether trading is halted. Each time any of
them changes, it sends every logged-on member a `TradingSessionStatus`, marked unsolicited, and it sends
one to each member as the member logs on, straight after the `LogonAck`. A `TradingSessionStatusRequest`
is answered at once from what the gateway holds, never passed to the sequencer, with the request's
`request_id`. Every member is sent every change; there is no list of which members asked. Before the
sequencer has said anything, nothing is sent unasked, and a request is answered with the state `Unknown`.

The state uses the numbers FIX gives in TradSesStatus (340): pre-open (4) and open (2) as themselves,
or halted (1) while trading is halted; closed (3) for the start of day, the close, the end of day, and the
time before the trading day starts. The FIX gateway works out its 35=h with the same function
(`fix_common/TradingSession.hpp`), so the two gateways report every moment alike. The phase is also given
as a number, as `TradingPhase` numbers it in `venue_messages.dsl`, and the text is the one the FIX
gateway gives in Text (58), such as "trading day 20261116: open". The design is
[trading_day_plan.md](trading_day_plan.md), section 4.2.

**At the end of the trading day,** when the leading sequencer says the venue is in the end-of-day end, the
gateway sends every logged-on member a `Logout` whose text says the trading day has ended, such as "The
trading day 20261116 has ended", and then shuts down once the messages are written, which closes the
connections. It records each phase in its last-state file (`[end_of_day] last_state_file`), and a gateway
started again after the end of its day finds the end there and exits at once. The design is
[start_and_end_of_day.md](start_and_end_of_day.md), section 4.4, decision 13.

## Reference client

Both clients below take `--last-report-directory`, a directory in which they keep, for each comp id, the last report
received, so that the next run says so in its `Logon`. Without it, each logon is sent every report of the day for its
comp id.

`bin/binary_client` logs on, sends orders, and prints the ERs that come back:

```
binary_client --port 9890 --comp-id LOADCLIENT --password loadclientpassword --orders 3
```

It uses plain sockets and the generated codecs rather than the framework, which shows that a
client needs nothing from `pubsub_itc_fw` beyond the PDU header layout. It prints every
`TradingSessionStatus` and `Logout` it is sent, and does not count either as the reply to an order or a cancel.
`--session-status REQUEST-ID` asks what the venue is doing instead of placing orders, prints the
answer, and exits.

## Load generator

`bin/binary_load_client` is the counterpart of the FIX file client in
`python/tools/fix_file_client`, which `perf_run.py` drives against the FIX gateway. Both send
`--burst` thousands of orders on each of `--clients` sessions, so the harness can drive either,
and `perf_run.py --gateway binary` selects it.

```
binary_load_client --sessions 4 --orders-per-burst 1000 --bursts 2
binary_load_client --sessions 4 --orders-per-burst 2000 --bursts 1 --rate 2000
```

Two things it does that the harness does not ask of the FIX client: it reports its own
sent-versus-received counts, which the harness takes as the completion of the run rather than
reading the gateway's counters, and it measures true per-order round-trip latency by matching
each report to its send time by ClOrdID.

**Give it a `--rate` for any latency measurement.** Without one it offers orders as fast as
the socket accepts them, which is far faster than the pipeline drains, so the reported
latencies are dominated by queueing rather than service time. The tool says so in its own
output, but the distinction is easy to miss and the difference is two orders of magnitude.

Its orders carry the full DD-derived field set including both repeating groups by default,
matching what the FIX load client sends. A binary run against a minimal order would flatter this gateway
badly, since most per-order work scales with field and group count.

## Java web test client

The `fix-test-client` drives either gateway. The logon page has a FIX/Binary selector; one
session is live at a time, and the order form, cancel and blotter follow whichever it is.
Its protocol classes are generated from the same DSL as the C++ side at build time, so the
client cannot drift from the gateway it talks to.

The raw-FIX entry page stays FIX-only: there is no such thing as a hand-typed binary PDU.

## Cancel-on-disconnect

A member that vanishes leaves orders resting on the book that nobody is managing, so the venue cancels
them on its behalf, as for a FIX member: the gateway reports the session's end, and the leading
sequencer writes the cancel when the grace period runs out, which the matching engine applies to the
session's resting orders. The gateway cancels nothing itself. The settings are the FIX gateway's:
`[cancel_on_disconnect] enabled` and `grace_period` (on, 30 seconds), which each comp id may
override, and GoodTillCancel and GoodTillDate orders are never cancelled on disconnect. The binary
protocol has no logout message, so every disconnect waits out the full grace period; a member that
logs on again inside it has nothing cancelled. See
[Gateway High Availability](../availability/gateway_ha.md) and
[cancel_on_disconnect_where_the_orders_are.md](../availability/cancel_on_disconnect_where_the_orders_are.md).

The gateway keeps no list of a session's orders ([gateway_refusals.md](gateway_refusals.md)). When a
session ends it says at Info what the venue will do with the member's orders, and keeps the session
for its grace period, so that it can say whether the member came back in time and stop keeping the
session's unanswered commands once it has not.

A report that cannot be decoded is still relayed: the member is its audience, and a gateway that
cannot read a message has no business withholding it.

## Known differences from the FIX order gateway

- **No TLS listener.** The FIX order gateway offers one; this gateway is plain TCP only, so the
  password crosses the wire in the clear on the client-to-gateway hop. SCRAM means it is
  never stored or forwarded, but it is not a substitute for transport encryption. Whether
  to add it -- and whether the argument extends to the internal PDU hops, since order flow
  is itself sensitive -- is an open question; see the transport encryption item in the
  [roadmap](../roadmap.md).
- **No resend.** The binary protocol has no session layer and no message numbering, so a member
  cannot ask for reports again while it is logged on. It says in its `Logon` which report it received
  last, and is sent every report for its session after that one, whether it was produced while the
  member had no connection or was lost on the way to it
  ([A binary member names the last report it received](../availability/a_binary_member_names_the_last_report_it_received.md)). A
  report that may be a repeat is sent inside a `PossibleRepeat` message.

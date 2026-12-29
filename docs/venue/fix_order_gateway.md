# Order Gateway {#fix_order_gateway}

## Role

The FIX order gateway is the venue's FIX 5.0 SP2 session layer. It accepts FIX connections from
members, in plain TCP on port 9879 and with TLS on port 9880 for instance `a`. The development
environment also runs instance `b`, on 9881 and 9882; the preprod, prod and test-1 environments run
instance `a` only. It authenticates each member with SCRAM-SHA-256, checks every order and cancel, and
sends those it accepts to the sequencers. It turns the execution reports the leading sequencer
sends back into FIX ExecutionReports and, for a cancel the matching engine refuses,
OrderCancelRejects for the member's session.

What the gateway holds is the state of the sessions connected to it: each session's message
numbering and its throttles. It keeps no list of a member's orders
([How a gateway answers a request to cancel that it refuses itself](gateway_refusals.md)). It holds nothing the
venue needs after the gateway dies. Where each session can be reached, how far each session's
message numbering has got in each direction, and which session placed each order, are held by the
sequencer. A member that reconnects to the other instance of the gateway therefore finds its
orders, its reports and its message numbering there; see [Gateway High Availability](../availability/gateway_ha.md).

## FIX session management

The FIX listener uses `RawBytesProtocolHandler` (`TlsRawBytesProtocolHandler` on the TLS port),
because FIX is a text protocol whose message boundaries the framework does not know. The reactor
hands the gateway's thread the raw bytes, and `FixParser` frames and checks them (below).

Execution reports and cancel rejects are written by `FixErEncoder` into one buffer that the
gateway's thread keeps and reuses. It starts at 512 bytes. A report carries the member's party and
underlying repeating groups back to it, so its length is not known in advance: when the encoder
reports that a report did not fit, the gateway doubles the buffer and encodes the report again. The
buffer keeps its larger size afterwards, so in steady running nothing is allocated. The doubling
stops at 64 KiB (`max_execution_report_buffer_size` in `FixErEncoder.hpp`); a report that still
does not fit is not sent, and an Error is logged. Session
messages (Logon, Heartbeat, Logout, Reject, ResendRequest and the like) are written by
`FixSerialiser`, which returns each one as a new `std::string`. They are rare enough that the
allocation does not matter.

Each session has 16 MiB of receive buffer (`raw_buffer_capacity`). When it is three quarters full
the reactor stops reading the socket until the gateway has taken enough out, so a member sending
faster than the gateway can process is slowed by TCP rather than disconnected.

**A member that falls silent is noticed by heartbeats**, at the interval the member gives in HeartBtInt (108) (R-0199). A Logon whose
HeartBtInt is not a whole number of seconds, at least 1, is refused with a Logout that says so (R-0250); one without the field is given 30
seconds. While the gateway has stopped reading from its members (`[unanswered_commands] limit`), their silence is not counted. The
drop copy gateway, which shares this session layer, treats HeartBtInt the same way.

**Startup order does not matter.** Each sequencer connects to the gateway's execution report
listener (`execution_report_listen_port`, 11010 for instance `a`) and retries every two seconds until it answers,
without limit. Starting the sequencers first costs at most one retry interval before reports can
flow, and loses nothing, because there are no orders yet to report on.

**Every order goes to both sequencers.** With `[ha] enabled = true`, the gateway sends each order and
cancel to the primary and the secondary sequencer. Only the leading sequencer acts on it; the
follower discards its copy. With `[ha] enabled = false` only the primary is used.

## How the gateway uses `fix_codec` {#gw_fix_codec_migration}

<!-- verify: present applications/fix_session/FixParser.cpp "fix_codec::FixMessageReader" -->
<!-- verify: present applications/fix_session/FixParser.cpp "FixMessageValidator" -->
<!-- verify: present applications/fix_session/FixMessage.hpp "namespace Tag = fix_codec::tag;" -->
<!-- verify: present applications/fix_session/FixErEncoder.cpp "fix_codec::FixMessageWriter" -->
<!-- verify: exists applications/fix_session/FixSerialiser.hpp -->
<!-- verify: exists applications/fix_session/FixErEncoder.hpp -->
The gateway reads and writes FIX with the [FIX codec](../fix/codec.md) library. The tags and
message types come from the dictionary generated from the FIX data dictionary, so the gateway has
no tables of its own:

```cpp
namespace MsgType = fix_codec::msg_type;   // FixMessage.hpp
namespace Tag     = fix_codec::tag;
```

- **Inbound:** `FixParser` frames each message with `fix_codec::FixMessageReader` and checks it with
  `FixMessageValidator` before anything acts on it.
- **Outbound:** `FixErEncoder` (execution reports and cancel rejects) and `FixSerialiser` (session
  messages) write through `fix_codec::FixMessageWriter`, which computes the body length and checksum
  in place.

`FixParser`, `FixSerialiser`, `FixErEncoder`, the message types and the checks of an inbound message's
sequence number (`InboundSequence.hpp`) are in the library `applications/fix_session`, for the drop copy
service to share ([drop_copy.md](drop_copy.md), section 4.1).

### Framing

`FixParser::feed` takes every complete message from the receive buffer. It constructs a
`FixMessageReader` at the current position; on a valid message, or one whose checksum is wrong, it
moves past the message; on an incomplete one it stops and leaves the bytes for the next read; on a
malformed one it skips one byte and tries again, so the stream resynchronises past garbage. It
returns the number of bytes consumed, which the gateway commits back to the reactor.
`FixMessageReader::error()` gives the specific reason a message was malformed, for the log.

A well-framed message with no MsgType (tag 35) is discarded and logged at Info. It cannot be
rejected, because a Reject names the message type it refers to and there is none to name, and a
received message must never be dropped without a trace.

### Checks, and how a failure is answered

Two layers of checks, in this order:

| Layer | Checks | Answer |
|---|---|---|
| `FixMessageValidator`, before dispatch | InvalidTagNumber (0), RequiredTagMissing (1), TagNotDefinedForThisMessage (2), ValueIsIncorrect (5), IncorrectDataFormat (6), TagAppearsMoreThanOnce (13), IncorrectNumInGroupCount (16) | A FIX **Reject (35=3)**: `373` the reason, `371` the tag, `372` the message type, `45` the message's sequence number, `58` a description. The session stays up and the message is not acted on. A Logon that fails, or any message that fails before the session is established, is answered by disconnecting instead |
| The order and cancel handlers | That the required fields have values; the length of `ClOrdID` (and of `OrigClOrdID` on a cancel); whether a sequencer is connected; whether the venue is accepting orders; the session's throttles | An order is answered with an `ExecutionReport` with OrdStatus Rejected. A cancel is answered with a **Reject (35=3)** that refuses the request and says nothing of the order (R-0151): `45` the cancel's sequence number, `372` = F, `371` the tag at fault where there is one, `373` the kind of refusal (see below), `58` the reason. The text names what was wrong |
| The order handler | The lengths of `Symbol` and `OrderQty` on an order | A **BusinessMessageReject (35=j)** with BusinessRejectReason 0 (Other), whose text gives the limit |
| The dispatch by message type | That the gateway supports the message's type | A **BusinessMessageReject (35=j)** with `380` = 3 (unsupported message type), `372` the type and `45` the message's sequence number. The session stays up. An amend (35=G) is answered so, since the venue cannot amend an order. A Reject (3) or BusinessMessageReject (j) from a member is only logged: answering a rejection with a rejection could go on for ever |

A message missing a field the dictionary requires is answered with a Reject, not dropped. A cancel
does not need `OrderQty`. An order with no `ClOrdID` at all cannot be answered, because the
execution report that rejects it has to echo it; it is logged at Warning and not acted on. A cancel
with no `ClOrdID` is answered with a Reject, which names the cancel by its sequence number.

The gateway's Reject for a cancel it refuses gives one of these values in SessionRejectReason (373).
1, 5 and 99 are the FIX standard's; the standard leaves values from 100 to be agreed between the
parties, and 100 and 101 are the venue's own:

| SessionRejectReason | The gateway refused the cancel because |
|---|---|
| 1, required tag missing | A required field is absent; RefTagID (371) names the first missing, and the text names them all |
| 5, value is incorrect | `ClOrdID` or `OrigClOrdID` is longer than 64 bytes; RefTagID names it |
| 99, other | The `ClOrdID` has been used before; the text is "ClOrdID already used today" |
| 100, over the throttle limit | The session is over its limit on cancels; the text names the limit |
| 101, venue cannot take the request now | No sequencer is connected, the venue is not taking commands, or too many commands are waiting to be answered |

A cancel the matching engine refuses, such as one for an order the venue does not hold, is
answered with an OrderCancelReject reporting the order's status as the engine gives it: OrdStatus
Rejected and OrderID "NONE" for an order it does not hold. A cancel whose `Symbol` or `Side` is not that of the order it names is
refused too, with CxlRejReason 99 (Other), text naming the field, and OrdStatus New, because the order stays open (R-0236). The member may then send another, with a new `ClOrdID`.

`ClOrdID` may be up to 64 bytes. That limit is compiled in (`fix_order_limits::max_cl_ord_id_length`
in `applications/fix_common/FixOrderLimits.hpp`), because the same number sizes the matching
engine's key for an order. The limits on `Symbol` and `OrderQty`
come from the configuration (`[fix_limits]`), and every environment sets them to 35 and 24 bytes, the
most the matching engine holds (`fix_order_limits::max_symbol_length` and `max_order_qty_length`); the
configuration may not set more. 35 is the longest Financial Instrument Short Name (ISO 18774). The
matching engine refuses a new order whose Symbol, OrderQty or Price is longer than it holds, rather
than storing it cut short.

Every other string field of an order has a length limit of its own, and each of an order's repeating
groups a largest number of entries, set in the configuration for every member alike, the same in both
gateways (`fix_common::OrderFieldLimits` in `applications/fix_common/OrderFieldLimits.hpp`). Every
environment sets: SecurityID 64 bytes, SecurityIDSource 4, Account 32, ExDestination 32, ExecInst 32,
Text 256, PartyID 64, PartySubID 64 and UnderlyingSecurityID 64; 16 entries in NoPartyIDs, 8 in each
NoPartySubIDs and 16 in NoUnderlyings. Price and StopPx are held to 24 bytes, the other quantities to
OrderQty's ceiling, and UnderlyingSymbol to Symbol's ceiling, all fixed. An order that breaks a limit is
refused with an execution report naming the field, for example "NoPartyIDs has 2500 entries, more than
the 16 accepted". The gateway refuses to start with limits that would let through an order, or the
execution report answering it, larger than 32 KiB (`fix_order_limits::max_order_message_bytes`): half
the 64 KiB buffer the gateway writes a FIX execution report into, the smallest space the venue carries
an order in, so that no member's order can be too large for the venue ([BUG-0324](../bug_list.md#bug_0324), scenario 147).

Every text field of an order or a request to cancel must be valid UTF-8, because the venue publishes orders outside itself in a format that
requires it ([oar_external_stream.md](../pubsub/oar_external_stream.md#oar_external_stream_text)). Plain ASCII always is. An order that
is not is refused with an execution report, for example "Text is not valid UTF-8", and a cancel with a Reject naming the field.

A request to cancel is held to the same limits on `ClOrdID`, `OrigClOrdID`, `Symbol` and `OrderQty` as an order's fields, and one over
a limit is refused with a Reject naming the field.

A member that sends a command under a `ClOrdID` it has already used today is refused. If the first
command is still waiting for its answer, the gateway refuses the second itself and does not pass it
on, because an answer to it could not be told from an answer to the first. Otherwise the leading
sequencer refuses it, finding the `ClOrdID` in its WAL, and sends the gateway `CommandRefused` on the
connection the command went out on. Either way the member gets a rejected ExecutionReport with
OrdRejReason 6 (duplicate order) for a new order, or a Reject with SessionRejectReason 99 for a
cancel, each with the text "ClOrdID already used today". The sequencer cannot know the cancel's
sequence number, so the gateway puts it on the command's envelope (`member_msg_seq_num`), and the
sequencer returns it on `CommandRefused` for the Reject to name
([One check against sequencing a command twice](../availability/one_check_against_sequencing_twice.md)).

When neither sequencer is connected, the gateway refuses orders and cancels itself, with the text
"Sequencer unavailable", and logs each refusal at Warning. The member's session stays up, so it can
try again once a sequencer is back. The refusals while the venue is not accepting orders are described in
[Order acceptance](../availability/order_acceptance.md), and the throttles in
[Gateway throttles](gateway_throttles.md).

The binary order gateway makes the same checks of the venue's rules, so an order is refused the
same way whichever gateway it arrives at.

### Which order fields flow end to end

The codec's tag tables are generated from the full FIX 5.0 SP2 and FIXT 1.1 data dictionaries
(`libraries/fix_codec/data_dictionary/`), so reading any field of a NewOrderSingle is one call
(`reader.find(fix_codec::tag::MinQty)`) and costs no copy. Whether a field reaches the matching
engine is decided in three places:

1. **The order message** carries it. The messages the gateway sends to the sequencers are generated
   at build time from `applications/fix_orders.dd.xml`, a subset of FIX 5.0 SP2 covering
   NewOrderSingle, OrderCancelRequest, ExecutionReport and OrderCancelReject; see
   [PDU generation](../fix/pdu_generation.md). A field is carried only if that file lists it under
   the message. NewOrderSingle already lists `Price`, `StopPx`, `TimeInForce`, `Account`,
   `ExDestination`, `ExecInst`, `MinQty`, `MaxFloor`, `ExpireTime`, `Text`, the security
   identifiers, and the party and underlying repeating groups.
2. **The gateway** reads the field and puts it in the order message.
3. **Something sends it,** so that a test can exercise it. The
   [FIX Test Client](fix_test_client.md#ftc_advanced_nos) has an Advanced section on its order form
   for the optional fields, and raw FIX and Groovy scripting for anything else.

### What the member is sent back

**The execution report that accepts an order carries every field the member sent on it** (R-0238), so the member can check that
the venue holds the order it meant to place. A field the member did not send is left out. `encode_execution_report` in
`applications/fix_session/FixErEncoder.cpp` writes it, and the drop copy gateway uses the same function, so a drop copy session
receives the same fields.

Every report also carries two fields of the venue's own:

- `TransactTime` (60) is the time at which the leading sequencer put the command the report answers in its place in the venue's order
  of events, in UTC, to the millisecond. It is not the `TransactTime` the member wrote on the order. It is left out of a refusal the
  gateway makes itself, because that command was never given a place.
- `AvgPx` (6) is 0.00, because the venue produces no fills. It too is left out of a refusal the gateway makes itself.

## What the venue is doing: refusals by phase, and 35=h

The leading sequencer tells the gateway, in `OrderAcceptance`, whether the trading day has started,
the trading day, the phase, and whether trading is halted, when the gateway connects and whenever any
of them changes ([trading_day_plan.md](trading_day_plan.md), section 4).

**Refusals by phase.** Outside pre-open and open, the gateway refuses every new order and every cancel
before it reaches the sequencer, by the rule the sequencer refuses by (`fix_common/TradingSession.hpp`),
with the same texts: "the trading day has not started", "the market is not open", "the market is
closed" and "the trading day has ended". A new order is rejected with OrdRejReason 2, exchange closed; a
cancel with a session-level Reject (35=3), SessionRejectReason 101. These refusals come before the
refusals for an unavailable venue. Until the sequencer has said what the venue is doing, nothing is
refused by phase, and the sequencer decides.

**`TradingSessionStatus` (35=h).** Each time the trading day, the phase or the halt changes, the gateway
sends every logged-on member a 35=h with UnsolicitedIndicator (325) Y, and it sends one to each member
as the member logs on, straight after the Logon reply. It carries:

| Tag | Value |
|---|---|
| TradingSessionID (336) | 1, Day: the venue has one trading session a day |
| TradSesStatus (340) | 4 pre-open and 2 open, or 1 halted while trading is halted; 3 closed for the start of day, the close, the end of day, and the time before the trading day starts |
| TradeDate (75) | the trading day, once it has started |
| Text (58) | what the venue is doing in words, such as "trading day 20261116: open" or "trading day 20261116: pre-open, trading halted" |

**`TradingSessionStatusRequest` (35=g)** is answered at once with a 35=h, from what the gateway holds,
never passed to the sequencer. The answer echoes TradSesReqID (335) and has UnsolicitedIndicator N.
Every member is sent every change whatever its SubscriptionRequestType (263) says: the gateway keeps no
list of which members asked. Before the sequencer has said anything, the answer has TradSesStatus 0,
unknown, and nothing is sent unasked. The binary gateway sends the same information in its own
`TradingSessionStatus`, worked out by the same function
([binary_order_gateway.md](binary_order_gateway.md)).

**At the end of the trading day,** when the leading sequencer says the venue is in the end-of-day end, the
gateway sends every logged-on member a Logout (35=5) whose Text (58) says the trading day has ended, such as
"The trading day 20261116 has ended", and then shuts down once the messages are written, which closes the
connections. Members already know the session is closed, from the 35=h sent at the close; the Logout tells
them why the connection ends. The gateway records each phase in its last-state file (`[end_of_day]
last_state_file`), and a gateway started again after the end of its day finds the end there and exits at
once. The design is [start_and_end_of_day.md](start_and_end_of_day.md), section 4.4, decision 12.

## Authentication

The member sends its password in the Logon (tag 554), which is why the member listener should use
TLS. The gateway then runs the SCRAM-SHA-256 exchange with the authentication service on the
member's behalf, so the password goes no further than the gateway and the authentication service
never holds it:

1. The gateway receives the Logon and takes its `SenderCompID` and password. A Logon for a comp id
   that already has a session on this gateway, being authenticated, having its numbering settled or
   established, is refused with a Logout saying the comp id is already logged on, as the binary
   gateway refuses it. A comp id has one session at a time on a gateway, so that what the venue
   sends for it can only go to that session.
2. It sends `AuthenticationRequest` (PDU 500), with a client nonce, to the authentication service,
   instance `a` on port 11070 or, failing that, instance `b` on 11071.
3. It receives `AuthenticationChallenge` (PDU 501): the server nonce, the salt and the iteration
   count.
4. It derives the proof from the password, zeroes and releases the password, and sends
   `AuthenticationProof` (PDU 502).
5. It receives `AuthenticationResult` (PDU 503) and verifies the `ServerSignature`, which proves the
   service is genuine.
6. It checks that the member is provisioned for this gateway instance, and applies the member's
   cancel-on-disconnect settings and throttles, all of which arrive in the `AuthenticationResult`.
7. It tells the sequencers where the session is (`SessionBound`) and waits for the answer
   (`SessionBoundAck`), which says how far the session's message numbering had got in each
   direction, and which of its outbound messages carried execution reports. Only then does it send
   the Logon reply, because the reply is itself a numbered message and its number is not known
   until the answer arrives.

At any failure (the authentication service refusing, a `ServerSignature` that does not verify, or
a member not provisioned for this instance) the gateway sends a Logout, whose text says which, and
disconnects.

The `request_id` in the four messages is the gateway's connection id for the session, so the gateway
can match each answer to the right logon when several are in progress at once.

## FIX capture

`FixCapture` records raw FIX bytes to a file for later analysis, at three points: inbound bytes,
outbound session messages, and outbound execution reports. An inbound record holds all the bytes
the parser consumed from one read of the socket. That can be several messages, and it includes any
bytes skipped as malformed and any message discarded for a bad checksum, so an inbound record is
not one message. An outbound record is one message. With capture disabled,
which is the default, each point is one comparison of a null pointer.

**No heap allocation and no blocking on the gateway's thread.** `capture()` copies each record into
a buffer allocated once at start (`ring_bytes`, 64 MB by default) and never resized. A background
thread drains the buffer to disk. The two sides coordinate through two atomic positions on separate
cache lines, one written only by the gateway's thread and one only by the writer, so neither waits
for the other. A record that would not fit before the end of the buffer is preceded by a marker
(`payload_size = 0xFFFFFFFF`) and written at the start, so every record is contiguous and the writer
can pass a pointer straight to `fwrite()`. If the buffer fills because the writer has fallen behind,
the record is dropped and a Warning is logged; the gateway's thread is never held up.

**Record format (little-endian):**
```
uint32_t payload_size  -- byte count of raw FIX data
int64_t  timestamp_ns  -- nanoseconds since the Unix epoch (wall clock)
uint8_t  direction     -- 0 = inbound, 1 = outbound
uint8_t  data[...]     -- raw FIX wire bytes
```
Each record is padded to a multiple of four bytes. `scripts/read_fix_capture.py` prints a capture
file.

## Configuration

The main sections of `fix_order_gateway_a.toml` and `_b.toml`; the values come from the environment
file.

| Section and key | Purpose |
|---|---|
| `[network] listen_port`, `tls_listen_port` | The member listeners, plain and TLS (9879 and 9880 for instance `a`) |
| `[network] execution_report_listen_port` | Where the sequencers connect to send execution reports (11010 for instance `a`) |
| `[network] raw_buffer_capacity` | Receive buffer per session, 16 MiB |
| `[sequencer] primary_host/port`, `secondary_host/port` | The two sequencers' order listeners (11001 and 11002); with `[ha] enabled = false` only the primary is used |
| `[authentication_service] host/port`, `secondary_host/port` | The two authentication service instances (11070 and 11071) |
| `[gateway] instance_id` | Which instance of the FIX gateway this is, stamped on every order |
| `[fix_session] sender_comp_id`, `default_target_comp_id` | The gateway's SenderCompID, and the TargetCompID `FixSerialiser` writes when a message is serialised without naming a member's comp id |
| `[fix_tls] enabled`, `cert`, `key` | The TLS listener and its certificate. A session over TLS reaches a lower rate than one in plain: the gateway decrypts each order, and encrypts and writes each report with a system call of its own. That ceiling has not yet been measured; see [Gathering sends](../framework/gathering_sends.md), section 3.6 |
| `[cancel_on_disconnect] enabled`, `grace_period` | The defaults, which each comp id may override; see [Gateway High Availability](../availability/gateway_ha.md) |
| `[fix_limits] max_symbol_length`, `max_order_qty_length` | The longest `Symbol` and `OrderQty` the gateway accepts, 35 and 24 bytes in every environment, and at most `fix_order_limits::max_symbol_length` and `max_order_qty_length` |
| `[fix_limits] max_text_length` and the other `max_..._length` and `max_..._entries` | The length of each other string field of an order, and the entries of each repeating group, as listed above |
| `[timeouts] logon_timeout`, `scram_auth_timeout` | How long a logon, and its authentication, may take |
| `[timeouts] authentication_heartbeat_interval` | How often a heartbeat is sent to each authentication service, 30 seconds; a connection on which nothing arrives for three intervals is closed and made again. See [Authentication Service](authentication_service.md#authentication_heartbeat) |
| `[fix_capture] enabled`, `file`, `ring_bytes` | FIX capture, off by default |
| `[unanswered_commands] commands`, `bytes` | The store of orders and cancels sent to the sequencers and not yet answered, kept so they can be sent again to a new sequencer leader: 262,144 commands in 64 MiB. When it is full, new commands are refused. Used only with high availability on; see [Commands during a change of leader](../availability/commands_during_a_change_of_leader.md) |
| `[unanswered_commands] limit` | How many unanswered commands make the gateway stop reading every member's connection, 16,384, until the venue's answers bring the number down to half, so that orders offered faster than the venue answers them wait in the members' own sockets. Used only with high availability on; see [A gateway limits its unanswered commands](../availability/a_gateway_limits_its_unanswered_commands.md) |
| `[event_queue_pool]`, `[command_queue_pool]` | The pools the reactor's queues to and from the gateway's thread take their entries from |
| `[reactor]` | CPU pinning, and how long the reactor looks for work before it sleeps (`spin_before_block`: 50 ms for instance `a`, none for instance `b`) |
| `[logging]` | Log levels and files |
| `[metrics]` | This process's Prometheus endpoint |

## See Also

- [FIX Codec](../fix/codec.md) — the library the gateway reads and writes FIX with
- [FIX Test Client](fix_test_client.md) — the order entry form and blotter driven against this gateway
- [Gateway throttles](gateway_throttles.md) — how many orders, amends and cancels a session may send each second
- [Secure Communications](../operations/secure_comms.md) — SCRAM-SHA-256 protocol detail
- [Socket Communications](../framework/socket_comms.md) — `RawBytesProtocolHandler`, `PduFramer`/`PduParser`
- [Gateway High Availability](../availability/gateway_ha.md) — two instances, either of which a member may log on to, reconnecting to the other, resend, and cancel-on-disconnect
- [WAL and High Availability](../availability/wal_and_ha.md) — how the sequencers and matching engines are led and replicated

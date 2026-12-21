# Architecture {#architecture}

## What it is

A low-latency, multi-threaded, event-driven application framework built on the **reactor pattern**,
and a simplified exchange built on it to show that the framework's latency and correctness hold up
under the demands of a real system.

**What the framework provides:**

- Communication between threads through lock-free queues with many producers and one consumer
- Communication between processes over TCP, with incoming messages handed to the application
  thread without being copied
- Pool, bump and slab allocators, so that the order path need not allocate from the heap (where it
  still does is listed under principle F5 in [design_principles.md](../design_principles.md))
- Timers, through `timerfd` and `epoll`
- A write-ahead log, and a memory-mapped store of fixed-size records that survives a process restart
- A serialisation language: message definitions from which a Python generator writes the C++
  encoders and decoders
- High availability: the lease classes that decide which instance of a pair leads, by a majority of
  three voters (`PairLeaseAgent` and the classes it uses); the voting service those pairs use as their
  third voter (`Arbiter` and `Witness`); a replicated write-ahead log, written by one thread on the
  leader and the follower, which commits a record once the follower holds it or a voter has agreed
  that the follower may not lead (`ReplicatedWal`); a thread of its own that reads the log for those
  that follow it (`WalReadingThread`, with `WalFollowerClient` for the follower's side); and, for a
  client of the replicated log, a store of the commands not yet answered, which it sends again to a
  new leader (`UnansweredCommands`)

**High availability is composed differently for each component** from those parts: a pair whose leader
holds a majority lease, for the sequencer, the matching engine and its publisher; two instances serving
at once, for the authentication service; and two gateway instances per protocol, each member
provisioned to a primary and a backup, and two instances of the drop copy gateway, either of which a drop
copy client may use
([WAL and HA](../availability/wal_and_ha.md#ha_component_specific)). What remains in the applications
is what only an application can know, such as what a command means and what a duplicate is answered
with ([ha_library_boundary.md](../availability/ha_library_boundary.md)).

**The applications** are a working venue that accepts orders and cancels them. It does not match
buyers with sellers; the functional specification in `docs/book` records what it does and does not do.

---

## Design principles

The principles the design rests on, how each is met, and whether each holds today are listed in
one place: [design_principles.md](../design_principles.md).

---

## Framework and applications

The framework (`libraries/pubsub_itc_fw/`) provides the infrastructure. The applications
(`applications/`) use it. The high availability machinery described above is in the framework; each
application supplies only what is particular to it. The framework knows nothing of what a
message means: message shapes are defined in the serialisation language, and the generated headers
encode and decode them.

---

## The processes

One instrument, as the venue is built and tested today. How the venue would be divided for several
instruments is not designed.

```
   Members, FIX                                        Members, binary protocol
       │                                                          │
       ▼                                                          ▼
 ┌──────────────────────┐                          ┌───────────────────────────┐
 │ FIX gateway  a  /  b │                          │ Binary gateway  a  /  b   │
 │ checks each command, │                          │ checks each command,      │
 │ applies the session's│                          │ applies the session's     │
 │ throttles            │                          │ throttles                 │
 └─────────┬────────────┘                          └─────────────┬─────────────┘
           │   every order and cancel, to BOTH sequencers        │
           └───────────────────────┬──────────────────────────────┘
                                   ▼
 ┌──────────────────────────────┐   records, and acknowledgements   ┌──────────────────────────────┐
 │ Sequencer (leading)          │ ────────────────────────────────► │ Sequencer (following)        │
 │ numbers each command,        │ ◄──────────────────────────────── │ writes its log only from the │
 │ writes it to the log, sends  │                                   │ leader's records; forwards   │
 │ it to the engine once the    │                                   │ nothing; keeps the engine's  │
 │ follower holds it, routes    │                                   │ reports for a change of      │
 │ each report back             │                                   │ leader                       │
 └───────┬───────────▲──────────┘                                   └──────────────────────────────┘
         │ commands  │ reports (the engine sends each to both sequencers)
         ▼           │
 ┌──────────────────────────────┐                                   ┌──────────────────────────────┐
 │ Matching engine (leading)    │                                   │ Matching engine (following)  │
 │ applies each command to its  │                                   │ is sent every committed      │
 │ book, keeps its open orders  │                                   │ record by the leading        │
 │ on disk, and reports         │                                   │ sequencer and applies it to  │
 │                              │                                   │ its own book; sends no       │
 │                              │                                   │ reports                      │
 └──────────────────────────────┘                                   └──────────────────────────────┘

 ┌──────────────────────────────┐
 │ Matching engine publisher    │  reads the sequencer's log and publishes topics to subscribers
 │ (a leading and a following   │
 │ instance)                    │
 └──────────────┬───────────────┘
                │ execution_reports topic
                ▼
 ┌──────────────────────────────┐
 │ Drop copy gateway  a  /  b   │  sends each drop copy client, over FIX, a copy of every
 │ one subscription for each    │  execution report of the firms and comp ids it watches;
 │ logged-on session            │  not on the order path
 └──────────────┬───────────────┘
                ▼
   Drop copy clients: risk desks, back offices

 ┌──────────────────────────────────────────────────────────────────────────────────────┐
 │ Arbiter  primary  /  secondary,  and the witness                                     │
 │ The active arbiter is the third voter in each pair's majority lease. The arbiters    │
 │ decide which of them is active the same way, with the witness as their third voter.  │
 │ Not on the order path. The witness must not share power or a switch with either      │
 │ arbiter machine.                                                                     │
 └──────────────────────────────────────────────────────────────────────────────────────┘

 ┌──────────────────────────────┐   ┌──────────────────────────────┐
 │ Authentication service a / b │ ◄─│ Admin service (Java)         │  writes credentials to the
 │ both serve; the gateways     │   │ and the database             │  database and sends each
 │ check each logon with one    │   └──────────────────────────────┘  change to both instances
 └──────────────────────────────┘
```

### The connections

| Connection | Direction | What travels on it |
|---|---|---|
| Members to gateways | Member → gateway | FIX 5.0 SP2, or the binary protocol, over TCP |
| Commands | Gateway → both sequencers | Each order or cancel in a `WalRecord` envelope; only the leader acts on it |
| Reports to gateways | Leading sequencer → gateway | Each report, routed to the session that placed the order |
| Commands to the engine | Leading sequencer → leading engine | Numbered commands, in order |
| Reports from the engine | Engine → both sequencers | Each report; only the leader forwards it |
| Log replication | Leading → following sequencer | Every record; the follower acknowledges each |
| Following the log | Leading sequencer → following matching engine, and the publishers | Every committed record, after a catch-up from the position each holds |
| Link between the engines | Each engine ↔ the other | The lease requests and grants between the pair, the check that their settings agree, and at start-up the question of whether the other engine applied the command this one died applying; no book |
| Leases | Each instance ↔ its peer and both arbiters | `LeaseRequest`, `LeaseGrant`, `LeaseRefusal`; and from each arbiter to a leader, `StatementHeld`, confirming that it holds the leader's statement about whether its peer may lead |
| Arbiters | Arbiter ↔ arbiter, arbiter ↔ witness | The same lease messages; between the arbiters, the highest epoch granted and the newest leader statement in each group, and a heartbeat every tick |
| Topics | Publisher → subscribers | Records from the sequencer's log, by topic |
| Drop copy | Publishers → drop copy gateway → drop copy clients | The `execution_reports` topic, one subscription for each logged-on session; to each client, FIX copies marked `CopyMsgIndicator (797) = Y` |
| Authentication | Every gateway, the drop copy gateway included ↔ both authentication services | The SCRAM-SHA-256 exchange for each logon |

---

## How an order travels

```
Member sends a new order
   │
   ▼
Gateway
   - FIX: checks the message against the FIX dictionary and the venue's rules
     binary: decodes it and checks it against the protocol's definition and the venue's rules
   - refuses it, with a reply, if it fails, if the venue is not accepting orders, or if the
     session is over its limit per second
   - wraps it in a WalRecord envelope naming the session, sends it to both sequencers, and keeps a
     copy until it is answered, to send again if the sequencers change leader
   │
   ▼
Sequencer (leading)
   - checks it against the commands its log already holds, and refuses a ClOrdID the session has
     already used today
   - gives it the next sequence number
   - writes it to the log, and sends the record to the following sequencer
   - once the following sequencer has acknowledged the record, sends it to the leading matching
     engine, and the committed record to the following matching engine
   │
   ▼
Matching engine (leading)
   - refuses it if its ClOrdID is already open for the session, is too long for the book, or the book
     is full, or if trading is halted
   - otherwise puts it on the book and records it in its open-order region
   - sends the execution report to both sequencers
   (the following engine applies the same command to its own book, and keeps its report in case it
   takes the lead)
   │
   ▼
Sequencer (leading)
   - writes the report to the log and replicates it
   - sends it to the gateway the order's session is now connected to
   │
   ▼
Gateway
   - FIX: writes the FIX ExecutionReport, numbered in the session's sequence
     binary: relays the report as it arrived
   │
   ▼
Member receives the execution report
```

The leading sequencer alone decides the order in which the matching engine sees commands. The log
holds every order the venue took; the engines' books and the routing of reports can be rebuilt
from it.

---

## Ports

The development environment's values, from `environments/dev.toml` as deployed into
`installed/etc`. Each environment file sets its own.

| Port | Listener |
|---|---|
| 9879, 9881 | FIX gateway a, b: members (9880, 9882 with TLS) |
| 9890, 9891 | Binary gateway a, b: members |
| 9895, 9896 | Drop copy gateway a, b: drop copy clients |
| 11010, 11011 | FIX gateway a, b: reports from the sequencers |
| 11110, 11111 | Binary gateway a, b: reports from the sequencers |
| 11001, 11002 | Sequencer primary, secondary: commands from the gateways |
| 11003, 11004 | Sequencer primary, secondary: the peer |
| 11021, 11022 | Sequencer primary, secondary: reports from the matching engines |
| 11030, 11031 | Sequencer primary, secondary: the publishers, reading the log |
| 11050, 11051 | Sequencer primary, secondary: operators, halting trading and lifting a halt (TLS only) |
| 11020, 11023 | Matching engine primary, secondary: commands from the sequencers |
| 11025, 11026 | Matching engine primary, secondary: the peer |
| 11040 to 11043 | Matching engine publisher: topic subscribers, `orders` and `execution_reports` (primary 11040, 11041; secondary 11042, 11043) |
| 11046, 11047 | Matching engine publisher primary, secondary: `technical_events` topic subscribers |
| 11044, 11045 | Matching engine publisher primary, secondary: the peer |
| 11070, 11071 | Authentication service a, b: the gateways |
| 11072, 11073 | Authentication service a, b: the admin service |
| 11100 | Witness: the arbiters |
| 11200, 11201 | Arbiter primary, secondary: the components |
| 11203, 11204 | Arbiter primary, secondary: the other arbiter |
| 9200 to 9216 | Each process's Prometheus metrics (9215 and 9216 are drop copy gateway a and b) |

---

## The components

| Component | Language | What it does |
|---|---|---|
| `fix_order_gateway` | C++ | The FIX 5.0 SP2 session layer; checks each command; SCRAM authentication |
| `binary_order_gateway` | C++ | The same venue over the binary protocol, with the same checks |
| `sequencer` | C++ | Numbers every command, writes the log, routes reports |
| `matching_engine` | C++ | The order book, the open-order region, execution reports |
| `matching_engine_publisher` | C++ | Reads the sequencer's log and publishes topics |
| `drop_copy_gateway` | C++ | Sends drop copy clients, over FIX, copies of the execution reports it reads from the publishers' `execution_reports` topic |
| `order_activity_recorder` | C++ | Publishes an event to Kafka for each execution report that changes an order; the development environment runs it ([order_activity_recorder.md](../venue/order_activity_recorder.md)) |
| `order_viewer` | Java | Shows the orders that the order activity recorder has published to Kafka on a web page. It runs only where the recorder does |
| `arbiter`, `witness` | C++ | The third voters in the majority leases |
| `authentication_service` | C++ | Holds the SCRAM-SHA-256 credentials and each comp id's settings; answers the gateways |
| `admin_service` | Java | Web pages for firms and comp ids; writes the database and tells the authentication service |
| `fix_test_client` | Java | A FIX and binary test client with Groovy scripting and message capture |

---

## See also

- [WAL and High Availability](../availability/wal_and_ha.md) and [Majority leases](../availability/majority_leases.md)
- [Roadmap](../roadmap.md)
- [Reactor](../framework/reactor.md)
- [Threading](../framework/threading.md) and [CPU pinning](../framework/cpu_pinning.md)

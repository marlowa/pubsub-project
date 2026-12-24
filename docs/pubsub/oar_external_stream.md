# The order activity recorder's external stream {#oar_external_stream}

**Status: built for Kafka.** The event and its schema, the library OAR publishes through, and OAR itself, as a pair of instances, are built.
It can publish to Kafka, or to an implementation for tests. Pulsar is not built. The development environment, `environments/dev.toml`,
runs OAR, with a Kafka and a schema registry of its own; no other environment file sets `[oar] enabled`. The order of the work is in
[oar_build_plan.md](oar_build_plan.md). What OAR does is summarised in [its own document](../venue/order_activity_recorder.md), and how
to run it in [its operations guide](../operations/order_activity_recorder.md). One question is still open, and only for Pulsar; it is
in [section 14](#oar_external_stream_open).

---

## 1. What this document covers

The order activity recorder (OAR) subscribes to the topics of the matching engine publisher and
publishes an event for each outcome of an order to a system outside the venue. That system is called the
external messaging system in this document: Apache Pulsar or Apache Kafka. "External" distinguishes
it from the venue's own pub/sub, which works quite differently. Other systems learn what happened to orders at the
venue by consuming what OAR publishes there.

This document describes how OAR publishes to that system. It covers:

- the interface OAR publishes through, which does not depend on whether the system is Pulsar or
  Kafka, and the library that holds it;
- how the published messages are described, using Avro schemas generated from the DSL;
- how those schemas change over time without breaking the programs that read them;
- how schemas are registered, and what OAR checks when it starts;
- how the published events are kept in order;
- how programs that use the external messaging system are configured, and how the system itself
  is set up;
- that only the leader of OAR's two instances publishes, and where OAR resumes whenever it starts;
- how OAR moves to a second external messaging system when the first is lost for good;
- what happens when publishing stops or falls behind, how a failure to publish is handled, how the
  trading day ends, and what operators can see.

Related documents:

- The requirements OAR must meet are R-0049 to R-0052, R-0240 and R-0241, among others, in the functional specification
  (`docs/book`, the order activity recorder subsection of the high availability chapter).
- [oar_bus_deduplication.md](oar_bus_deduplication.md) records the evidence on whether the outside
  system can be relied on to discard duplicate messages. It concludes that it cannot, and this
  document follows that conclusion.
- Section 7 of [mep_oar.md](mep_oar.md) says briefly where OAR sits beside the matching engine
  publisher, and points here for everything else.

### 1.1 What OAR guarantees, and what it does not

**OAR guarantees:**

- **No event is lost.** Every execution report that produces an event is published and confirmed at
  least once (R-0049). If OAR cannot publish, trading goes on and the events wait in the WALs until it can, or
  until the day is published from its archived WALs (sections 2 and 13).
- **Events keep the venue's order.** On a topic, each event's first appearance comes in the order
  the venue sequenced the records (section 9).
- **Every event carries an identity.** The producer identity, the trading day and the sequence number
  together identify each event (R-0050). A repeated event carries the same three, and is identical to the original byte
  for byte (section 11).
- **Repeats are cheap to recognise.** For each producer identity, a consumer needs to remember only
  the trading day and the sequence number of the last event it has processed (section 11).
- **Every event can be decoded.** Its writer's schema can always be found from the event itself
  (section 8). Every version of the schema is compatible with every earlier one in both directions
  (section 6).
- **Every trading day is fully recorded, even if not by the time it ends.** The venue ends the day without waiting for OAR.
  OAR goes on for a limited time until every event of the day is confirmed. If the time passes first, a person is told, and
  OAR publishes the rest from the day's archived WALs (sections 13.6 and 13.8).

**OAR does not guarantee:**

- **That an event appears only once.** A restart of OAR, a change of leader or a failed publish all
  publish some events again. Consumers discard the repeats (section 11).
- **Consecutive sequence numbers.** The venue numbers other records from the same sequence, and
  rejected orders publish no event, so there are gaps (sections 4.4 and 9).
- **How quickly any one event is published.** In normal running 99% of events are confirmed within 50 milliseconds (section
  10.9), but a failure can delay them for much longer. Trading goes on however far behind OAR falls, and a person is told when the oldest event not yet published is older than a configured age (section 13).
- **An event for every execution report.** Rejected orders are not published. Fills are not
  published yet, because the venue produces none (section 4.4).
- **How long events are kept.** That is set by whoever runs the external messaging system (section
  10.5).

---

## 2. The rule every part of this design keeps

OAR moves its position, the sequence number of the last record it has finished with, past a record
**only after the external messaging system has confirmed that it has stored the record's event,
and never before.** Where that position is kept, and how OAR finds it whenever it starts, is
described in section 12.1.

The reason is the difference between the two ways a crash can go wrong:

- If OAR crashes after publishing an event but before its position has moved past it, it publishes
  that event again when it restarts. The event appears twice downstream. A consumer can recognise the second
  copy and discard it, because every event carries an identity (R-0050).
- If OAR moved its position first and then crashed before the event was stored, the event would
  never be published. Nothing downstream could detect the omission, because nothing downstream
  knows the event existed. R-0049 forbids this.

Three consequences follow, and each shapes something later in this document.

1. **Publishing is asynchronous and confirmation is reported by sequence number.** OAR hands an
   event to the interface and carries on. Later, the interface reports that everything up to a
   given sequence number has been stored.

2. **OAR tells the matching engine publisher it has consumed a record only once that record's event
   is confirmed.** The publisher uses these acknowledgements to measure how far behind OAR is
   (section 13.2). It does not use them to discard records: it keeps the whole trading day (section 13.4).
   For most subscribers the library acknowledges records as it delivers them. For OAR, delivery only means that the
   event has been handed to the interface, not that it has been stored. So OAR's thread is made with
   `TopicAcknowledgeWhen::Finished`: OAR says how far its events have been confirmed, with `finish_through()`, and the
   publisher is told no more than that ([pubsub.md](pubsub.md#pubsub_confirming_subscriber)).

3. **A failed publish is never skipped.** If the external messaging system reports that an event could not be
   stored, OAR stops publishing, discards anything it has handed over but not had confirmed, and
   resumes after the last event that the external messaging system says it has stored (section 12.1). Everything after that
   point is published again.
   The duplicates this causes are expected and are handled downstream. Section 13.5 describes each
   kind of failure and what OAR does with it.

---

## 3. The external messaging library

The interface and its implementations live in a library of their own, separate from the framework
library `pubsub_itc_fw`. It is called `external_messaging`. The
library knows nothing about orders, topics of the matching engine publisher, or OAR. It publishes
bytes, with the information needed to publish them correctly.

### 3.1 What the library contains

| Part | What it is |
|------|-----------|
| `ExternalMessagingProducerInterface` | The abstract interface OAR publishes through. |
| `ExternalMessagingConfigurationLoader` | Reads and checks the configuration (section 10). |
| The test implementation | `TestProducer` publishes to a `TestMessagingSystem`, which records what it is given and confirms when the test says so. Always built. |
| The Pulsar implementation | Publishes with the Apache Pulsar C++ client. Built only when a CMake option enables it. |
| The Kafka implementation | `KafkaProducer` publishes with librdkafka, and `KafkaReportThread` collects what librdkafka has to say. Built unless the CMake option `ENABLE_KAFKA` is off. |
| `ProducerFactory` | Makes the implementation that the configuration chooses. |

Which implementation OAR uses is chosen at run time from its configuration, from among those
compiled into the binary. A build without the Pulsar or Kafka client libraries still builds and
tests everything else.

### 3.2 What a publish carries

Each publish carries six things:

- **The topic.** Which topic in the external messaging system the event goes to, given as a value
  from the generated list of declared topics (section 5.1), not as a string. A mistyped topic is
  then a compile error, not a run-time surprise.
- **The key.** The external messaging system uses the key to decide where the event goes and to keep events
  with the same key in order. For OAR the key is the instrument (the FIX `Symbol`). Section 9
  explains why.
- **The payload.** The event encoded as plain Avro binary, with nothing added in front of it.
- **A schema reference.** The name of the schema the payload was encoded with and its version
  number, for example `OrderEvent` version 3. Each implementation turns this into whatever its
  external messaging system needs, as described in section 8.
- **The sequence number.** The sequence number the venue assigned to the record the event came from.
  Confirmations are reported in terms of it.
- **The trading day.** The venue's sequence numbers start again at 1 each trading day, so the
  sequence number identifies a record only together with the day.

The **producer identity** is not carried with each publish. It is given to the implementation once,
from configuration, when it is created. It must be the same on OAR's primary and secondary
instances, and must not be derived from a host name, a process identifier or an instance's role. A
consumer uses it, with the trading day and the sequence number, to recognise a duplicate, and a
promoted secondary must present the same identity the primary did. The identity comes from one value
in the environment file, `oar_producer_identity`, which the deploy step writes into both instances'
configurations, so the two can differ only if a deployed configuration is edited by hand.

If a single record from the matching engine publisher ever produces events on more than one topic,
that record counts as confirmed only when all of its events are confirmed, and OAR's position
must not pass it before then. OAR's own tracking of confirmations enforces this: it counts the events
each record produced, and moves its position past a record only when all of them are
confirmed.

Inside the Pulsar implementation there is one Pulsar producer for each topic, because a Pulsar
producer is bound to a single topic. A Kafka producer can send to any number of topics.

### 3.3 Confirmations and threads

OAR's state belongs to OAR's own thread and must not be touched from any other thread. So an
implementation never passes a confirmation to OAR directly. It places the confirmation on OAR's
inter-thread queue, and OAR handles it on its own thread, like any other message. OAR sees
confirmations and failures as ordinary events on its own thread and never learns that another thread
was involved.

The two client libraries report confirmations differently, and each implementation does whatever
its library requires to reach that queue:

- **The Pulsar C++ client** runs threads of its own and reports each confirmation by calling a
  function on one of them. That function places the confirmation on OAR's queue.
- **librdkafka** reports a confirmation, which it calls a delivery report, only from
  `rd_kafka_poll()`, on whichever thread calls it. The Kafka implementation therefore has a helper
  `ApplicationThread` of its own, which calls `rd_kafka_poll()` and places each confirmation on
  OAR's queue. Polling could instead be done on OAR's own thread, which the project prefers to
  adding a thread. The helper thread is used so that confirmations reach OAR by the same path with
  either system, and OAR's own code does not depend on which is in use.

**How the helper thread knows there is something to collect.** librdkafka can write to a file
descriptor whenever a confirmation arrives in an empty queue (`rd_kafka_queue_io_event_enable`). A
small `EventHandler`, registered with the reactor through `Reactor::register_handler`, watches that
descriptor. When it fires, the handler only sends the helper thread a message; librdkafka's
functions never run on the reactor's own thread. The helper thread then calls `rd_kafka_poll()` with
a timeout of zero, repeatedly, until it reports that there was nothing to collect, and returns. So a
confirmation is collected as soon as it arrives, with no polling interval, and no call ever waits
inside librdkafka, where the thread could not handle its own queue or the framework's termination
event. A slow recurring timer, about every 100 milliseconds, runs the same loop as a safety net, in
case a wake-up is ever missed; when there is nothing waiting, its first poll returns at once.

`register_handler` may be called only before the reactor runs, or on the reactor's own thread. So OAR makes its `ProducerFactory`
before it starts the reactor, and the factory registers both the helper thread and the handler at that point.

**How OAR's thread asks the helper thread for something.** It asks for two things: that a new librdkafka client's reports be
collected, and that the last event stored be looked up. Each request goes on a list that needs no lock, and OAR's thread then writes to the same
file descriptor that librdkafka uses, which wakes the helper thread. The thread's ordinary queue would not do, because OAR makes
its producer just before the reactor has finished starting, and no thread can be sent a message until it has.

**The helper thread is also where a librdkafka client is destroyed,** because that can take a moment, and OAR's thread must not wait.
With Kafka frozen, OAR still stops within 3 seconds.

**librdkafka's own threads run on the processors kept for background work.** librdkafka starts them when a client is made, and a new thread
runs where the thread that started it may run. OAR's thread is tied to one processor, so for the moment in which it makes a client
it takes on the helper thread's choice of processors.

The test implementation reports its confirmations the same way, from a thread of its own created
with `ThreadWithJoinTimeout`. This is deliberate. It means the ThreadSanitizer build exercises the
hand-over from a foreign thread to OAR's thread, which is the part of this code most likely to be
wrong. The Kafka implementation is built under ThreadSanitizer too, and so is checked in the same way; librdkafka itself is not
built with ThreadSanitizer, so races inside it are not looked for.

**What a confirmation says.** One report says that a message and every message given to the producer before it have been stored, so many
messages can be confirmed by one report. It gives the trading day and sequence number of that message, and how many messages the
producer has had confirmed in all.

### 3.4 What else the interface offers {#oar_external_stream_interface}

Besides publishing, OAR needs three things from the external messaging system:

- **The last event stored on a topic**, from which OAR finds where to resume (section 12.1). Reading it can take hundreds of
  milliseconds, so OAR asks, and the answer arrives on its queue as a report. There are three answers: the trading day and sequence
  number of the event; that the topic holds no event; and that the question could not be answered, with the reason. The last two
  are different reports, because OAR starts from the beginning of the day after one and asks again after the other.
- **Starting again after a failure** (section 13.5). `start_again()` discards every message not yet confirmed and replaces the producer
  underneath. After a report that a message failed, the producer accepts no more messages until this is called.
- **Whether the external messaging system can be reached** (section 13.7). A report arrives when the connection is first made, when it is
  lost and when it returns.

**Every report says which producer it came from.** Producers are numbered from 1, and `start_again()` returns the number of the
new one. Reports from the old producer may still be waiting in OAR's queue at that moment. OAR ignores every report
whose number is not the present one. Without the number, OAR could take an old confirmation for one of the messages it is publishing
again, move its position past a record whose event was never stored, and lose the event.

**A publish can also be refused at once.** `publish()` returns one of these outcomes, each of which section 13.5 says how to handle: the message was
accepted; the producer holds its limit of unconfirmed messages; the message is too large; the topic does not exist; or the
producer is broken and has to be replaced.

### 3.5 What the test implementation can do

A test can make the test implementation:

- store events without confirming them, or not store them, until the test says otherwise, so that the test can crash and restart OAR at a
  chosen point between a publish and its confirmation;
- refuse a publish, with any of the outcomes above;
- be out of reach, and be reached again;
- hold events from before the program started, of the same trading day or another;
- report a failure for a chosen event, to check that OAR resumes after the last event stored
  and publishes everything after it again;
- report everything it was given, in order, so that the test can check that nothing is missing and
  that anything published twice is an exact duplicate.

The stored events belong to the `TestMessagingSystem` and not to the producer, so they are still there when OAR is stopped and a
new one is started, as they would be in Kafka. `TestMessagingSystem` uses a mutex, because the test, OAR's thread and the producer's
thread all use it. That is acceptable here only because no deployed environment uses the test implementation.

---

## 4. How the published messages are described

### 4.1 Why Avro

Events are encoded in Apache Avro. Avro is the format most commonly used with both Pulsar and Kafka.
Every major programming language has a library that reads it, the tools built around Pulsar and
Kafka understand it, and it has published rules for changing a schema without breaking programs
that read older or newer versions.

The venue's own DSL binary format is not used on the external messaging system, for three reasons:

- Events stay in the external messaging system for as long as it is configured to retain them. A consumer may
  read an event months after it was written, using a program built against a later version of the
  schema. The DSL has no rules for that situation, and inside the venue it does not need them,
  because both ends of every connection are built together.
- The tools built around Pulsar and Kafka cannot read the DSL's format.
- The DSL generates Java and C++ code, but a consumer written in any other language would need
  another generator.

The DSL is still where `OrderEvent` is declared. The Avro schema is generated from it (section 5).

### 4.2 Why Avro needs the writer's schema

Avro's binary encoding does not describe itself. A record with a long field holding 5 and a string
field holding "VOD" is written as five bytes: `0A 06 56 4F 44`. `0A` is 5 in Avro's variable-length
integer encoding, `06` is the string's length (3) in the same encoding, and the remaining three
bytes are the letters. There are no field names, no markers between fields, and nothing saying how
many fields there are.

So a program can decode a record correctly only if it knows the exact schema the record was written
with. Avro calls this the **writer's schema**. The schema the reading program was built against is
the **reader's schema**. Avro's specification defines **schema resolution**: given both schemas,
the Avro library matches fields by name. It supplies the reader's default for a field the writer
did not write, and reads and discards a field the reader does not know. With resolution, a program
built against one version of a schema can read records written with any compatible version.

Every consumer of OAR's events must therefore be able to find out which schema each event was
written with. How it does so differs between Pulsar and Kafka, and is described in section 8.

### 4.3 The event: `OrderEvent`

Every event OAR publishes is an `OrderEvent`. It is a single record type able to describe every
kind of order event. Messaging systems call a record used this way an envelope.

It is a single type because all events for an order must be published to one topic, so that they
stay in order (section 9), and one record type is the only way to carry several kinds of event on
one topic that both Pulsar and Kafka check fully.

- **Kafka.** The registries used with Kafka decide which subject a schema belongs to by a subject
  name strategy. The default, `TopicNameStrategy`, gives each topic one subject, so every record on
  the topic must conform to one schema's history. The alternatives, `RecordNameStrategy` and
  `TopicRecordNameStrategy`, name the subject after the record type, so that one topic can carry
  several record types, each with its own history and its own compatibility check. Every consumer
  must then be configured with the same strategy.
- **Pulsar.** Pulsar keeps one list of schema versions for each topic, and checks each new version
  against the topic's compatibility strategy. Carrying several unrelated record types on one topic
  therefore appears to require that topic's strategy to be set to always compatible, which switches
  the check off. This has not yet been confirmed against a running Pulsar.

### 4.4 What an event records: outcomes

OAR exists so that systems outside the venue can maintain order books and show live orders. Each
event therefore records an **outcome** that changes the set of live orders: something that happened
to an order at the venue. It does not record a request a member made. The venue tells the member of every outcome with an execution
report, so OAR's events are derived from execution reports, and OAR takes its input from the
matching engine publisher's `execution_reports` topic. OAR also follows the technical events, which
tell it when the trading day ends (section 13.6); they produce no events of their own.

Recording outcomes rather than requests matters in two cases:

- A cancellation request can be refused, for example when the order has already gone. A record of
  requests would show the order as cancelled when it was not.
- The venue cancels some orders itself, and those cancellations appear only as execution reports,
  never as a request on the `orders` topic. A record of requests would miss them.

The kinds of event, and the execution reports they come from:

| Event kind | Execution report's `ExecType` | Meaning |
|------------|-------------------------------|---------|
| `Added` | `New` | The venue accepted the order and it is now open. |
| `Amended` | `Replaced` | The venue changed an open order. The venue cannot yet amend an order, so no event of this kind is published yet. |
| `Cancelled` | `Canceled` | The order is no longer open because it was cancelled, whether at the member's request or by the venue itself. |

An execution report with any other `ExecType` would be a fault in the venue, or a new kind of report that OAR had not been taught.
OAR may not leave it out (R-0049), so it publishes the event with the kind `Unknown`, and reports an error with the sequence number.

The matching engine currently produces execution reports of three kinds: `New`, `Canceled` and
`Rejected`. It produces no fills. `Rejected` reports are not published. A rejected order was never
added, so it never appears in an order book or among live orders, and it is of no interest to the
systems OAR serves.

**The kind of event.** `event_kind` is an Avro enum with the symbols `Unknown`, `Added`, `Amended`
and `Cancelled`, and a default symbol of `Unknown`. The default matters for schema evolution. When
a program built against an older version of the schema meets a symbol it does not know, the Avro
library gives it the default instead of failing. A kind of event added in a later version therefore
reaches older programs as `Unknown`, and they can skip it.

`Amended` is in the schema from its first version, although the venue cannot yet amend an order.
It costs nothing now, and it means amendment needs no change to the kinds of event when the venue
supports it.

### 4.5 The fields of an event

The fields follow the FIX execution report the event comes from, with FIX's names and meanings. Fields that exist only
for fills are left out, because the venue produces no fills. If it comes to produce them, they are
added as optional fields with defaults, which is a compatible change (section 6). `ExecType` and `OrdStatus` are left out
because `event_kind` says what they say (section 4.4), and the reasons for a rejection because rejections are not published.

**An `Added` event carries every field of the order that the venue's new order message has** (R-0237). Andrew decided this on
13 December 2026. A consumer then knows the order as the member placed it, and never has to ask for a field to be added later, when
the events already stored would not have it. OAR sees only the execution report, so the matching engine must copy each of those
fields from the order into the report that accepts it, whether or not the engine uses the field itself. The member, and a drop copy
session that follows it, are sent the same fields back (R-0238).

One field of the order is not carried: the `TransactTime` the member wrote. In an execution report that field is the venue's own time
for the event, and the event carries that one.

A `Cancelled` event carries what the report of the cancellation holds. It names the order by `order_id`, and the rest of the order is
in its `Added` event.

**Fields every event has:**

| Field | Avro type | Contents |
|-------|-----------|----------|
| `trading_day` | `int` | The trading day, as the number yyyymmdd, for example 20261214. |
| `seq_no` | `long` | The sequence number the venue assigned to the execution report. It starts again at 1 each trading day. |
| `producer_id` | `string` | OAR's producer identity (section 3.2). |
| `event_kind` | enum | Which kind of event this is (section 4.4). |
| `exec_id` | `string` | The venue's identifier for the execution report (FIX `ExecID`). |
| `order_id` | `string` | The venue's identifier for the order (FIX `OrderID`). |
| `symbol` | `string` | The instrument. |
| `side` | enum | Buy or sell. |
| `leaves_qty` | `string` | The quantity still open after this event (section 4.6). |
| `cum_qty` | `string` | The quantity executed so far. Always 0 while the venue produces no fills. |
| `transact_time_ns` | `long` | The venue's time for the event, in nanoseconds since the Unix epoch (FIX `TransactTime`). |
| `venue_time_ns` | `long` | When the venue recorded the execution report, in nanoseconds since the Unix epoch. |

An event records no time of its own publication. Every field of an event comes from the execution
report, from the envelope it arrives in, or from the event that starts the day, so an event made again from the same report, as happens whenever OAR publishes again, is
identical to the first one byte for byte (section 11). The time an event reached the external
messaging system is recorded by the system itself, as a timestamp on every message; a consumer that
wants to know how long publishing took compares that timestamp with `venue_time_ns`.

**`trading_day` is the venue's, and OAR never works it out from a clock.** The first record of every
day's WAL is the technical event that starts the day, and it holds the trading day. OAR reads the
`technical_events` topic from its beginning each time it starts, and publishes nothing until it
has read that event. Every event of one day therefore has the same `trading_day`, even where the venue trades
past midnight, and an event published again has the day it had the first time.

**Fields that are present when the execution report carries them.** Each is declared as either
null or a value, with a default of null:

| Field | Avro type | Contents |
|-------|-----------|----------|
| `cl_ord_id` | `string` | The member's identifier for the order (FIX `ClOrdID`). |
| `orig_cl_ord_id` | `string` | For `Amended` and `Cancelled`, the member's identifier of the order as it was before (FIX `OrigClOrdID`). |
| `ord_type` | enum | The order type. |
| `price` | `string` | The limit price (section 4.6). |
| `stop_px` | `string` | The stop price. |
| `security_id`, `security_id_source` | `string` | An identifier of the instrument other than its symbol, and FIX's code for the kind of identifier it is. |
| `order_qty` | `string` | The order's total quantity. |
| `time_in_force` | enum | How long the order stays open. |
| `expire_time_ns` | `long` | When the order expires, in nanoseconds since the Unix epoch. |
| `account` | `string` | The member's account, if one was given. |
| `min_qty`, `max_floor` | `string` | The minimum and displayed quantities, if given. |
| `exec_inst` | `string` | The member's execution instructions: FIX's codes of one character, with a space between them. |
| `ex_destination` | `string` | Where the member asked for the order to be executed. |
| `underlyings` | array of records | The order's underlying instruments: for each, its symbol, its security identifier and its quantity. It is empty, not null, when there are none. |
| `parties` | array of records | The parties to the order, as in the execution report's parties group (see below). It is empty, not null, when there are none. |
| `text` | `string` | Free text the execution report carries. |

**The enums `side`, `ord_type` and `time_in_force`** have a symbol for every value that the venue's FIX data dictionary lists, and are
declared separately from the venue's own enums, so that a change to the venue's messages cannot change the published schema.

**A party's `party_id_source` and `party_role`, and the type of each of its sub-identifiers, are FIX's own codes**: one character
in a string for the first, and numbers for the other two. FIX lists well over a hundred roles and types, and lets firms agree
others between themselves. An enum would publish such a code as `Unknown`, and the code would be lost.

**The field that says whose order it is:**

| Field | Avro type | Contents |
|-------|-----------|----------|
| `comp_id` | `string`, or null | The comp id the gateway authenticated when the member logged on to the session that placed the order. |

**`comp_id` is the only field that identifies the member reliably.** The member fills in `account` and
`parties` itself. Both are optional, and the gateways check only how long their values are, so a member can
leave them out or put another firm's name in them. The event carries them as information from the member, and a
consumer must not use them to decide whose order it is. The comp id has been checked by the venue, with a
password, before the member can place an order.

`comp_id` is not part of the execution report. The sequencer sends each report inside an envelope, and the
envelope carries the comp id as `sender_comp_id`. The matching engine publisher publishes the envelope
unchanged, so OAR reads the comp id from there. The drop copy gateway decides from the same value which
sessions receive a copy of a report ([drop_copy.md](../venue/drop_copy.md), section 6).

Every event has a comp id. Both gateways put it on every order, and the matching engine keeps it with each
open order, so it is also on the report of an order the venue itself cancels, such as an order cancelled when its
member disconnects. The field is declared as either null or a value because the envelope's is optional. If a
report ever arrived without one, that would be a fault in the venue. OAR would publish the event with a null
`comp_id`, because it may not leave an event out (R-0049), and would report an error giving the sequence number.

**The event does not say which firm the comp id belongs to.** A consumer that needs the firm keeps its own
list of which comp ids belong to which firm. OAR takes every field from the record it publishes, and that record does
not hold the firm. If OAR looked the firm up in a file, and the file changed before OAR published an event a
second time, the two copies would differ (see above). A firm field can be added later as an optional field, which
is a compatible change (section 6), but the events published before then would not have it.

### 4.6 Prices and quantities

Prices and quantities are published as Avro `string` values, holding the decimal text exactly as the
venue carries it, for example `101.25` or `1500`. The venue carries them this way from end to end:
FIX writes them as decimal text, and the DSL generator maps the FIX types `PRICE`, `QTY`, `AMT` and
`FLOAT` to strings. OAR copies the text into the event unchanged, so no conversion can fail and no
value can be altered.

The venue never needs a price or a quantity as a number. It does no arithmetic with them and does
not store them in a database; it only passes them on. Text is therefore sufficient, and it is also
safer than any numeric type, because none both represents every such value exactly and has no
limit on its size:

- **Binary floating point** cannot represent most decimal fractions exactly. 0.1, for example, has
  no exact binary representation.
- **An integer holding the value multiplied by a fixed factor** is exact but limited. With a 64-bit
  integer and a factor of 1,000,000, the largest whole amount that fits is 9,223,372,036,854, which
  is thirteen digits. Amounts in currencies such as the yen can have sixteen or more significant
  figures.
- **Avro's `decimal` type** fixes a precision and scale in the schema, which imposes the same kind
  of limit, and changing it later is not a compatible change.

The text is in FIX's decimal format: an optional sign, digits, and at most one decimal point, with
no exponent and no limit on the number of digits. Both order gateways check every price and quantity against this format,
and reject an order that fails.

**The check has to be made in the gateways.** OAR itself cannot keep a malformed value out
of the stream: it may not drop an event (R-0049), and refusing to publish one would stop the external record for
every consumer (section 13). The only place a malformed value can be refused
is where it enters the venue, in the gateways.

**What this asks of consumers.** A consumer that needs to calculate or compare with a price parses
the text into an exact decimal type of its own, such as Java's `BigDecimal` or Python's
`decimal.Decimal`. Prices must be compared by value, never as text: `101.25` and `101.250` are the
same price, and the venue passes on whichever form the member sent.

### 4.7 Text {#oar_external_stream_text}

Avro requires every string to be valid UTF-8. If one is not, a consumer may be unable to decode the event, or may read changed
text, depending on its Avro library.

**The order gateways refuse an order or a request to cancel that has a text field which is not valid UTF-8**, with a reply naming the
field (R-0235). The text OAR reads is therefore always valid, and it copies it unchanged. The check is made in the gateways for the
reason given in section 4.6: OAR may not leave an event out. Plain ASCII text is always valid UTF-8, and accented letters and other
characters are accepted when the member sends them in UTF-8. The FIX standard's default is ASCII, so a member keeping to it is never
refused.

### 4.8 Why one record with optional fields

**Why not a choice between several record types.** Avro also
offers a union: a field that holds one of several record types, with a small index in the encoding
saying which. A union of an "added" record, an "amended" record and a "cancelled" record looks
tidy. But adding a fourth kind of event later means adding a fourth choice to the union, and a
program built before that change cannot decode an event that uses the new choice. The full
compatibility rule in section 6 would therefore refuse that change. With one record, a new kind of
event is a new enum symbol and some new optional fields, and both changes are compatible in both
directions.

---

## 5. Declaring topics and generating the Avro schema from the DSL

### 5.1 Which topics exist

Which topics exist in the external messaging system, and which message type each one carries, is part
of the design, not configuration. It changes only through a release, like the schemas. The topics
are declared in the DSL, in the same way `applications/pubsub.dsl` declares the venue's own topics
and their member messages:

```
external_topic order_events {
    OrderEvent
}
```

The generator produces the list of declared topics and their message types for the C++ code, for
the deploy step and for the release artefact. Consumers therefore receive, with each release, the
list of topics that exist and the schema each one carries.

**Each topic carries exactly one message type.** Where several kinds of event must stay in order
relative to each other, they share a topic, and that topic's message type is an envelope such as
`OrderEvent`. One message type for each topic works identically on Pulsar and Kafka, keeps each
topic's full compatibility check switched on in both, and uses the Kafka registries' default subject
naming, which most consumers and tools assume. Section 4.3 explains why several record types on one
topic would not. The rule also makes the ordering promise explicit: events on different
topics have no guaranteed order relative to each other, so which topic an event goes to is a
reviewed design decision.

What each declared topic is called in a particular deployment is configuration, described in
section 10.

### 5.2 Generating the schema and the encoder

`OrderEvent` is declared in a DSL file that belongs to OAR, with a version number in the usual
`version=N` form. A new output of the DSL generator, written in Python alongside the existing Java
output in `python/dsl/generator_java.py`, produces two things from it:

- the Avro schema, as a `.avsc` file;
- a C++ encoder that writes an `OrderEvent` in Avro's binary encoding.

The encoder is generated rather than taken from the Avro C++ library. Avro's binary encoding is
simple and fully specified: variable-length integers, length-prefixed strings and bytes, and an
index for each union or enum value. Writing it directly avoids adding the Avro C++ library and its
build requirements to the venue.

**The encoder does not need to keep up with changes to Avro, because the encoding does not change.**
Avro's binary encoding has been the same since Avro 1.0. What later versions added, such as logical
types for dates, timestamps and decimals, are annotations on the existing types: a timestamp is still
written as a `long`. A generated encoder written today writes what every Avro library, old or new,
reads. That the generator might one day have to follow a change to the encoding is a concern in
theory only; it would take a new major version of the Avro specification, which every Avro library
would have to follow too.

Those build requirements are about to grow. The Avro C++ library's next major version replaces the
fmt library with the standard library's `std::format` and requires C++20
([AVRO-4260](https://issues.apache.org/jira/browse/AVRO-4260)). gcc 8.5 on RHEL8 cannot compile
that: the standard library first has `std::format` in GCC 13. A venue that depended on the Avro C++
library would be held to Avro 1.12 on RHEL8.

**The encoder is checked against Avro's own library.** A test encodes events with the generated
encoder, decodes them with the Avro C++ library using the generated `.avsc` file, and checks that
every field comes back as written, for every kind of event and with every optional field both
present and absent. This is the direct way to catch a mistake in the generator. It makes the Avro C++
library a dependency of that test only, never of the venue; `scripts/build_avro_cpp.sh` builds it
into the third-party directory.

DSL types map to Avro types as follows:

| DSL | Avro |
|-----|------|
| `i8`, `i16`, `i32` | `int` |
| `i64` | `long` |
| `bool` | `boolean` |
| `string` | `string` |
| `bytes` | `bytes` |
| `datetime_ns` | `long`, holding nanoseconds since the Unix epoch |
| `optional T` | a union of `null` and T, with a default of null |
| an enum | an Avro `enum`, whose default symbol is `Unknown` |
| `list<T>` | an Avro `array` of T, with a default of an empty array |

`char` and fixed-length arrays have no equivalent, and the generator refuses them.

**The rules for a DSL file that declares an external topic.** The generator refuses a file that breaks any of them:

- it declares none of the venue's own topics, and the generator makes only the Avro schema and the encoder from it;
- the message a topic carries has a `version` and no `id`, because it is never sent as one of the venue's own messages;
- a record inside that message has neither;
- every message in the file is carried by a topic, directly or inside another message;
- every enum begins with `Unknown`, and its entries are numbered from 0 in order, as Avro numbers them.

`OrderEvent` is declared in `applications/order_activity_recorder/order_events.dsl`. The build writes the schema to
`generated_avro/OrderEvent.avsc` in the build tree, and the encoder to `generated_dsl/order_events.hpp`. The encoder writes through
`external_messaging::AvroBinaryWriter`.

Prices and quantities are strings in the venue's messages, because FIX represents them as decimal
text. `OrderEvent` carries them as text too (section 4.6).

---

### 5.3 Where each definition comes from, and how the event is kept in step with FIX {#oar_external_stream_fix_check}

Two definitions describe an order's progress, and they begin from different files:

| Definition | Written in | What the build makes from it |
|------------|------------|------------------------------|
| The venue's own messages, the new order and the execution report | `applications/fix_orders.dd.xml`, the FIX data dictionary | `fix_orders.dsl`, made by `python/dd_to_dsl`, and from that the C++ messages the gateways, sequencers and matching engines use |
| The event OAR publishes | `applications/order_activity_recorder/order_events.dsl`, written by hand | `OrderEvent.avsc`, the schema consumers use, and `order_events.hpp`, the encoder OAR uses |

OAR receives an execution report of the first kind, and fills in an event of the second from it.

**The event is written by hand because its form is a promise to other people's programs.** Once a version is released, a field can only
be added at its end (section 6.1). The generated messages follow the order and the contents of the data dictionary, so if the event
were generated from them, an ordinary edit to the dictionary could break every consumer. The event also has fields that no FIX
message has, such as the trading day.

**A check in the build compares the two.** `python/tools/schema_checks/check_event_has_fix_fields.py` runs before anything is
compiled. It reads the new order and the execution report made from the data dictionary, and
`OrderEvent`. The build fails if either message has a field the event lacks, unless the field is in a list of those left out on
purpose, each with its reason, such as `AvgPx` because the venue produces no fills. The list is `applications/order_activity_recorder/fix_fields_left_out.toml`. The build also fails if
the list names a field that the event has or that the messages do not, so the list cannot go out of date. Adding a field to the dictionary therefore makes someone
decide whether consumers should have it. The check compares only which fields exist. Whether the matching engine copies each into its
report is checked by a unit test of the engine.

**The schema says where its fields come from.** JSON has no comments, but Avro lets a record and each of its fields carry a
description, in an attribute named `doc`, which programs ignore and people read. They are written in the DSL file, as a
text in quotes after the message's heading and after each field's name, and the generator copies them into the schema. The record's
says that the event is made from the FIX execution report, and the generator adds that the file is generated and which DSL file it is
made from. A field that has a FIX counterpart begins with the FIX name and tag number, such as `FIX SecurityID (tag 48)`, and each of
the others says what it holds.

The check above uses these descriptions to know which FIX field each field of the event holds. It therefore also fails the build if
a description gives a name and a tag number that do not belong together in the data dictionary, if two fields claim the same FIX
field, or if a field has no description.

## 6. How the schema changes over time

### 6.1 The rules for a change

- Add a field only at the end of the record. The same applies to a record inside the event, such as an
  entry in the `parties` list.
- Never remove a field, and never rename one.
- Never change the meaning of a field.
- Add an enum symbol only at the end of the enum's list. Never remove or rename a symbol.
- Give every added field a default, so that a program reading an older event, which lacks the
  field, has a value to use.
- Increase the version number with every change.

A program that resolves schemas matches fields by name, so for such a program the position of a
field does not matter. Adding fields only at the end still costs nothing, and it gives some
protection to a program that decodes without resolving: when the new field is at the end of the
event itself, a program built against the older version reads the fields it knows and leaves the
rest of the bytes unread. The protection goes no further than that. A program built against the
newer version cannot read an older event, because it runs out of bytes. And when the new field is
at the end of a record inside the event, its bytes are in the middle of the event, so a program
that does not resolve misreads everything after them. Section 11 therefore asks every consumer to
resolve.

The build checks these rules (section 6.3), except for a change of meaning, which no program can
detect. A person reviewing the change has to catch that.

**Nothing is reserved in advance for a future use.** Fills are the obvious example: the venue
produces none yet, and when it does, events will need fields to describe them. Those fields are
added then, as optional fields with defaults. Under these rules that is a compatible change in both
directions, so it needs no preparation now and cannot be rushed later: a new release adds the
fields, older consumers ignore them, and newer consumers reading older events get the defaults.
Reserving the fields now would do harm. Their names and types would be fixed before fills are
designed, and because a field is never removed, a reservation that turned out wrong would stay in
the schema for good.

### 6.2 The compatibility rule: full transitive

Avro, Pulsar and the Kafka schema registries share a vocabulary for checking a new version of a
schema against earlier ones:

- **Backward:** a program built against the new version can read events written with the old ones.
- **Forward:** a program built against an old version can read events written with the new one.
- **Full:** both.

Each rule comes in two forms. The plain form checks the new version only against the version
before it. The transitive form checks it against every earlier version.

OAR's schema uses **full transitive**. The programs that consume OAR's events belong to other
people and are upgraded on their own schedules, so old programs read new events. The outside
system retains events and consumers replay them, so new programs read old events written under many
versions. Both directions matter, against every version. The rule must be in place before the first
version is registered, because tightening it later fails against versions already registered.

### 6.3 Released schema files

Every build generates the Avro schema for the version the DSL currently declares, into the build
tree. In addition, the repository holds one file for each version that has been released, for
example:

```
schemas/released/OrderEvent/v1.avsc
schemas/released/OrderEvent/v2.avsc
```

A released file is never edited. Beside them, `schemas/released/released_files.sha256` holds the SHA-256 digest of each, so that the
build finds a file that was edited, removed, or put there by hand.

The checks are made by `python/tools/schema_checks/check_released_schemas.py`. Every build runs it before compiling anything, and
again, for Avro's own rules, once the Java programs are built. Until version 1 is released there is nothing to compare with, and the
checks pass. Version 1 is marked as released when the project releases version 1.0.0, and not before: until then the schema may
still change without a new version.

The build enforces three rules:

1. **If the DSL's version has already been released**, the generated schema must be identical to
   its released file. A change to the DSL without an increase in the version number fails the
   build.
2. **If the DSL's version has not been released yet**, it must be one more than the highest released
   version, and the generated schema must pass two checks: the full transitive check against every
   released file, and the check that fields and symbols are only added at the end, against the
   highest released version. Both are described below.
3. **Making a release** copies the generated schema into `schemas/released/`, in the release
   commit, and records its digest. From then on rule 1 applies to that version. The same program does it, given `--release`, and
   only when every check passes.

**The full transitive check** uses the compatibility checker in Avro's Java library, run from a small
Maven module, `java/avro-schema-compatibility`. No registry is involved: an incompatible change fails on the developer's
machine before any registry or consumer sees it.

**The check that fields and symbols are only added at the end** is the project's own. It is needed
because Avro's compatibility rules are less strict than the rules in section 6.1. Avro asks only
whether one version's events can be decoded with the other version's schema, and it matches fields by
name. Under the full transitive rule it therefore accepts all of these:

- removing an optional field;
- renaming an optional field, which to Avro is one field removed and another added;
- inserting an optional field in the middle of the record;
- putting the fields in a different order.

Both Apicurio Registry 3.4.0 and Karapace 6.2.4 accept all four with their rule set to
`FULL_TRANSITIVE`, so neither registry enforces the rules in section 6.1 either.

The project's check compares the generated schema with the highest released version:

- The new field list must begin with every field of the released version, in the same order, and each
  must have the same name, type and default. Any further fields come after them, and each must have a
  default.
- The same is required of every record inside the event.
- The new version must differ in more than its descriptions (Avro's `doc`). Apicurio takes two schemas that differ only in those to be
  one version, so such a version could be released but not deployed. A description is changed together with the next change to the fields.
- Each enum must begin with every symbol of the released version, in the same order, and must have the
  same default symbol.

When it compares the types of two fields, a record or an enum inside the event counts as the same type
if it passes these same requirements. Comparing with the highest released version alone is enough,
because that version passed the same check against the one before it.

Released files are kept in the repository, not regenerated from old release tags, for two reasons.
A build from a source tarball has no history to regenerate from. And the generator's output layout
may change over time, whereas the text of a released schema is what was registered and must never
change.

### 6.4 What a release contains

The release artefact contains, in its `schemas` directory, every file in `schemas/released/` and the DSL file that declares
`OrderEvent`. It also contains the schema this build writes, whether or not that version has been released, with a list of the topics and of the
message and version each carries. The deploy step reads that list. Consumers need the `.avsc` files, which every Avro library reads. A registry that has lost
its data can be given the schemas again from these files, but not the numbers it had given them, which
events already in Kafka carry. The export described in section 8.2 restores both.

---

## 7. Who may change the schema

OAR is the only producer of `OrderEvent`, and the schema changes only through a release of this
project. A consumer that needs a new field asks for it through the project; it then arrives in a
release, having passed the checks in section 6.

The registry enforces this. Only the deploy step has permission to register versions of OAR's
schema. Consumers are given read-only access, so no consumer, and no developer outside the project,
can register a version.

---

## 8. Registration, and what OAR checks when it starts

A **schema registry** stores schema texts and identifies each one, so that a consumer can find the
writer's schema of any event it reads. **Registration** means storing a schema in the registry.
The registry checks each new version against the compatibility rule and refuses a version that
breaks it.

OAR never registers anything. The deploy step registers every released version, in order, before
OAR is started.

Pulsar and Kafka do this differently, so the two are described separately.

### 8.1 With Pulsar

**The registry is part of the broker.** Pulsar keeps the schema versions of each topic itself. There
is no separate registry process to install, run or back up. If OAR can reach the broker, it can
reach the registry.

**The version travels in the message's metadata.** The broker records the schema version in a
metadata field of each message. The payload is plain Avro with nothing in front of it.

**The deploy step** sets these policies on the namespace OAR publishes to:

| Policy | Setting | Why |
|--------|---------|-----|
| Schema compatibility strategy | `FULL_TRANSITIVE` | Section 6.2. Pulsar's default when nothing is set is `FULL`, which checks only against the previous version. |
| `isAllowAutoUpdateSchema` | false | With it true, which is the default, any producer that connects with a new compatible schema registers it. Registration must be done by the deploy step only. |
| `schemaValidationEnforced` | true | With it false, which is the default, a producer that sends raw bytes with no schema may publish to a topic that has one, and nothing checks what it wrote. |
| `brokerDeleteInactiveTopicsEnabled` | false for this namespace | With it true, which is the default, the broker deletes a topic it considers inactive, and the topic's schema with it. |
| Removal of duplicates by the broker (`set-deduplication`) | off for this namespace | Off is the default, but a broker can be configured to switch it on for every namespace. With it on, the broker discards a message whose sequence identifier is not higher than the last one from the same producer name. The venue's sequence numbers start again at 1 each trading day, so the broker would discard each day's events until the numbers passed the previous day's. |

It then uploads each released version in order with `pulsar-admin schemas upload`.

**Minimum broker version.** Enforcing schema validation broke geo-replication until the fix in
Pulsar pull request 25012. The fix is in Pulsar 4.2.0, 4.1.3, 4.0.9 and 3.0.16. A deployment that
uses geo-replication needs a broker at or above the fixed release on whichever line it runs.

**When OAR starts**, it creates its producer with the schema it was built with, declared as an Avro
schema. The producer's name is the producer identity, and each message's sequence identifier is the
venue's sequence number. The broker recognises the schema as the registered version. If that
version was never uploaded, creating the producer fails, and OAR refuses to start and logs an
error.

### 8.2 With Kafka

**The registry is a separate process.** Apache Kafka has no schema registry. The registries in use
implement an HTTP interface with JSON bodies that Confluent defined for its own registry. OAR
uses **Apicurio Registry**, which implements that interface and has the Apache 2.0 licence. OAR and its
consumers use only Confluent's interface, which Apicurio serves at the path `/apis/ccompat/v7`, so
nothing in them depends on which registry is running.

[schema_registry.md](../operations/schema_registry.md) tells whoever runs the registry how to install, check, restore and upgrade it.

**What Apicurio needs.** These are the results of running Apicurio Registry 3.4.0 in the Rocky 8
container with no network, against Kafka 4.3.1:

- **Installation.** It is one release file, `apicurio-registry-app-3.4.0-all.tar.gz`, which is unpacked
  and run. It downloads nothing.
- **Java 21.** It does not start on Java 17, which the rest of this project uses. RHEL8 packages
  Java 21 as `java-21-openjdk-headless`, and the two can be installed side by side.
- **Where it keeps its data.** By default it keeps everything in memory, and loses it when it stops. It
  is therefore configured to keep its data in Kafka (`apicurio.storage.kind=kafkasql`), which avoids
  running a database for it. Its schemas, their numbers and the compatibility rules were all present
  after a restart. Its Kafka topics must be stored on as many machines as OAR's events are, because the
  events cannot be decoded without them.
- **Starting.** It took between 16 and 25 seconds to become usable. For about the last three seconds of
  that it already answered requests, but had not finished reading its data back from Kafka, and it
  answered "not found" (HTTP status 404) for schemas it held. A separate address,
  `/health/ready` on port 9000, reports success only once the data has been read.
- **Memory.** About 470 MB.
- **Passwords.** It has no list of users and passwords of its own. It takes the user's identity either
  from a login server that implements OpenID Connect, or from HTTP headers added by a web server that
  stands in front of it and checks the password. OAR's deployment uses a web server, because it is
  much less to run than a login server. The web server is described next.

**The web server in front of Apicurio is Apache httpd 2.4**, the version RHEL8's own repository provides, with its
`mod_ssl` package for encrypted connections. It runs on the same machine as Apicurio. The deploy step, OAR and
the consumers all connect to httpd, and never to Apicurio itself.

- **Connections are encrypted**, with TLS 1.2 or later. Each client checks httpd's certificate against the
  certificate authority named in its own configuration.
- **httpd checks the user name and password** against a file of users and password hashes, made with its
  `htpasswd` command. Whoever runs the system keeps that file. It is not part of this repository or of a release.
- **httpd tells Apicurio who the user is**, in the headers `X-Forwarded-User` and `X-Forwarded-Groups`. The deploy
  step's user is given Apicurio's administrator role, `sr-admin`. Every other user, OAR included, is given the
  read-only role, `sr-readonly`. httpd sets both headers itself on every request, replacing whatever the client
  sent under those names, and does not pass the password on.
- **httpd passes on two paths only:** `/apis/` and `/health/ready`. The second is served by Apicurio on a separate
  port, 9000, and the deploy step needs it to know when Apicurio is ready.
- **Apicurio accepts connections only from its own machine**, on both its ports (`quarkus.http.host` and
  `quarkus.management.host` set to `127.0.0.1`), because it believes whatever the headers say. A program
  running on that machine can still reach it directly, so only administrators may have access to the machine.

This arrangement was run in the Rocky 8 container, with the client in a second container standing for another
machine. The deploy step's user could register schemas and fetch the export. A consumer's user could read schemas
and nothing else, and adding false `X-Forwarded-User` and `X-Forwarded-Groups` headers to its requests gained it
nothing. A wrong password, an unknown user, a missing password, a certificate from an unknown authority and an
unencrypted connection were all refused, and neither of Apicurio's own ports could be reached from the second
container.

**Why not Karapace**, the other registry under the Apache 2.0 licence. Version 6.2.4 gave the same
answers to the same schema changes, uses less memory, about 140 MB, and has its own file of users and
passwords. But it is published only as source code. It needs 94 Python packages, among them a modified
copy of Avro and an extension written in Go, and building them needs a network. Every upgrade would
have to be built on a separate Rocky 8 machine and carried to the target.

**The registry's numbers.** The registry groups the versions of one schema under a name it calls a
subject. Because each topic carries one message type (section 5.1), each topic has one subject,
named after the topic's full name with `-value` added, for example `prod.venue.order_events-value`.
This is the registries' default naming. Each registered version is given a number that is unique
across the whole registry. That number is what identifies the writer's schema of an event.

**The number travels at the front of the payload.** Each payload starts with five bytes: a byte of
0, then the registry's number as a big-endian signed 32-bit integer. This is the arrangement the
registries' serializers use, and every Java deserializer and Kafka tool that works with a registry
understands it.

The trading day, the sequence number and the producer identity travel in Kafka record headers, separately from the
schema. The headers are named `trading_day`, `seq_no` and `producer_identity`. Each holds text, and the two numbers are written in
decimal digits, so that any Kafka tool can show them and a consumer in any language can read them.

**The deploy step** first waits until Apicurio's `/health/ready` address reports success. Then, for each
message type OAR writes, it:

1. Sets the subject's compatibility rule to `FULL_TRANSITIVE`.
2. Registers each released version in order, leaving alone those already registered, so running the deploy step
   again is harmless. If the registry refuses a version as incompatible, the deploy stops with an error.
3. Checks, for each version, that the registry holds this release's schema, with the same text, under that version.
   If it does not, something else has been registered under that subject, and the deploy stops.
4. Writes the result, after it has saved the export described below, at the end of OAR's configuration:

```toml
[[external_messaging.kafka.schemas]]
message = "OrderEvent"
version = 3
registry_id = 17
```

**The deploy step then saves an export of the registry.** Events already in Kafka carry the numbers Apicurio
gave to their schemas. If Apicurio's data were lost and the released schema files registered again, Apicurio
could give them different numbers, and the older events could then not be decoded, or would be decoded with the
wrong schema. Asking Apicurio 3.4.0 for a chosen number through Confluent's interface does not help: it reports
success and uses a different number. Its own export does: an export loaded into an empty Apicurio kept every
number and the compatibility rules.

- The deploy step fetches the export from `/apis/registry/v3/admin/export`, which is part of Apicurio's own
  interface, not Confluent's. It is one zip file, holding everything in the registry.
- It writes the file to the directory the environment file names, `export_directory` in
  `[schema_registry_administrator]`, under a name containing the date and time, so that it never overwrites an
  earlier export. It checks that it can write there before it registers anything. If it cannot save the
  export, the deploy stops with an error.
- Schemas are registered only by the deploy step, so the latest export is always up to date.
- The directory must survive the loss of the Kafka machines. Whoever runs the system arranges that, by putting
  it on another machine or including it in the normal backups.

**Restoring a registry that has lost its data.** An administrator loads the latest export into the empty Apicurio,
through `/apis/registry/v3/admin/import`, before anything is registered in it. The request carries the headers
`X-Registry-Preserve-GlobalId: true` and `X-Registry-Preserve-ContentId: true`, which ask Apicurio to keep the
numbers:

```bash
curl --cacert <certificate authority> --user deployment --data-binary @<the export> \
     --header 'Content-Type: application/zip' \
     --header 'X-Registry-Preserve-GlobalId: true' --header 'X-Registry-Preserve-ContentId: true' \
     https://<registry>/apis/registry/v3/admin/import
```

**The deploy step does not register schemas in a registry that has lost its data**, because that would give them
new numbers. Before it registers anything, it checks whether the export directory holds an export while the
registry has no schema for OAR's topic. If so, it stops with an error saying that the export must be loaded first.

**A version that has not been released is registered only in a development environment**, whose file says
`register_unreleased_schemas = true` in `[schema_registry_administrator]`. Until a version is released it may still change, and what
has been registered can never be taken back. Any other environment refuses to deploy such a release. If an unreleased version does
change after a development environment has registered it, the next deployment there is refused. The remedy is to remove that
environment's Kafka data and the exports of its registry, and to deploy again.

**How the deploy step reaches the registry.** It connects as the user that `[schema_registry_administrator]` names, whose password
comes from an environment variable. The address, `url` in `[oar.kafka.registry]`, is the one OAR uses too. It ends with
`/apis/ccompat/v7`, and the deploy step works out Apicurio's own addresses from what comes before that. Both refuse a web server whose
certificate was not signed by the configured authority, or does not name the host in the address, before they send a password.

**The development environment runs a registry of its own,** as the components `schema_registry`, which is Apicurio, and
`schema_registry_web_server`, which is httpd. `scripts/development_schema_registry.py` describes them, and the environment file's
`[schema_registry]` section holds their settings. They need an unpacked Apicurio release, whose directory the environment variable
`PUBSUB_APICURIO_DIRECTORY` names, Java 21, and httpd with `mod_ssl`. Before `devenv.py` starts OAR it waits for this registry to be ready, so
that OAR can check its schema. If the registry does not become ready, `devenv.py` says so and starts OAR.

`scripts/schema_registry_test.py` tests all of this with a real Kafka, Apicurio and httpd. It is not part of the build, because it
needs their releases.

An OAR binary writes exactly one version of each message type: the version compiled into it. So its
configuration holds one entry for each message type it writes. It never needs the numbers of older
versions. A consumer reading an older event finds that event's number in the event itself.

**When OAR starts:**

1. **It checks its configuration against itself, without using the network.** For each message
   type compiled into OAR, the configuration's entry must exist and must name the version compiled
   in. If it does not, the configuration came from a different release's deploy. OAR refuses to
   start and logs an error.
2. **It checks with the registry, if the registry can be reached.** It fetches the schema for each
   configured number and compares it with the schema compiled in, which the DSL generator puts in the header that encodes the events.
   The comparison is of the text, ignoring only the white space that lays it out. Apicurio gives back exactly the text that was
   registered, and the deploy step checks that it does. If the schemas differ, OAR refuses to
   start and logs an error. Publishing would label every event with the wrong schema, and every
   consumer would misread every event, which is worse than not publishing. If the registry cannot
   be reached within `startup_check_timeout`, or refuses OAR's password, OAR logs a warning and continues, because check 1 has already
   shown that the configuration came from the matching deploy.
   **If the registry answers that it has no schema with the configured number**, OAR asks again until
   the check's limit of time (`startup_check_timeout`) has passed, because Apicurio gives that answer
   for a few seconds while it starts, for schemas it does hold. If the answer is still the same then,
   the registry has probably lost its data. OAR logs an error and publishes. Check 1 has already shown
   that the number is the one the deploy step was given for this schema, so the events are labelled
   correctly. A consumer that does not already hold the schema cannot decode them until the registry
   has been repaired with the same numbers, as described below. That delays some consumers,
   whereas refusing to start would delay every consumer.
3. **It publishes.** Every payload starts with a byte of 0 and the four bytes of the configured
   number.

OAR asks with libcurl, the operating system's own version of it. librdkafka already needs libcurl on every machine OAR runs on.

OAR contacts the registry only in check 2, so a registry that is down, or has lost its data, when OAR
restarts does not stop OAR publishing. This matters because every consumer is delayed while OAR cannot publish.

**The producer must be idempotent.** librdkafka's `enable.idempotence` setting defaults to false.
Without it, a send that fails and is retried can land after later sends, and events are then out of
order. The Kafka implementation sets it to true.

Idempotence here keeps events in order and stops a retried send being stored twice **while one
producer is running**. It does not prevent duplicates across a restart of OAR or a change of leader:
the new producer is a different producer to Kafka, and it publishes again from its resume position.
Those duplicates are expected, and consumers discard them (section 11).

**Kafka transactions are not used.** Transactions are the Kafka feature for writing to several
places atomically, and are often suggested for removing duplicates. They are not used, for three
reasons:

- **They would not remove OAR's duplicates by themselves.** A transaction removes duplicates only
  when the producer's read position is stored in Kafka, inside the same transaction as the events
  it produced. OAR reads from the matching engine publisher, not from Kafka, and its position is
  kept there (section 2). Moving it into Kafka would make the design work differently on Kafka and
  on Pulsar, which the interface in section 3 exists to prevent.
- **They would make every consumer depend on a setting.** Only a consumer reading with
  `isolation.level=read_committed` is protected. A consumer left at the default sees every event,
  including those of transactions that were abandoned. Consumers must discard duplicates anyway
  (R-0050), so transactions would add a second rule for them to get right, not replace the first.
- **They would lengthen the time to confirmation.** Each transaction ends with a commit, an extra
  exchange with the brokers, before its events are visible to those consumers. The time from
  publish to confirmation is what OAR's backlog depends on (section 13).

So the design accepts duplicates and makes them cheap to discard (section 11), on Kafka and Pulsar
alike, as [oar_bus_deduplication.md](oar_bus_deduplication.md) concludes.

---

## 9. Keeping events in order

Both Pulsar and Kafka keep events in order only within one partition. OAR publishes to a topic with
**one partition**: a non-partitioned topic in Pulsar, a topic created with one partition in Kafka.

**Why one partition, stated plainly.** Consumers need the events of the whole venue in one order, not
only the events of each instrument in order, and only one partition gives them that. Several
partitions keyed by instrument would keep each instrument's events in order, but the order between
instruments would be lost, and consumers could not rebuild it, because the sequence numbers on the
topic have gaps. The rest of this section explains each part of that.

Consumers of order events need three kinds of order:

- within an order, because a cancellation must follow the order it cancels;
- within an instrument, because anyone rebuilding the order book needs the order in which orders
  arrived at each price;
- across the whole venue, for anyone reconstructing exactly what happened, for example across one
  member's activity in several instruments.

One partition provides all three. Several partitions would provide only what the key preserves.
Consumers cannot reliably merge several partitions back into one order using the sequence number,
because the sequence numbers on the topic have gaps: the venue numbers other records, such as
execution reports, from the same sequence. A consumer therefore cannot tell whether it is waiting
for a missing event or whether that number was never going to appear on the topic.

The cost of one partition is that a single consuming application cannot spread its reading of the
topic across several processes. One partition has been measured to accept about a million events a second on the
development machine (section 10.10), ten times what section 10.9 requires.

**If one partition is ever not enough.** Should the venue's event rate ever outgrow one partition,
which is not expected (see above), the choice would be between two losses, and it would be made
deliberately, not by adding partitions to the existing topic:

- **Several partitions, keyed by instrument.** Each instrument's events stay in order; the order
  across the venue is lost, and consumers that need it can no longer have it.
- **Several topics**, for example one for each group of instruments, each with one partition. The
  same loss, made visible in the topic layout.

The key is already the instrument, so that the first option keeps order within each instrument if it
is ever taken. But the number of partitions of a topic is fixed when the topic is created, and the
deploy step refuses a topic whose number of partitions differs (section 10.5): adding partitions to
a live topic moves keys between partitions, and order is lost at the moment of the change.

A Pulsar consumer that needs the events in order must use an Exclusive or Failover subscription.
A Shared subscription does not keep order.

---

## 10. Configuration

### 10.1 The principles

**Two different things are configured, at different times.** OAR's own configuration says how OAR
reaches the external messaging system and identifies itself, and OAR reads it when it starts. The
setup of the external messaging system says how each topic is kept: for how long, in how many
copies, and under which schema policies. The deploy step applies and checks that setup before OAR
starts. OAR never creates or changes a topic. A producer allowed to create topics creates one with
default settings whenever a name is mistyped.

**Settings that decide correctness are not configuration.** A setting that, if wrong, would lose
events, duplicate them unnecessarily or put them out of order is fixed in the code, with a comment
saying why. A value that must always be the same is not a choice, and offering it as one only
creates a way to get it wrong.

**Only what really differs between deployments is configured,** under names in this project's
vocabulary rather than the client library's property names. Each value is typed. Time limits are
duration strings such as `"30s"`, as elsewhere in the venue's configuration.

**There is no way to pass client library properties through.** librdkafka alone has well over a
hundred properties. A section that forwards any key straight to the library lets the configuration
override the settings that decide correctness, and nobody can tell from the file which keys matter.
If a deployment needs a different value for some tuning setting, and a measurement shows it, that
setting is added as a named setting.

**Everything is checked when the program starts.** An unknown key, a missing key, a malformed
address or a file that does not exist is reported with the file, the key and what was wrong, and
the program refuses to start. Nothing is left to be discovered at the first publish, where it would
appear as a client library error minutes later. Section 10.7 describes how unknown keys are found.

**Secrets are never in the file.** Passwords and tokens come from an environment variable, or from
a file whose name the configuration gives. Certificates and keys are given as file paths. This is
how the venue already handles its database password and the FIX gateways' certificates.

**A replaced certificate, key or password takes effect when the program restarts.** The client
libraries read them when the connection is made, so replacing one means restarting OAR. That is a
routine event: R-0052 requires that it does not stop trading, and a restart that fits within
`backlog_alarm_after` raises no alarm (section 13.2). With two instances, the follower is restarted first, then the leader;
the leader's restart moves the lead to the follower.

**Each environment's values live in one place:** that environment's file under `environments/`,
through the `${...}` substitution every other component's configuration already uses.

**The program logs the configuration it is actually using** when it starts, with secrets replaced
by asterisks. The question "what is it actually connected to" is then answered by the log.

### 10.2 A program's own configuration

A program that uses the external messaging library has an `[external_messaging]` section. It says
which system to use, which declared topics the program produces to and consumes from, and how to
reach and authenticate to the system. Only the section for the chosen system needs to be present.

The topics are TOML arrays of declared topic names. There are two lists, because one program may
both produce and consume:

- `producer_topics`: the topics the program writes to;
- `consumer_topics`: the topics the program reads from.

Neither list contains full topic names. Every declared topic's full name is built from one naming
setting for the environment: a prefix for Kafka, or a tenant and namespace for Pulsar. Adding a
topic therefore means one declaration in the DSL and a release, and no configuration file in any
environment changes.

OAR's configuration, which only produces:

```toml
[external_messaging]
# Which implementation to use: "pulsar", "kafka" or "test". It must be one compiled into this
# binary; the program refuses to start and says which ones are available if it is not.
system = "${oar_external_messaging_system}"

# The identity every event carries, and that consumers use with the trading day and the
# sequence number to recognise a duplicate. It must be the same on the primary and the secondary instance, so it comes from
# the environment file and never from the host name or the instance's role.
producer_identity = "${oar_producer_identity}"

producer_topics = ["order_events"]

# How long a publish may wait for the external messaging system to confirm it before it is treated
# as failed, and OAR resumes after the last event stored. It must be comfortably
# shorter than the age at which the publisher reports that OAR is behind (section 13.2). OAR enforces this limit itself;
# the client library is never given a limit of its own (section 13.5).
confirmation_timeout = "30s"

# How long OAR waits after a failed publish before it asks what the last event stored is and publishes
# again after it (section 13.5). A tuning setting; it must be much shorter than the age at which the publisher
# reports that OAR is behind (section 13.2), so that OAR has many attempts before that.
retry_delay = "500ms"

# How long OAR may be unable to store events before it tells a person, at Critical (section 13.7). It should be
# longer than the external messaging system takes to restart, so that a restart raises no alarm.
cannot_store_alarm_after = "60s"

# Back-pressure (section 13.4). The number of events OAR has handed to the client library and not yet
# had confirmed. Above the high watermark OAR stops reading from the matching engine publisher; below
# the low watermark it reads again. The high watermark must be below the client library's own limit
# on unconfirmed events, so that the library never has to refuse one. Section 13.4 gives the reasons for
# these values.
unconfirmed_high_watermark = 50000
unconfirmed_low_watermark = 25000

[external_messaging.pulsar]
# One or more brokers, as a Pulsar service address.
service_url = "${oar_pulsar_service_url}"
# Every declared topic is created as persistent://<tenant>/<namespace>/<declared name>.
tenant = "${external_messaging_pulsar_tenant}"
namespace = "${external_messaging_pulsar_namespace}"
trusted_certificates_file = "${oar_pulsar_trusted_certificates_file}"
# "token" (a JSON Web Token held in a file) or "tls_certificate".
authentication = "token"
token_file = "${oar_pulsar_token_file}"

[external_messaging.kafka]
bootstrap_servers = ${oar_kafka_bootstrap_servers}
# Every declared topic is named <prefix><declared name>, for example "prod.venue.order_events".
topic_prefix = "${external_messaging_kafka_topic_prefix}"
trusted_certificates_file = "${oar_kafka_trusted_certificates_file}"
# "scram_sha_512" or "tls_certificate"; or "kerberos", where that is built in.
authentication = "scram_sha_512"
username = "${oar_kafka_username}"
password_environment_variable = "PUBSUB_OAR_KAFKA_PASSWORD"
# Whether events are compressed before they are sent to Kafka. When true, the compression is always lz4; there is no setting
# that chooses another kind (section 10.6). It can be changed at any time, and takes effect when the program is restarted.
compress_events = true

[external_messaging.kafka.registry]
# Where the registry serves Confluent's interface, for example "https://registry:8443/apis/ccompat/v7".
url = "${oar_kafka_registry_url}"
trusted_certificates_file = "${oar_kafka_registry_trusted_certificates_file}"
username = "${oar_kafka_registry_username}"
password_environment_variable = "PUBSUB_OAR_KAFKA_REGISTRY_PASSWORD"
# How long the startup check waits for the registry to answer with the schema before carrying on without it.
startup_check_timeout = "5s"

# Written by the deploy step, never by hand: one entry for each message type the program writes.
[[external_messaging.kafka.schemas]]
message = "OrderEvent"
version = 3
registry_id = 17
```

Pulsar is authenticated with a token or a TLS client certificate; Kafka
with SCRAM, which the venue already uses for its own logins, or a TLS client certificate. A program built with the CMake option
`ENABLE_KAFKA_KERBEROS` can also log in to Kafka with Kerberos. No deployment uses it.

**Logging in to Kafka with Kerberos.** Kerberos has a server that knows a key for each program. A program proves to that server that it
has its key, and is given a ticket that is good for a limited time, often some hours. It shows Kafka the ticket. The connection is
encrypted, and Kafka's certificate is checked, as with the other two choices. Kerberos replaces this part of `[external_messaging.kafka]`:

```toml
authentication = "kerberos"
# The program's Kerberos name, which Kerberos calls its principal.
kerberos_principal = "oar@EXAMPLE.ORG"
# The file that holds the program's key, which Kerberos calls a keytab.
kerberos_keytab_file = "/etc/pubsub/oar.keytab"
# How often the ticket is renewed. At most 24 hours, and it has to be shorter than the life of a ticket.
kerberos_renewal_interval = "60s"
```

- The environment variable `KRB5CCNAME` has to name the file in which the program keeps its tickets. Without it Kerberos uses one file under
  `/tmp` for every program of the same user, so OAR refuses to start.
- Kafka's own Kerberos name has to begin with `kafka/`, followed by the name of the host.
- librdkafka does not renew the ticket itself. It runs the program `kinit`, through the shell, when the client is made and then once in each
  interval. So `kinit` has to be installed, and OAR refuses a principal or a file name that holds anything the shell would act on.
- **Each renewal sends the program a SIGCHLD signal**, because librdkafka runs `kinit` with the C library's `system()`, and the kernel tells a process
  when a child of its own ends. With a renewal every 3 seconds, a program that counted the signals received 8 in 25 seconds. The venue's
  framework does not handle SIGCHLD, so in OAR the signal has no effect. A program with a handler of its own for SIGCHLD has it called
  for a child process it did not start. This is a fault in librdkafka, its issue 4830, and has to be put right there. A program cannot be
  expected to ignore SIGCHLD to avoid it, because many programs need the signal for children of their own.
- The deployment gives permissions only to a program that logs in with a user name and password (section 10.5), so it refuses an OAR
  configured for Kerberos. Somebody has to give such a program's Kerberos user its permissions by hand.

### 10.3 The settings a consumer adds

A program that consumes adds three settings, stated once for the program, not once for each topic:

```toml
[external_messaging]
consumer_topics = ["order_events"]
# What Kafka calls a consumer group and Pulsar calls a subscription. It must stay the same across
# restarts, because it is how the external messaging system remembers how far the program has read.
consumer_name = "oar_output_checker"
# Where to start reading when the external messaging system holds no position for this consumer:
# "oldest" (the oldest retained event) or "newest".
start_when_no_saved_position = "oldest"
```

The topic that holds events the consumer could not process (section 11) is named from the topic and
the consumer name, for example `order_events.oar_output_checker.dead_letter`, and needs no setting.
The Pulsar subscription type is not configurable: it is always Exclusive or Failover, because a
Shared subscription does not keep order.

### 10.4 What the program checks against the declared topics

When the program starts, it checks both topic lists against the declared topics and against its own
code, and refuses to start if they disagree:

- every listed topic must be declared;
- a producer topic's message type must be one the program is built to produce, and a consumer
  topic's message type must be one it can decode;
- every topic the program's code produces to must be listed.

The last check matters for OAR. If `order_events` were left out of OAR's `producer_topics`, OAR
would publish no order events at all, which is the loss R-0049 forbids. For OAR the list can never
be shorter than what the code does; its value is in the permissions it lets the deploy step grant
(section 10.5) and in what it tells a reader.

### 10.5 The setup of the external messaging system

The setup is divided between the deploy step and whoever runs the external messaging system.

**What the deploy step does.** For every declared topic, the deploy step creates the topic if it
is missing, and refuses to continue if an existing topic differs from what the design requires. It
never changes a live topic silently. Changing the number of partitions of an existing topic, for
example, would break ordering. The deploy step fixes these, and none of them is configurable:

- one partition, or a non-partitioned topic in Pulsar;
- the schema policies of section 8;
- the released schema versions, registered in order.

**Permissions.** From each program's `producer_topics` and `consumer_topics`, the deploy step grants
that program's identity permission to write exactly its producer topics and read exactly its
consumer topics, and nothing else. A producer is also granted permission to read its own producer
topics, because OAR finds where to resume by reading the last event it stored (section 12.1). A consumer is also granted permission to
save its position under its own name, and to write to its topic for events it cannot process, which the deploy step creates and checks as it
does the others. It cannot write to the topic it reads.

**What whoever runs the external messaging system decides.** How the system stores events is
decided and configured by whoever runs it, not by this project, because it depends on things
outside the venue: the machines the system runs on, and obligations such as how long records must
be kept for regulatory reasons. That covers three things:

- **Retention:** how long events are kept. In the development environment, where the project runs
  its own broker, retention is seven days.
- **Disks.** Each Kafka machine needs a disk that can write events faster than they arrive, and a separate disk for its
  controller's records (section 10.10).
- **Copies on separate machines.** Kafka and Pulsar each run on several machines, and store each
  event on more than one of them, so that an event is not lost when one machine fails. Two numbers
  control this: how many machines store each event, and how many of them must have stored it before
  the producer is told the event is stored. In Kafka these are the topic's replication factor and
  its `min.insync.replicas`; in Pulsar, the namespace's ensemble size, write quorum and
  acknowledgement quorum.

**How the deploy step reaches Kafka.** It runs the command-line tools of a Kafka release, whose directory the environment
variable `PUBSUB_KAFKA_DIRECTORY` names on the machine where the deployment runs. They need Java 17 or later. It connects
as the Kafka user that the environment file's `[kafka_administrator]` section names, whose password comes from an environment
variable. That user has to be allowed to create topics, read their settings and give permissions. OAR's own user is never
used for this, because it may only write to its topic and read it.

When the deploy step creates a topic, it creates it with the storage settings the system's
administrator has configured as defaults: in Kafka, the brokers' default replication factor; in
Pulsar, the namespace's policies.

**What the deploy step checks, without changing anything.** Some of the systems' settings can lose
events that OAR has been told are stored, which is the loss R-0049 forbids, and one Kafka setting can
stop OAR publishing altogether. The deploy step reads each topic's settings, and refuses to continue
if any of these applies, saying what its administrator must change:

- **Only one machine must store an event before it is confirmed.** Kafka's `min.insync.replicas`
  defaults to 1. With it, OAR can be told an event is stored while one machine holds it, and if that
  machine then fails, the event is gone after OAR has moved past it. The same applies to a Pulsar
  acknowledgement quorum of 1. A single-machine development environment is the exception, and says
  so in its environment file (`single_machine = true` in `[kafka_administrator]`).
- **A Kafka topic that stops accepting events when one machine fails.** Kafka confirms an event only while at least
  `min.insync.replicas` machines hold the topic, so the topic's replication factor has to be the larger of the two numbers.
  If they are equal, the failure of any one machine stops OAR publishing. If the replication factor is the smaller, no event
  can be stored at all. On a single machine they may be equal.
- **A Kafka topic that is compacted.** With `cleanup.policy` set to `compact`, Kafka removes every event but the latest for each
  key, so events would disappear although they had been confirmed. It has to be `delete`, which is the default and removes events
  only by age or size.
- **A Kafka topic that may be led by a machine that lacks events.** With `unclean.leader.election.enable` true, if every
  machine that holds all of a topic's events is down, Kafka lets one that missed some take over, and the events it missed are
  gone, although OAR was told they were stored. It is false by default, and has to stay false.
- **A Pulsar topic with no retention policy at all.** By default Pulsar deletes an event once every
  subscription has acknowledged it, and keeps nothing for a topic with no subscriptions. Events OAR
  publishes before any consumer subscribes would be discarded.
- **A Kafka topic that may refuse OAR's batches.** Kafka's `max.message.bytes` limits the size of a
  whole batch of events, not of one event. Kafka refuses a larger batch however often it is sent, so
  OAR would stop publishing until somebody changed the topic (section 12.2). OAR's batches are up to
  1000000 bytes (`batch.size`, section 10.6). The deploy step requires the limit to be at least
  1048588 bytes, which is Kafka's default and leaves room above OAR's largest batch. The value it
  reads is the one in force for the topic, whether it was set on the topic or comes from the brokers'
  `message.max.bytes`.

These checks are made when a release is deployed. If a setting is changed afterwards, the next deploy
finds it. Until then, a limit lowered too far shows itself as the `MSG_SIZE_TOO_LARGE` error of
section 13.5, which names the topic and its limit.

The deploy step checks a topic it has just created as well as one it finds, because the brokers' defaults may be wrong. It
reports everything that is wrong at once, and gives OAR permission to use a topic only after the topic has passed.

Every error the deploy step reports about a topic names the topic concerned.

**The development environment runs a Kafka of its own,** as the component `kafka`, which `scripts/development_kafka.py` describes. The
deploy step makes its certificates, its configuration and its users from the environment file's `[kafka_server]` section, and starts it
for as long as it needs to set up the topic. `devenv.py` then starts and stops it with the venue. Its events are kept when it stops.
An environment that uses a Kafka run by somebody else has no such component and no such section.

**Whether an environment runs OAR** is one setting, `enabled` in the `[oar]` section of its environment file. When it is false,
OAR's configuration is still written, but the deploy step does nothing to Kafka or the schema registry, and `devenv.py` starts none of
them. The development environment runs OAR, and production runs it too. `environments/prod.toml` is a placeholder that does not
yet have the matching engine publishers OAR reads from, and says so.

`scripts/kafka_deployment_test.py` tests all of this with a real Kafka, including a topic with each setting wrong in turn. It is not
part of the build, because it needs a Kafka release.

### 10.6 How librdkafka's properties are set

The Kafka implementation is the only place where librdkafka's property names appear. It sets every
property from one of four sources, and the tables below say which. The defaults shown are those of
librdkafka's current `CONFIGURATION.md`; they change between versions, so they are checked again
against the version the build pins.

- **Fixed:** set in the code, with a comment giving the reason.
- **Named:** taken from a named setting in section 10.2 or 10.3.
- **Derived:** worked out from other settings.
- **Tuning:** set in the code at a chosen value, and made a named setting only if a measurement
  shows that some deployment needs a different value.

Connection and security:

| Property | librdkafka default | Source | Value |
|----------|--------------------|--------|-------|
| `bootstrap.servers` | empty | Named | `bootstrap_servers` |
| `client.id` | `rdkafka` | Derived | The producer identity, the host name and the process identifier, for example `venue-oar-host1-4242`, so the broker's logs show which process it is |
| `security.protocol` | `plaintext` | Derived | From `authentication` and the certificates; never unencrypted |
| `sasl.mechanisms` | `GSSAPI` (Kerberos) | Named | `authentication` |
| `sasl.username`, `sasl.password` | none | Named | `username`, and the password from `password_environment_variable` |
| `sasl.kerberos.service.name` | `kafka` | Fixed | `kafka`; only with Kerberos, as are the next two |
| `sasl.kerberos.principal`, `sasl.kerberos.keytab` | `kafkaclient`, none | Named | `kerberos_principal` and `kerberos_keytab_file` |
| `sasl.kerberos.min.time.before.relogin` | 60000 ms | Named | `kerberos_renewal_interval` |
| `ssl.ca.location` | platform dependent | Named | `trusted_certificates_file` |
| `ssl.certificate.location`, `ssl.key.location` | none | Named | The client certificate and key, when certificate authentication is chosen |
| `ssl.endpoint.identification.algorithm` | `https` | Fixed | `https`: the broker's certificate must match its host name |
| `enable.ssl.certificate.verification` | true | Fixed | true |

Delivery, which decides correctness:

| Property | librdkafka default | Source | Value |
|----------|--------------------|--------|-------|
| `acks` | -1 (every in-sync copy) | Fixed | -1, set explicitly rather than relying on the default |
| `enable.idempotence` | false | Fixed | true; without it a retried send can land after later sends |
| `max.in.flight.requests.per.connection` | 1000000 | Fixed | 5, the most idempotence allows while keeping order |
| `message.send.max.retries` | 2147483647 | Fixed | Left effectively unlimited; OAR's own limit of time ends retrying |
| `enable.gapless.guarantee` | false | Fixed | true. When Kafka refuses a batch for good, the producer stops with a fatal error instead of going on to store later events, which is the rule of section 2. It does not cover events that run out of time, which is why `message.timeout.ms` is 0. librdkafka marks it experimental, so the tests in section 12.2 are repeated with every new version of librdkafka. |
| `message.timeout.ms` | 300000 | Fixed | 0, meaning that librdkafka never gives up on an event. OAR enforces `confirmation_timeout` itself (section 13.5). With any other value librdkafka can lose events (section 12.2). |
| `partitioner` | `consistent_random` | Fixed | `murmur2`, so that the key always decides the partition, as it does with Kafka's Java library. With one partition it makes no difference |

Tuning:

| Property | librdkafka default | Source | Value |
|----------|--------------------|--------|-------|
| `linger.ms` | 5 | Tuning | 1. How long librdkafka waits to fill a batch (see below). |
| `queue.buffering.max.messages` | 100000 | Tuning | 100000, set explicitly. How many unconfirmed events librdkafka holds. OAR's `unconfirmed_high_watermark` is set below it, so OAR stops reading before the queue fills (section 13.4); if it fills all the same, a publish is refused and handled as section 13.5 describes. |
| `queue.buffering.max.kbytes` | 1048576 | Tuning | The same limit, by size |
| `batch.num.messages` | 10000 | Tuning | The default until a measurement says otherwise |
| `batch.size` | 1000000 | Fixed | 1000000, set explicitly, so that a change of librdkafka's default cannot take OAR's batches over the limit the deploy step checks for (section 10.5) |
| `compression.codec` | none | Named | `lz4` when `compress_events` is true, `none` when it is false (see below) |
| `request.timeout.ms` | 30000 | Tuning | The default |
| `statistics.interval.ms` | 0 (off) | Fixed | 1000. Once a second, librdkafka tells OAR the state of its connection to each broker (section 13.7). |
| `topic.metadata.refresh.interval.ms` | 300000 | Fixed | 10000. How often librdkafka asks the brokers for news of the topic. With the default, a broker that has stopped responding goes unnoticed for minutes while OAR has nothing to publish (section 13.7). |
| `socket.timeout.ms` | 60000 | Fixed | 10000. How long librdkafka waits for an answer before it closes the connection and sends the request again. It is needed together with the setting above (section 13.7), and does not cause events to be lost or stored twice (section 12.2). |
| `socket.connection.setup.timeout.ms` | 30000 | Fixed | 10000. How long a new connection may take, including the exchange that starts encryption. When a broker is frozen its machine still accepts connections, so after the two settings above have closed the old connection, librdkafka opens another and waits this long before it reports the broker as down (section 13.7). |
| `debug` | empty | Named | A diagnostic setting. It switches on librdkafka's internal tracing when a problem is being investigated and affects nothing else. The output goes to the program's own log. |

**librdkafka waits 1 millisecond to fill a batch.** A longer wait puts more events in each batch, which compresses them slightly better,
but it delays every event, even on a quiet day. With lz4, at 100,000 events a second (section 10.10):

- waiting 1 ms, 99% of events were confirmed within 1.5 ms, and each took 115 bytes of disk space;
- waiting 5 ms, librdkafka's default, they were confirmed within 5.6 ms and took 111 bytes;
- not waiting at all, they were confirmed within 0.7 ms and took 144 bytes.

So 1 ms gives nearly all the compression, and leaves more of the 50 ms of section 10.9 for the network, the venue and OAR
itself. A batch is sent sooner if it fills before the wait is over.

**Compression is either lz4 or off.** `compress_events` (section 10.2) is true or false, and does not name the kind of
compression. Every consumer's Kafka library has to support whatever kind is used. If the kind could be chosen in each
environment, a consumer tested against one environment could fail in another. With one kind, a consumer that can read lz4 can
read everything OAR publishes, whichever way the setting is.

- **Why lz4.** It more than halves the disk space and the network traffic, and added no delay that could be measured (section 10.10). On a
  day of 400 million events it takes about 46 GB on each Kafka machine, instead of 99 GB. gzip would take about 30 GB, but
  confirmation took about 2.4 ms longer, and it uses more processor time in OAR and in every consumer. Kafka's own Java library and librdkafka both read lz4.
- **Why it can be turned off.** A consumer may turn out to have a library that cannot read lz4, and
  turning compression off removes one possible cause while a fault is being investigated.
- **It can be changed at any time.** Each batch in Kafka says how it was compressed, so a topic may hold both kinds and
  consumers need no change. This was tested: events were published with lz4, then without compression, then with lz4
  again, and Kafka's Java consumer read all 90,000 back in order. With compression off, the disks need room for
  more than twice as much.

To read the last event stored (section 12.1), OAR uses a second librdkafka client for as long as that takes:

| Property | librdkafka default | Source | Value |
|----------|--------------------|--------|-------|
| `enable.partition.eof` | false | Fixed | true. librdkafka reports the end of the topic, which is how OAR knows that a topic holds no event. |
| `auto.offset.reset` | `largest` (the newest) | Fixed | `latest`. When every event has been removed, the place just before the end no longer exists, and OAR goes to the end. |
| `enable.auto.commit` | true | Fixed | false. OAR saves no position in Kafka. |
| `fetch.wait.max.ms` | 500 | Fixed | 10. Kafka waits this long for an event to arrive before it answers that there are none. |

A consumer adds:

| Property | librdkafka default | Source | Value |
|----------|--------------------|--------|-------|
| `group.id` | empty | Named | `consumer_name` |
| `auto.offset.reset` | `largest` (the newest) | Named | `start_when_no_saved_position` |
| `enable.auto.commit` | true | Fixed | false. With it true, librdkafka records a position in the background whether or not the event has been processed, which loses events the same way section 2 prevents on the producing side. |

### 10.7 How the configuration is read

Reading reuses what exists. `pubsub_itc_fw::TomlConfiguration` already reads strings, booleans,
integers, floating-point numbers, durations, arrays of strings and arrays of tables. The framework already has loaders
for single sections that several components share, such as `MetricsConfigurationLoader`, and they
all read from the one `TomlConfiguration` object the component's own loader created. The external
messaging configuration follows the same pattern: an `ExternalMessagingConfiguration` structure and
an `ExternalMessagingConfigurationLoader`, in the external messaging library, so that every program
that produces or consumes gets the same code and the same checks.

`bootstrap_servers`, `producer_topics` and `consumer_topics` are arrays of strings.

Refusing unknown keys, and reporting every problem at once, apply to every configuration file the
venue reads, not only to this one. They are described in
[configuration_files.md](../framework/configuration_files.md). The external messaging configuration
relies on both. Its loader declares the section for the system that was not chosen as present on
purpose, for example "external_messaging.pulsar: system is kafka".

`deploy.py` already covers the neighbouring case: it refuses to write a configuration that still
contains a `${...}` placeholder with no value.

### 10.8 The first implementation, and the sizes of the deployments

**Kafka is implemented first.** Its storage is simpler to reason about than Pulsar's, which adds a
separate storage layer (Apache BookKeeper) with its own rules. The interface stays independent of
the system, so the Pulsar implementation can follow without changing OAR.

The considerations that were weighed:

- On the target platform, RHEL8 with gcc 8.5, neither client is available at a usable version from
  Red Hat's repositories or EPEL, so both are built from release tarballs. librdkafka is the easier
  build: everything it depends on is packaged for RHEL8. RHEL8's own packaged librdkafka is version
  0.11.4, which is too old to use. The Pulsar C++ client also needs protobuf 3.20 or later, where
  RHEL8 packages 3.5.
- **The version of librdkafka is 2.15.1.** It is the version the experiments of section 12.2 were made with, so what they found holds
  for it. The build scripts name it in the environment variable `RDKAFKA_VERSION`, and the build stops if it is not installed. A
  new version is taken only after `scripts/kafka_client_test.py` has passed with it.
- librdkafka 2.15.1 builds from its release tarball with gcc 8.5 in the Rocky 8 container, with no
  network access, using `scripts/build_librdkafka.sh`. It needs zlib, zstd, curl and OpenSSL 1.1 from the
  system, and so does every machine it runs on. It is built with TLS and SCRAM, which librdkafka implements itself; with every kind of
  compression; and with OAuth, for which it fetches a token from a web server with curl. It is built without Cyrus SASL,
  so Kerberos is not part of it. `scripts/build_librdkafka.sh --kerberos` makes a second build that has it, in a directory of its own.
- librdkafka is built without C11 threads, so that a program using it can run under ThreadSanitizer.
  ThreadSanitizer does not see threads started with C11's `thrd_create`, and a program crashes inside
  ThreadSanitizer in the first of them to allocate memory (librdkafka issue 5418). The Kafka
  implementation is built in the ThreadSanitizer configuration, but librdkafka itself is not built with
  ThreadSanitizer, so races inside it are not looked for. Section 3.3 explains how the hand-over of
  confirmations to OAR's thread is checked.
- A pull request to librdkafka cannot be approved until the contributor has signed Confluent's
  contributor licence agreement, whose text is not published where it can be read beforehand. The
  Pulsar C++ client is an Apache Software Foundation project, where an ordinary pull request needs
  no signature.
- Pulsar's registry is part of the broker. Kafka needs a separate registry process.

**The sizes of the deployments:**

| Environment | Kafka machines | What it survives |
|-------------|----------------|------------------|
| Development | 1 | Nothing. It exists to develop and test against, and its environment file says that it is a single machine, which is the one case where the deploy step accepts a single copy of each event as confirmed (section 10.5). |
| Production | 3 at each site | The death of any one machine, without losing a confirmed event and without stopping publishing. |

On three machines, each machine runs both a Kafka broker, which stores events, and a KRaft
controller, which is one member of the group that agrees the cluster's metadata using the Raft
consensus algorithm. Three controllers keep a majority when one dies. With a replication factor of 3
and `min.insync.replicas` of 2, which are the administrator's settings (section 10.5), every event
is stored on all three machines, and confirmed once two have it. When one machine dies, the other
two still form a majority of controllers, and still satisfy `min.insync.replicas`, so publishing
continues. When two die, publishing stops rather than confirm an event that only one machine holds.

**Maintenance is done while the venue is not trading.** While one of three machines is being worked on, the failure of another
stops publishing. So a machine is taken out of service only after the trading day has ended and before the next
one starts, and one at a time: the next is not touched until the last is running again and holds every event.
All three must be running before the next trading day starts. Five machines, storing every event on all five, would survive a failure
during maintenance as well. That would be worth its cost if the cluster also served systems that run while the venue is
closed.

**How Kafka avoids split-brain.** Split-brain is the state in which a network fault divides a cluster and
both parts carry on separately, so that they hold different records. Two separate rules prevent it:

- **The controllers decide by majority.** They agree on the cluster's metadata, including which broker leads each
  partition, and nothing is decided without more than half of them. Two parts of a divided cluster cannot both hold more than half.
- **An event is confirmed only once two machines hold it.** A broker cut off from the other two holds an event on only one
  machine, so it cannot confirm it. This follows from `min.insync.replicas` of 2 together with `acks` of -1 (section 10.6).

**Why the number of controllers is odd.** Raft is safe with an even number too. If four controllers are divided into two and
two, neither part has the three it needs, so both stop and neither goes its own way. The reason to use an odd
number is that the extra machine gains nothing:

| Controllers | Needed for a majority | Failures survived |
|---|---|---|
| 3 | 2 | 1 |
| 4 | 3 | 1 |
| 5 | 3 | 2 |

Four machines survive no more failures than three, and divided equally they stop altogether, where three always leave
one part with a majority.

---

### 10.9 How fast OAR must be

**OAR must be able to publish 100,000 events a second for as long as orders arrive at that rate, with 99% of events
confirmed within 50 milliseconds.** The time is counted from when the venue records the execution report (`venue_time_ns`,
section 4.5) until the external messaging system confirms the event to OAR. That is how far behind the venue the
downstream systems may be in normal running.

**Where 100,000 comes from.** The largest day the venue is tested with is a MiFID test of 200 million orders. If every order is
accepted and later cancelled, each produces two events, so the day has 400 million events:

| Over an eight-hour day | Events a second |
|---|---|
| The average | About 14,000 |
| The busiest moments, taken as five times the average | About 70,000 |
| What OAR must sustain | 100,000 |

A venue that trades for longer, for example through the Asian, European and American days, spreads the same events over more
hours, so its average is lower: about 6,000 a second over eighteen and a half hours. The eight-hour day is the harder case, and is the one used here.

The five times is an assumption, and 100,000 leaves a margin above it. If OAR were slower than the busiest moments, it would fall
behind during each one, and if it fell far enough behind, the publisher would report it at Critical (section 13.2).

**This is not the most the venue can send.** In load tests on the development machine the venue has accepted about 110,000
orders a second, and an order that is cancelled produces two events. OAR falls behind if such a rate is sustained, no event is
lost, and OAR catches up when the rate falls.

### 10.10 How fast librdkafka and Kafka have been measured to be

**What was measured.** A program published events through librdkafka at a fixed rate for 15 seconds, with the settings of
section 10.6, and timed each event from the moment it was due to be handed to librdkafka until librdkafka reported it confirmed. The
first two seconds, while connections are made, are left out. The events had the fields of section 4.5 in Avro's binary encoding,
with made-up values of realistic length, about 222 bytes each. Kafka 4.3.1 ran as three servers, each storing every event, with two needed to confirm it.
Everything ran on the development machine (an Intel i9-14900F), with Kafka's files on an NVMe disk. Each line below is 3 runs, and gives
the worst of the three.

At 100,000 events a second:

| `linger.ms` | Compression | Half confirmed within | 99% confirmed within | Longest | Disk space for each event, on each machine |
|---|---|---|---|---|---|
| 0 | none | 0.2 ms | 0.7 ms | 5.7 ms | 253 bytes |
| 1 | none | 0.9 ms | 1.5 ms | 4.6 ms | 247 bytes |
| 5 | none | 3.2 ms | 5.7 ms | 24.9 ms | 247 bytes |
| 20 | none | 11.4 ms | 21.1 ms | 22.5 ms | 247 bytes |
| 0 | lz4 | 0.2 ms | 0.7 ms | 3.7 ms | 144 bytes |
| 1 | lz4 | 0.9 ms | 1.5 ms | 3.2 ms | 115 bytes |
| 5 | lz4 | 3.2 ms | 5.6 ms | 21.5 ms | 111 bytes |
| 20 | lz4 | 11.7 ms | 21.4 ms | 23.1 ms | 111 bytes |
| 5 | snappy | 3.3 ms | 5.7 ms | 6.9 ms | 115 bytes |
| 5 | gzip | 5.4 ms | 8.0 ms | 9.8 ms | 75 bytes |

At 200,000 events a second, 99% were confirmed within 5.9 ms with `linger.ms` at 5, with or without lz4. With no limit on the rate, one
publisher had 1.09 to 1.22 million events a second confirmed, in 18 runs. It made no difference whether at most 10,000, 50,000 or 200,000
events were allowed to be unconfirmed. librdkafka's fourth kind of compression, zstd, was not measured.

**What this does not show.** There was no network between the machines, no encryption, and none of OAR's own work. The times also
leave out the venue's, whereas section 10.9 counts from when the venue records the execution report. So this shows that librdkafka and Kafka leave
OAR ample room. Whether OAR meets section 10.9 has to be measured with OAR itself, on the production machines.

**Kafka needs disks that can keep up with it.** The same measurement was also made with the three servers' files on one slower SATA disk, which could
not write as fast as the events arrived. The three controllers (section 10.8) then repeatedly lost touch with each other and
held new elections, once going about 49 seconds without a leader. Events were still confirmed, but topics could not be created or deleted
reliably, and in some runs 99% took more than 45 ms. On the NVMe disk there was no
election after the one at startup, in 63 measurements.

**The controllers' records need a disk of their own.** A controller has to write its records to the disk before it can go on.
When they share a disk with the events, those small writes wait behind the events. This was tested by leaving
the events on the slow SATA disk and moving only the controllers' records to the NVMe disk, with Kafka's setting `metadata.log.dir`:

| Where the files were | Measurements | Elections after the one at startup |
|---|---|---|
| Events and controllers' records together on the SATA disk | 10 | 7 |
| Events on the SATA disk, controllers' records on the NVMe disk | 30 | 0 |

The longest times to confirm an event were still up to 104 ms, because the events' own disk was as slow as before. So each of the two
measures is needed for its own reason. Whoever runs Kafka should give each machine:

- **a disk for events** that can write them faster than they arrive: 100,000 events a second, uncompressed, is about 25
  megabytes a second on each machine;
- **a second, separate disk for the controller's records**, named by `metadata.log.dir`. It can be small. Two directories on one disk
  do not help, because the writes still wait for each other.

## 11. What consumers are expected to do

Consumers are not part of this project, but the design makes promises to them and asks certain
things of them.

- **Recognise duplicates** by the producer identity, the trading day and the sequence number (R-0050).
  Every restart of OAR, and every change of OAR's leader, publishes some events again.

  **For each producer identity, a consumer needs to remember only two numbers:** the trading day and the
  sequence number of the last event it processed that was not a repeat. It compares the trading day first:

  - An event of a later trading day is new, whatever its sequence number.
  - An event of the same trading day is new if its sequence number is higher than the one remembered.
  - Any other event is a repeat, and is discarded.

  The trading day has to come first because the venue's sequence numbers start again at 1 each day. A
  consumer that compared only the sequence numbers would discard today's events as repeats of yesterday's.

  This holds because a topic has one partition (section 9), OAR publishes in the order
  it reads, and when it publishes again it starts from a position no later than its last confirmed
  event (R-0051), so every repeat comes after the event it repeats. It also relies on OAR publishing
  at most one event on a topic for each record it reads, which is true of every event kind in section
  4.4: each comes from one execution report. The sequence numbers on a topic have gaps (section 9),
  so a consumer must not expect each event's number to be one more than the last.
- **Use the venue's identifiers only together with the trading day.** `order_id` and `exec_id` are unique
  within one trading day. A consumer that keeps several days' events must store the day with them.
- **Use a Kafka library that can read lz4**, because OAR compresses events with it unless compression is turned off (section 10.6).
  The library decompresses them, and the consumer's own code does nothing.
- **Decode with the writer's schema**, found from the event itself as described in section 8, and
  resolve it against the schema the consumer was built with. A consumer that decodes every event
  with its own built-in schema fails when the schema changes.
- **Expect a past day to be published again on a recovery topic.** When the venue's record of a day in Kafka is incomplete
  when the day ends, the venue publishes that whole day again, after the day, on a topic named as the everyday topic with the
  prefix `recovery.`, and says so to the people who run the consumers (section 13.8). Nothing of a past day is ever published
  on the everyday topic. A consumer that wants the missing events reads the recovery topic for that day, and discards the
  events it already holds by the rule above, remembering its own position in that day; one that does not read it receives
  nothing more. How a consumer does this, or whether it does, is for its owners to decide.
- **Never stop at an event that cannot be processed.** A consumer that retries such an event forever
  stops reading the partition behind it. The usual answer is to copy the event, unchanged, to a
  separate topic kept for events that could not be processed, wait until that copy is confirmed,
  and only then move past the event. Only permanent failures, such as an event that cannot be
  decoded, belong there. A temporary failure, such as a database that is briefly unavailable, is
  retried instead, or one outage fills that topic with good events. A consumer that sets an order's
  event aside must also set aside the later events for that order, or stop.

**The order event checker** is this project's own consumer. It does each of these things, and checks OAR's output as it does so. It is a
Java program, `java/order-event-checker`, because Kafka's own library, Avro's and the registry's interface are all at their most widely
used in Java. `scripts/check_order_events.py` runs it. It reads from where it last stopped until nothing has come for a few seconds, and
then says what was wrong:

- **An event out of order.** An event arrives for the first time after a later one. An ordinary consumer, which remembers only the last
  event, would take it for a repeat and lose it. The checker remembers a digest of every event of the latest trading day, so it can tell
  the two apart.
- **A repeat that differs from the first copy.** The digests show this too. A repeat of an event that an earlier run of the checker
  read is recognised, but cannot be compared.
- **A missing event.** The sequence numbers have gaps, so the events alone cannot show that one is missing. The checker is given a list of
  the ExecIDs that must each have an event, which a test takes from the execution reports its member was sent.
- **An event it cannot process**, which it sets aside.

**How the checker sets an event aside.** It copies the event, with its key and headers, to the topic for such events (section 10.3). The
event may not say which order it was about, because it cannot be decoded. But its key is the order's symbol, so the checker also sets
aside every later event of that symbol until the next trading day, when every order is a new one.

**What it saves.** Kafka keeps a short text with each saved position. The checker puts there the trading day and sequence number of the
last event that was not a repeat, and the symbols it is setting aside. The position and what goes with it are therefore always saved
together, and the checker needs no storage of its own. The development environment deletes this position when it empties the topic,
because the sequence numbers then start again at 1 on the same trading day.

`scripts/order_event_checker_test.py` gives it streams that are wrong, through a real Kafka. `scripts/ha_test.py` runs the whole venue with
OAR and has the checker read the result: scenario 150 kills OAR twice under load, 151 kills each matching engine publisher, 152 kills
Kafka, and 153 runs two trading days against one Kafka. None of the four produced a repeated event, so it is the streams made for the purpose
that show repeats are recognised and compared. These scenarios, and every other scenario that runs the matching engine publishers, run the
recorder, so they need the environment variables `PUBSUB_KAFKA_DIRECTORY` and `PUBSUB_APICURIO_DIRECTORY`. Without them `ha_test.py`
refuses to start any of them, rather than run the venue without the recorder and pass.

### 11.1 The web page that shows the orders

**The order viewer** shows the orders of the latest trading day on a web page, so that a person can see what OAR is publishing. It is a second
program in `java/order-event-checker`, and shares the code that connects to Kafka and the registry and decodes events. `devenv.py` starts it
with the venue wherever the environment runs OAR. In the development environment the page is at `http://localhost:8083/`.

**What the page shows.** There is one row for each order, with the order that changed last at the top, and it is brought up to date every second.
Choosing a row shows each of the order's events and the latest value of every field. The rows can be limited to a member, a symbol, an identifier
or a state. Above them are the number of events of each kind, the number of repeats, and how many events Kafka holds that have not been
read yet. When Kafka or the registry does not answer, or an event could not be decoded, the page says so in red, and goes on
showing the orders it has.

**It keeps nothing, and checks nothing.** Each time it starts it reads the last events on the topic again, up to `events_read_at_start`, so it saves
no position. If there were older events, the page says how many it did not read. An event it cannot decode is counted and passed over, and is
not copied to a topic for such events, because leaving it out harms nothing but the page. It discards repeats by the rule at the start of this
section. The order event checker is the program that says whether the stream is right.

**It keeps a limited number of orders.** A trading day may have tens of millions, so it keeps the `orders_kept` that changed most recently, and
the page says how many are no longer kept. The counts are of every event read. One answer to the page holds at most 500 orders.

**Who can see it.** The page shows every member's orders and asks for no password, so the viewer refuses to start unless `listen_host` is an
address that only its own machine can reach. It can change nothing: its Kafka user has permission to read OAR's topic and no other permission, and
the page only shows.

---

## 12. Only the leader publishes {#oar_external_stream_which_publishes}

OAR runs as two instances, a primary and a secondary, like the venue's other components. **Only the
leader publishes.** Which instance leads is decided the way every other pair in the venue decides
it: by a majority of three voters granting leases, as
[majority_leases.md](../availability/majority_leases.md) describes. The voters are OAR's two
instances and the arbiter pool, and OAR uses the same `pubsub_itc_fw::PairLeaseAgent` as the other
components. So which instance publishes needs no mechanism of its own, and no configuration.
OAR's pair is number 5 among the pairs the arbiters vote for.

Each instance subscribes to the matching engine publisher under an identifier of its own, which ends in its instance number. The
publisher keeps one subscription for each identifier, so under one identifier each instance would end the other's. An instance first
subscribes when it first leads.

An instance keeps no record of its votes on disk. After a restart it has forgotten what it promised, so it votes for nobody, and does not ask
to lead, for one lease period.

With high availability off there is one instance, the primary. It always leads, and the secondary refuses to start.

**Why there are two instances.** While OAR cannot publish, systems outside the venue receive nothing (section 13). With one
instance, the failure of one machine would stop the external record until the machine was repaired.

**Why only one of them publishes at a time.** The rest of this design depends on it:

- **Order.** Consumers need the events in the order the venue sequenced them (section 9). Two instances publishing at once
  would mix their events on the topic.
- **Recognising repeats.** A consumer discards an event that is not later than the last one it processed (section 11).
  That is safe only if every event appears first in its proper place. If one instance had left an event out and the
  other published it late, consumers would discard a real event as a repeat.
- **Finding where to resume.** OAR resumes after the last event stored (section 12.1). That loses nothing only if every
  event before it is stored too, which one instance publishing in order makes certain.

Leases give exactly that, because two instances never lead at once. A Pulsar broker
adds a second, independent check: it refuses a second producer with the same producer name while
the first is connected.

**When the leader stops leading**, because its lease ran out or its process died, it stops handing
events to the client library, discards what it has handed over but not had confirmed, and closes
its producer. Events already on their way to the external messaging system may still arrive after
that. They are duplicates, and consumers discard them.

**The leader looks at its lease before it publishes each event.** An instance that was paused for longer than its lease lasts can
run again before it has been told that it no longer leads. It publishes nothing while its lease is not in force. It keeps the event, and
publishes it only if it renews the lease.

**An instance that leads but cannot reach the external messaging system gives up the lead to the other instance, if the other says it
can reach it.** The vote depends only on whether an instance is running and can be reached by the other voters, not on whether it can
reach the external messaging system. So without this rule, if only the leader's machine had lost its connection, no events would be stored
until it was connected again or somebody stopped it, although the other instance could store them. The leader gives up the lead only when both of these are true:

- it has had no connection for longer than the time after which it reports the fault at Critical (section 13.7), and
- the other instance has recently said that it has a connection.

If neither instance has a connection, the leader keeps the lead, so that the two do not hand it back and forth while the external
messaging system itself cannot be reached.

**The leader gives up the lead by letting its lease run out.** It stops publishing at once and stops renewing its lease. The voters see
the lease expire after one lease period, and the other instance then asks to lead and is granted it, exactly as when a leader dies or is
cut off from the voters. The voting rules, the arbiters and the model of the lease rules are unchanged: the only addition to the lease
library is a way for a leader to stop renewing and then not ask to lead for a while. With a lease of 3 seconds, renewed every second, the
other instance leads about 4 seconds after the leader decides to give way, which is small beside the time the leader has already been
without a connection.

**The instance that gave up the lead does not ask to lead again until the other instance leads, or until three lease periods have
passed.** The second limit is for the case in which the other instance also loses its connection before it takes over: the first then
asks again under the ordinary rules, so that the pair is not left without a leader for long. The two cannot hand the lead back and forth
quickly, because an instance gives way only after it has been without a connection for the whole of the Critical alarm time.

**Each instance tells the other, once a second, whether it has a connection to the external messaging system.** The message belongs to
the recorder alone. It is defined in the recorder's own message definitions, not with the messages by which every pair of the venue's
components decides which instance leads, because a connection to Kafka means nothing to a sequencer or a matching engine. It travels on
the connection the two recorder instances already have to each other for their leases. The lease library gains nothing that knows about
the external messaging system: the recorder decides when to give way, and asks the library only to stop renewing its lease. The leader
counts the other instance as connected only if a message received in the last 3 seconds said so, so an instance that has died, or that
the leader cannot reach, is never given the lead this way. The leader logs at Warning that it gives up the lead, and why, after its
Critical report that it cannot store events. Step 11 of [oar_build_plan.md](oar_build_plan.md) says how this is tested.

**The instance that is not leading keeps a connection that only reads, and publishes nothing.** Without one,
a firewall rule or an expired certificate that affected only its machine would go unnoticed until it had to take over.
It would then be unable to publish, and the second instance would have given no protection. It
opens a client for reading, as any instance does to find the last event stored (section 12.1). It uses no producer, because
a Pulsar broker allows only one with OAR's producer name. librdkafka tells it about a lost connection exactly as it tells
the leader, and it reports one in the same way (section 13.7).

**When an instance becomes leader**, it opens its producer and publishes from its resume position,
found as section 12.1 describes. With Pulsar there is one more thing to design (section 14, question
1): **waiting for the producer name.** The new leader's producer has the same name as the old one's,
and the broker refuses it while it still believes the old producer is connected, as
[oar_bus_deduplication.md](oar_bus_deduplication.md) records. The new leader keeps trying. How long
the broker takes to release the name counts towards the time from which `backlog_alarm_after` is set (section 13.2), and must be
tested before it is relied on.

A configured switch, saying in each instance's configuration whether it may publish, is not needed
to decide which instance publishes. It could still be useful to keep an instance from ever leading,
for example while it is being repaired, but it would apply to leading as a whole, like the venue's
other components, not to publishing alone.

### 12.1 Where OAR resumes, whenever it starts

When OAR subscribes to the matching engine publisher, it names the sequence number to start from.
The publisher does not remember it for OAR. So OAR must find its position every time it starts
publishing: after a crash, after a supervised restart, when it becomes leader, and after a failed
publish (section 13.5). It finds it the same way every time.

**The external messaging system is the record of what was stored, so OAR asks it.** A topic has one partition
(section 9) and OAR is its only producer (section 7), so the last event on the topic is the last event OAR
stored. OAR reads that one event, and takes its trading day and its sequence number. With Kafka these are in the
record's headers (section 8.2). This is why OAR is granted permission to read its own topic (section 10.5).

OAR then compares that event's trading day with the venue's, which it has read from the event that starts the
day (section 4.5):

- **The same day.** OAR resumes at the record after that sequence number.
- **An earlier day.** OAR has stored nothing yet today, so it starts from the oldest record the matching engine
  publisher holds. Every day's WAL starts empty, so that is the day's first record. The old event's sequence number
  must not be used. If yesterday's last event was number 500000, resuming at 500001 would miss every
  record of today before that.
- **A later day.** This cannot happen in normal running. It means that the venue was started for the wrong day,
  or that OAR is configured with another venue's topic. OAR reports an error naming both days and
  publishes nothing, because consumers would discard everything it published.

**A venue whose WALs are cleared during a day must also be given an empty topic.** Development and test runs often clear
the WALs and start again on the same date. The numbers then start again at 1 while the trading day stays the
same, so OAR would take the earlier run's last event for its own position and miss the new run's records up to that
number. The same step that clears the WALs, `devenv.py --fresh-wal`, therefore deletes every event on the topic. It does so before it
removes any WAL, and removes none if Kafka cannot be reached. The topic itself is not deleted, because settings its administrator
had put on it, and permissions others had been given, would be lost with it. This does not arise
in production, where the WALs are never cleared during a day.

The answer is exact: it includes events whose confirmation OAR never received before it stopped. Both of
OAR's instances find the same answer, so a restart and a change of leader are handled alike, and
nothing about the position is kept on OAR's machine. It needs the external messaging system to be
reachable, which costs nothing, because OAR cannot publish without it anyway; until it can reach it,
OAR waits.

**OAR reads the last event without a consumer group.** It names the topic's one partition and asks for the last event in it. It saves
no position in Kafka, so it needs no permission for a consumer group, only permission to read the topic.

**No answer is not the same as no event.** If the external messaging system cannot be reached, or
answers with an error, such as that the topic does not exist, OAR does not know its position. It reports
the error and asks again every `retry_delay`. It publishes nothing until it has an answer. With Kafka it waits up to 10 seconds
for each answer.

librdkafka does not tell a program that reads when Kafka refuses to let it read a topic: it goes on asking. So OAR also asks
Kafka to describe the topic, which permission to read or write it allows, and reports at once what Kafka says. To a user with no
permission for a topic, Kafka gives the same answer whether or not the topic exists, "Topic authorization failed", and OAR's
message says so.

**A message that OAR did not write stops it.** If the last message on the topic lacks the headers of section 8.2, OAR reports that
and publishes nothing, because it cannot tell where to resume.

**When the external messaging system holds no event from OAR**, on the very first start or if every
event has passed its retention period, OAR starts from the oldest record the matching engine
publisher still holds. That is always safe. R-0051 forbids resuming later than the last confirmed
event, never earlier, and the publisher keeps every record of the trading day (section
13.4). Starting earlier only publishes events again, and consumers discard the repeats.

**One number is OAR's whole position**, although OAR reads two topics, the execution reports and
the technical events (section 4.4). Both are numbered from the sequencer's single sequence: a
technical event is sequenced by the sequencer like every other record
([trading_phases.md](../venue/trading_phases.md)). So a single sequence number says how far OAR has
got in both.

**This relies on the external messaging system storing OAR's events with no gaps.** Reading the last
stored event tells OAR where to resume only if everything before it was stored too. If events 101 to
105 were sent, 103 failed and 104 and 105 were stored, OAR would read 105, resume at 106, and 103
would be lost. With Kafka, two settings together prevent that (section 10.6): `enable.gapless.guarantee`
makes the producer stop with a fatal error when Kafka refuses an event for good, and `message.timeout.ms`
is 0, so that librdkafka never gives up on one event and goes on to the next. Section 12.2 gives the
evidence for both.

With Pulsar, two checks must pass before this design is relied on (section 14, question 1):

- that OAR can read the last event stored on a Pulsar topic, as it does with Kafka. The broker can also
  report the last sequence number stored under a producer name, but that number does not say which trading day it
  belongs to, so OAR does not use it;
- that a Pulsar producer stores OAR's events with no gaps, including when events run out of time.

### 12.2 What has been tested with Kafka

These results are from librdkafka 2.15.1 and Kafka 4.3.1, in the Rocky 8 container. A small program published
numbered events as OAR would: after a failure it closed its producer, read the last stored event, and
resumed after it. A second program then read the whole topic as a consumer would (section 11), and
counted every number that was missing.

**The tests are in the repository.** `scripts/kafka_client_test.py` runs them all, in about 15 minutes, against
Kafka servers it starts itself. It is not part of the build, because it needs a Kafka release. Run it with
every new version of librdkafka before the project takes that version. Two of its tests use settings known to lose
events, and pass only if events are lost, which shows that the checks can see a loss.

**A limit of time in librdkafka loses events, even with `enable.gapless.guarantee` on.** librdkafka's
own documentation says that the guarantee does not cover events that run out of time. When Kafka
stalls, the oldest events run out of time first. If Kafka then recovers, librdkafka drops those and stores
the ones after them, until the program closes the producer. Kafka was frozen repeatedly, for between 1.2 and
3.5 seconds at a time, with a limit of 2 seconds:

| Who enforces the limit | The program reacts at once | The program reacts 1 second late |
|---|---|---|
| librdkafka (`message.timeout.ms` of 2000) | No events lost in 3 runs | Events lost in all 3 runs: 36266, 14897 and 9623, of 60000 |
| The program itself (`message.timeout.ms` of 0) | No events lost in 3 runs | No events lost in 3 runs |

A prompt reaction hides the loss but does not prevent it. OAR can be late whenever its thread is busy or
its process is paused. **Any test of this must therefore make OAR react late**, or it passes whether the
setting is right or wrong.

**With `message.timeout.ms` of 0 and the program enforcing the limit, nothing was lost** in any of these either:

- Kafka and the publishing program were killed at random, and, as at a change of leader, a second program
  took over while the first was paused, and the first then carried on for half a second: 3 runs.
- A cluster of three machines, with two copies required before an event is confirmed, had one machine at a time
  killed and restarted, five times in each run: 3 runs.
- Batches were damaged on their way to Kafka, so that Kafka refused them while accepting others sent at the same
  time: 10 runs, of which 5 allowed five batches on their way at once and 5 allowed one.

**`enable.gapless.guarantee` is still needed.** One event, number 1000 of 3000, was made larger than the topic
accepts, and Kafka refused the batch of 100 events that held it. With the setting off, librdkafka dropped
those 100 events and stored the ones after them. With it on, the producer stopped with a fatal error, and the
last event stored was number 900, with none missing before it.

**A batch can be too large although every event in it is small.** Kafka's `max.message.bytes`, a setting of the
topic, limits the size of a whole batch, not of one event. When many events are waiting, as they are after an
outage, librdkafka gathers them into batches of up to `batch.size`, which is 1000000 bytes by default. With a topic
that accepted only 200000 bytes, Kafka refused such a batch for good. The program replaced its producer, made
the same batch again and was refused again, without end. No event was lost, but none was stored either, which for
OAR means that the external record stops. With `batch.size` at 100000 every event was stored. Kafka's default for
`max.message.bytes` is 1048588, just above librdkafka's default batch, so this happens only where the topic's limit
has been lowered. The deploy step therefore checks the limit, and refuses a topic whose limit is too low (section 10.5).

**librdkafka may send a request again by itself.** With `socket.timeout.ms` at 1000, Kafka was frozen for longer than
that 10 to 12 times in each run. librdkafka closed the connection and sent its requests again, including those that
carried events, while the program went on waiting. In 3 runs no event was lost and none was stored twice. The
second part is the work of `enable.idempotence`.

**librdkafka tells an idle program that Kafka has gone, if two settings are changed.** These results are the
evidence for section 13.7. A program published one event and then nothing. It was told once a second how many brokers
librdkafka was connected to. All three machines of a cluster were stopped and then restarted, and later frozen for
100 seconds, which stands for machines or a network that stop responding without closing the connection. There were 3
runs except where the table says otherwise, and each setting was 10000 or librdkafka's default:

| `topic.metadata.refresh.interval.ms` | `socket.timeout.ms` | Machines stopped | Machines restarted | Machines frozen |
|---|---|---|---|---|
| 10000 | 10000 | Noticed within 1 second | Connected again within 2.5 seconds of Kafka being ready | Noticed after 11 to 32 seconds (6 runs) |
| 10000 | default | Noticed within 1 second | Connected again within 1.5 seconds of Kafka being ready | Never noticed |
| default | 10000 | Noticed within 1 second | In 1 run of 3, not connected again after 20 seconds | Never noticed |
| default | default | Noticed within 1 second | In 1 run of 3, not connected again after 20 seconds | Never noticed |

The program did nothing to reconnect. With the default refresh interval librdkafka can leave an idle program
unconnected although Kafka is working, so OAR would raise a false alarm. Both settings are therefore changed.

A client that only reads is told as much. With both settings at 10000, a program that asked once where the topic ended,
and then did nothing, noticed the stopped machines within about 1 second and the frozen ones after 16 to 36 seconds, and was
connected again within 2.5 seconds of Kafka being ready, in 3 runs of 3. This is what the instance of OAR that is not
leading relies on (section 12).

These connections were not encrypted. With encryption, a frozen broker was noticed after about 50 seconds, because librdkafka then
waited 30 seconds more for the exchange that starts encryption on a new connection. With `socket.connection.setup.timeout.ms` at 10000
it was noticed after about 30 seconds (section 10.6).

The program used here is not part of `scripts/kafka_client_test.py`. OAR's own tests with Kafka cover the stopped, restarted and
frozen broker.

**OAR itself is tested with a real Kafka.** `scripts/kafka_recorder_test.py` starts a Kafka that accepts only encrypted connections and
gives OAR's user no permission beyond its topic, and runs OAR's thread against it with a real publisher. While OAR publishes, Kafka is
frozen, killed and restarted, made to refuse batches for good, and told to withdraw OAR's permission. In every case no event was
missing, the order was right and every repeat was identical to the first copy. OAR gave up on no event while Kafka was frozen, and did
not tell the publisher that it had finished with an event that Kafka had refused. The build does not run these tests, because they
need a Kafka release.

**Reading the last event works.** The program found the right number in a topic that held one event, 50000 events,
and one remaining event after all the others were removed, and after Kafka was killed and restarted. It
correctly found that a topic held no event, both when nothing had been published and when every event had been
removed. Events were removed with Kafka's command for deleting records; removal by the retention period has
not been tested. Finding the event took between 4 and 290 milliseconds. When Kafka was stopped, or the
topic did not exist, the program received an error, not an empty topic.

**Moving to a second cluster loses nothing, even when the copy is behind.** These results bear on what is to be decided for the
loss of the whole cluster (section 12.3). MirrorMaker, the program for copying topics that comes with Kafka, copied the topic to a second cluster
while the publisher ran. MirrorMaker was then paused, which stands for a slow or broken link between two
sites. Next the first cluster was killed, MirrorMaker was ended, and the publisher was started again with the second cluster's address.
150000 events were published in each run:

| Run | Last event on the first cluster | Last event on the second cluster | Events only on the lost cluster | Events missing at the end |
|---|---|---|---|---|
| 1 | 35923 | 30856 | 5067 | 0 |
| 2 | 38809 | 36268 | 2541 | 0 |
| 3 | 38431 | 32626 | 5805 | 0 |

The publisher was not told that anything was missing. It read the last event on the second cluster and carried on after it,
as it always does. The test is `second_cluster` in `scripts/kafka_client_test.py`.

**Copying that is left running does no lasting harm.** In 3 further runs the first cluster stayed alive, and MirrorMaker was
left running and caught up after the publisher had moved. It added about 6000 old events to the second cluster's topic after newer ones. No event was missing, and a
consumer that follows section 11 discarded all the old ones.

### 12.3 When the whole external messaging system is lost

**To be decided.** A site has one cluster of the external messaging system, and a second cluster is not kept. The cluster
survives the loss of the machines it is sized for (section 10.8). Its size is a balance between the robustness required and the
cost, which rises with the number of machines: Kafka itself is open source, but a firm may pay for a supported product, such as
Confluent's, that is priced by the size of the cluster. The loss of the whole cluster, however large it is, is serious, and what the venue does then is
not yet decided.

What already holds when it happens: trading goes on (R-0240), the day ends as usual, OAR and the publisher report the day's
record as incomplete, and the next day starts as usual (section 13.6). Every record is in the archived WALs, from which the day
can be published again (section 13.8). The results in section 12.2 about copying a topic to a second cluster are kept because
they bear on that decision.

---

## 13. When publishing stops {#oar_external_stream_when_publishing_stops}

Whether OAR can publish does not decide whether the venue trades. Members go on being answered by the order gateways and
the drop copy gateways as usual. What a failure of OAR delays is the external record that systems outside the venue read,
regulatory reporting among them. Three requirements say what happens:

- **A restart of OAR does not stop trading (R-0052).** The venue goes on accepting orders while
  OAR restarts and catches up.
- **Trading goes on however long OAR cannot publish, and a person is told (R-0240).** When the oldest event not yet
  published is older than a configured age, the venue reports it at Critical.
- **A past trading day can be published again from its archived WALs (R-0241).** Section 13.8 describes it.

### 13.1 Why trading does not halt

**The record is not lost while OAR cannot publish.** Every event is in the matching engine publisher's WAL, which both
publisher instances hold. What the events are made from is in the sequencers' WALs and the matching engines' WALs, each also
held on two machines. When OAR can publish again it resumes after the last event stored (section 12.1), and once the day
has ended it can publish from the archived WALs (section 13.8). So the events are lost only if every one of those
machines loses its disk.

**What an outage of OAR costs is time.** Systems outside the venue receive the events late, by as long as the outage
lasted. Halting trading would not make the record any more complete. It would turn a delay for the systems outside the
venue into an outage for every member. So a consumer must be able to work with events that arrive late, in order, and
complete (section 1.1), and the people who run the venue are told when that happens (section 13.2).

**Halting trading is left to people.** If the external record has stopped and those who run the venue judge that trading
should not go on without it, an operator halts trading with `scripts/operator_halt.py`, as for any other reason. The venue
never does it by itself for a problem outside the venue.

### 13.2 The backlog alarm

**The matching engine publisher raises the alarm,** because it can measure both whether OAR is connected to it and how
far behind OAR's acknowledgements are, and because OAR itself may not be running at all. When the oldest record OAR has
not acknowledged is older than `backlog_alarm_after`, set for each environment, the publisher logs at Critical, once,
saying how old that record is and whether OAR is connected. It logs again, at Info, when OAR has caught up. Critical
records go to syslog, which production monitoring watches.

**How the publisher measures it.** OAR acknowledges an execution report once Kafka has confirmed that it holds the event
made from that report, and it subscribes to the publisher from the last report Kafka already holds. The publisher counts
both as acknowledgements, from either instance of OAR, which it recognises by the subscriber id each gives
(`order_activity_recorder_` followed by its instance id). Once a second, the leading publisher writes down the sequence
number of the newest execution report written to its WAL so far, and the time. The oldest report still waiting was
written no later than the oldest of these notes that has not yet been acknowledged, so the time since that note is how
long the report has waited, short by at most a second. The notes are kept in a fixed amount of memory, enough for one a
second over the whole of `backlog_alarm_after`, so a long outage costs no more memory than a short one. OAR has caught up
when every execution report written before the previous check has been acknowledged; a report written in the last
second may still be waiting, which is normal when the venue is busy. The code is
`applications/matching_engine_publisher/RecorderBacklogAlarm.hpp`.

Only the leading publisher measures, because only it has subscribers. A publisher that starts to lead counts every
execution report not yet acknowledged as written at that moment, because it cannot tell how long they have already
waited. For the same reason, a publisher that has just been restarted counts only the execution reports written after
it started: those it recovers from its own WAL are not counted until OAR acknowledges a later one. A publisher that stops
leading says so at Info if it had raised the alarm, and the publisher that now leads raises it again if OAR is still
behind.

**The setting.** `backlog_alarm_after` is in the environment's `[oar]` section, as a string such as `"120s"`.
`deploy.py` copies it into each publisher's `[recorder_backlog] alarm_after`, and sets `[recorder_backlog] enabled` from
`[oar] enabled`. An environment that runs OAR must give the setting, and its deployment stops with an error if it does
not. An environment that does not run OAR needs no setting, and its publishers do not measure anything. The development
environment uses 120 seconds; the HA tests use 30.

**The alarm is set from measurements.** It should not sound for an interruption the venue is meant to ride through, so it
is set above the longest of these, with a margin:

- a supervised restart of the leader;
- the catch-up after that restart, publishing the records that built up while it was down, at the
  venue's highest order rate;
- the other instance becoming leader (section 12), including, with Pulsar, the time the broker takes to
  release the producer name.

Each is measured on the production hardware, and measured again whenever OAR, the client library or
the external messaging system changes, as the restart period of the venue's other components is
(R-0081). The confirmation timeout in section 10.2 is well inside the alarm's age, so that a publish that is never
confirmed is retried before the alarm sounds.

On the development machine, with one Kafka machine, these are measured for step 14 of the
[build plan](oar_build_plan.md#oar_build_plan): with both instances killed and started again, the oldest execution report
waits up to 6 seconds; with the leader killed or frozen and the other taking the lead, up to 3 seconds; and OAR catches up at
about 300,000 events a second, three to four times the rate of 100,000 execution reports a second it is measured at. The
development environment's 120 seconds is far above all three.

**What it means for the size of the external messaging system.** With three Kafka machines,
publishing continues when one dies and stops when two die (section 10.8). Trading goes on either way. What is done if the
two do not come back is to be decided (section 12.3).

The alarm is raised inside the venue from its own measurements. It must not depend on the metrics
described below, because collecting metrics is optional.

### 13.3 What operators can see

OAR and the matching engine publisher report, as metrics:

- the backlog: how many records OAR has not had confirmed, and the age of the oldest of them,
  alongside `backlog_alarm_after`;
- how long each publish takes to be confirmed, as a histogram;
- how many of the external messaging system's machines OAR is connected to;
- how many publishes have failed or timed out.

They also log, at the time it happens:

- each confirmation failure or timeout, with the reason the client library gave;
- which instance leads, and so publishes, and each change of leader;
- the result of the startup checks against the registry (section 8);
- that OAR has been unable to store events for longer than a set time, at Critical, and that it can again (section
  13.7).

### 13.4 Back-pressure: when OAR stops reading

OAR counts the events it has handed to the client library and not yet had confirmed. When the count
rises above `unconfirmed_high_watermark` (section 10.2), OAR stops reading from the matching engine
publisher; when it falls below `unconfirmed_low_watermark`, OAR reads again. The high watermark is
below the client library's own limit on unconfirmed events, so the library does not have to refuse
an event because it is full.

Stopping reading is the whole of the mechanism. OAR sends nothing to the publisher and does not
unsubscribe. The venue's pub/sub already handles a subscriber that stops reading
([pubsub.md](pubsub.md)): the subscriber's socket fills, a send returns `EAGAIN`, and the publisher
stops sending to that subscriber until the socket can be written again. Nothing builds up inside OAR
while it is not reading; the records wait in the publisher's log.

**Why 50,000 and 25,000.** At 100,000 events a second, 50,000 events is half a second's worth, so a short stall in Kafka does
not stop OAR reading. In the measurements of section 10.10, at most about 3,900 were waiting at that rate on a disk that kept up, which leaves room
for the delays of a real network. The cost is that when a publish fails, up to 50,000 events and those described next are published
again, which consumers discard. The distance between the two numbers keeps OAR from stopping and starting constantly.

**What arrives after OAR stops reading.** Pages of records that the reactor has already read are in OAR's queue and are still delivered.
Without a limit there could be tens of thousands of them, as was measured for the matching engine
([bounding_messages_waiting.md](../framework/bounding_messages_waiting.md)). OAR must therefore limit each publisher connection to 64
messages waiting, with `ApplicationThread::limit_messages_waiting()`. A page holds at most 256 records, so at most 16,384 records arrive
from the queue after OAR stops reading, and up to 256 from the page it was handling. That makes about 66,600 events at most, below
librdkafka's limit of 100,000.

**What the venue's library already has, and what OAR still needs:**

| What is needed | Whether it exists |
|---|---|
| A thread can stop reading a connection and start again | Yes: `ApplicationThread::pause_reading()` and `resume_reading()`, tested by `PauseReadingIntegrationTest`. The drop copy gateway uses them on its connections to the matching engine publisher, when a client is slow to take its copies |
| The sender waits while the reader has stopped, and does not close the connection | Yes: `TopicPublisher` sends one page each time the connection can be written to; `SlowReaderIntegrationTest` tests a sender paced in this way. The publisher's listeners are exempt from the limit on idle connections |
| A limit on the messages already read and waiting | Yes: `limit_messages_waiting()` |
| The publisher never drops OAR for being far behind | Yes, because the matching engine publisher drops no subscriber (see below) |
| Stopping and restarting the topic's connections from a class derived from `TopicSubscriberThread` | Yes: `pause_topic()` and `resume_topic()` stop and restart reading on both publishers' connections, and a connection made meanwhile is stopped too |
| Acknowledging only what Kafka has confirmed | Yes: `finish_through()` (section 2) |
| Asking the publisher for records again after a failed publish | Yes: `ask_again_after()`, which names the record to start after. It closes the connections to both publishers and ignores what is still to come on them, because pages waiting in OAR's queue hold later records, and applying them would miss the ones between |
| A test of all of it together | Yes, with the implementation for tests: `RecorderIntegrationTest` has the system confirm nothing until OAR stops reading, and checks that every event is stored in the end. `RecorderKafkaTest` does the same with Kafka frozen until OAR stops reading |

**The publisher keeps every record of the trading day, whether or not OAR has acknowledged it.** The pub/sub library can limit
how far behind a subscriber may fall: past a retention window, the publisher stops serving old records, disconnects the subscriber, and on reconnection tells it where its stream now begins. For
other subscribers that gap is explicit and recoverable. For OAR it would be a permanent loss of
events, which R-0049 forbids, and a long outage of the external messaging system, with OAR not
reading, is exactly what would cause it. So the retention window must never apply to OAR. The matching engine publisher applies none to any
subscriber; its setting `default_max_lag_records` has no effect ([BUG-0334](../bug_list.md#bug_0334)). The
publisher keeps every record OAR has not acknowledged, however long that is. It also keeps the records OAR has
acknowledged, until the end of the day, because it does not reclaim its WAL during the day. However far behind OAR falls, trading goes on, and the publisher reports it at
Critical once the oldest record OAR has not acknowledged is older than `backlog_alarm_after` (section 13.2).

### 13.5 When a publish fails

**A failure reported after the event was handed over.** The client library retries by itself: during
an outage, librdkafka keeps the event and keeps sending it, with no limit of its own (section 10.6). OAR
sees only confirmations arriving late.

**OAR enforces the limit of time itself.** OAR notes when it handed over each event. When the oldest
unconfirmed event has waited longer than `confirmation_timeout`, OAR treats the publish as failed. It
closes the producer, first telling librdkafka to discard everything it still holds
(`rd_kafka_purge`, for events waiting and events already sent), and opens a new one. It does not matter if OAR
does this late. Until the producer is closed, librdkafka goes on storing events in order, with none missing,
so OAR finds its position correctly whenever it looks (section 12.2).

Whether the limit of time has passed or the library has reported a failure, section 2's rule applies. OAR
forgets every event it has handed over and not
had confirmed, waits `retry_delay`, and then finds its position as it does when it starts (section 12.1): it asks the external
messaging system for the last event stored, and subscribes to the publisher again at the record after it. The answer is never
earlier than the last event confirmed, and it can be later, because an event may have been stored whose confirmation never
arrived. If it is earlier, the external messaging system has lost an event it confirmed. OAR reports that as an error, and
publishes from there, which puts the lost events back.

What OAR forgets is only its own copy of each event. The records they came from are still in the
publisher's log, because OAR acknowledges a record only once its event is confirmed (section 2) and
the publisher keeps every record of the trading day (section 13.4). **The publisher's log is
OAR's retry queue.** Unlike a queue in OAR's memory, it survives a crash of OAR, a restart and a change
of leader, and reading it again keeps the events in order. Some of the events reported as failed may
in fact have been stored; publishing them again makes duplicates, which consumers discard.

**A confirmation out of order.** With one partition, Kafka confirms events in the order they were handed over. If a confirmation
arrives for an event that is not the oldest unconfirmed one, OAR treats it as a failed publish, because it can no longer tell that
every earlier event is stored. A topic wrongly made with two partitions would cause this, and the deploy step refuses one
(section 10.5).

**A failure of the call that hands an event over.** Here the event has been read from the publisher
and the call to hand it to librdkafka fails at once. Receiving a record does not use it up; only
OAR's acknowledgement does. So the record is still both in OAR's hand and in the publisher's log, and
OAR never lets go of an event until it is confirmed: it either holds it and tries again, or drops its
own copy and reads it again from the publisher. librdkafka's produce call fails for these reasons:

| Failure | What it means | What OAR does |
|---------|---------------|---------------|
| `QUEUE_FULL` (`ENOBUFS`) | librdkafka already holds its limit of unconfirmed events | Keeps the event in hand, stops reading, lets the helper thread collect confirmations, and hands the same event over again. Records that had already been read wait behind it, in order. With the high watermark and the limit on messages waiting (section 13.4) this should not happen. |
| `MSG_SIZE_TOO_LARGE` (`EMSGSIZE`) | The event, or the batch of events it was sent in, is larger than the topic accepts | Stops publishing, keeping the event, and reports an error naming the event, the topic and the topic's `max.message.bytes`. Trying again cannot help, and skipping it is forbidden (R-0049), so unless someone intervenes the external record stops there, and the publisher reports at Critical that OAR is behind (section 13.2). This is prevented before OAR goes into service: the largest possible event is limited by the schema's fields, and is checked against the size limit; and the deploy step refuses a topic whose limit is below the size of OAR's batches (section 10.5). |
| `UNKNOWN_TOPIC` (`ENOENT`), `UNKNOWN_PARTITION` (`ESRCH`) | The cluster says the topic or partition does not exist | Stops publishing, keeping the event, reports an error, and tries again every `retry_delay`, in case the topic is restored. The deploy step creates topics and OAR checks them when it starts (section 10.4), so this means something outside OAR is wrong. |
| `FATAL` (`ECANCELED`) | The producer is permanently broken, for example because `enable.gapless.guarantee` detected a gap | Discards the broken producer and creates a new one, forgets every unconfirmed event, including the one in hand, and publishes again after the last event stored (section 12.1). |
| `STATE` (`ENOEXEC`) | A Kafka transaction forbids producing | Cannot happen, because OAR uses no transactions (section 8.2). If it does, it is a defect, handled as `FATAL`. |

**A record that does not decode as an execution report** is treated as an event that is too large is. OAR stops there, keeping the
record, and reports an error with its sequence number, because it cannot tell what would be left out if it went on.

**Repeated failures need no special handling.** OAR keeps trying, `retry_delay` apart. If it cannot
succeed, the publisher reports at Critical that OAR is behind (section 13.2), and OAR reports that it cannot store
events (section 13.7); that is the escalation.

### 13.6 The end of the trading day

OAR is not stopped during a trading day. The venue's software starts afresh each day, and stops when
end-of-day processing is complete; maintenance and upgrades are done when the venue is not trading.
During the day, then, OAR stops only by accident, and sections 2 and 12.1 cover that.

**The end of the day is two events in the WAL, and the venue does not wait for OAR before either**
([start_and_end_of_day.md](../venue/start_and_end_of_day.md), section 4). The end-of-day begin, `EndOfDayBegin`, ends
trading; no component shuts down on it. It is sequenced by the sequencer, so it has a definite place among the execution
reports, and no order record follows it: from the close, which comes before the begin, the leading sequencer refuses every
member's new order and cancel, and the begin is written only once the matching engine holds no report the WAL does not
already hold. The leading sequencer writes the end-of-day end, `EndOfDayEnd`, once the follower sequencer and both
publishers hold every record up to the begin, or a limit of time set for each environment has passed. Every component
shuts down when it receives the end-of-day end, and its launcher archives its files.

**Why the sequencer does not wait for OAR.** The external record is for systems outside the venue, and members' trading
must never depend on them, on the day or on the next one. The sequencer is the venue's own software, so its end of day
depends on nothing outside the venue. What OAR has not published when the day ends is not lost: it is in the day's
archived WALs, and OAR publishes it from them (section 13.8).

**OAR finishes its own day.** OAR follows the technical events (section 4.4), so it learns of the end-of-day end like
every other component. Rather than stopping at once, it goes on until the external messaging system has confirmed every
event of the day, or until `end_of_day_wait`, a limit of time in its configuration, has passed, and then stops. On a normal
day OAR is a fraction of a second behind, so the day's external record is complete before OAR stops, and nothing has to be
published from the archive. The waiting is part of OAR's normal work, done before the process is told to stop, so the
framework's limit on how long a thread may take to stop does not come into it. OAR does not call `rd_kafka_flush()` to
wait, because librdkafka delivers the confirmations it collects to whichever thread calls it; OAR goes on as it does all day,
while the helper thread goes on collecting the confirmations (section 3.3), and stops once every execution report up to the
day's last one, which the end-of-day begin names (below), is finished with: its event is confirmed, or it has no event.
While it waits it reports any problem and keeps trying, and never treats an unconfirmed event as done. When it stops, it
stops as every other component does at the end of the day: its process exits with the status that tells its launcher to
archive its files.

**Only the leading OAR instance waits, and it goes on leading although its lease runs out.** The arbiters stop when the
end-of-day end arrives, as every component does, so from then on no lease can be renewed or granted. The OAR instance that
leads when the end arrives therefore goes on leading until it stops, whatever becomes of its lease: with no arbiter running,
no other instance can be given the lead. Every other instance stops as soon as the end arrives, including one whose role is
not yet settled, because with no arbiter running its role could never be settled. Two consequences are accepted. If both
instances believed they led at the moment the end arrived, both go on, and some events are published twice; consumers
already discard a repeated event. And if the leading instance is lost while it waits, the other has already stopped, so
nobody takes over the last events of the day. They are not lost, because they are in the day's archived WALs, and the
matching engine publisher reports the day incomplete (below), so a person knows to have them published from there
(section 13.8). The leading matching engine publisher, which stays up after the end in the same way, goes on leading in the
same way.

**How long OAR waits is set for each environment.** `end_of_day_wait` is in the `[end_of_day]` section of OAR's
configuration. `deploy.py` takes it from `[oar] end_of_day_wait` in the environment file, and refuses to deploy an
environment that runs OAR and does not set it, because the right time depends on how fast that environment's external
messaging system confirms what it is given. It must be more than nothing.

**The end-of-day begin names the day's last execution report, and that is how OAR knows it has them all.** OAR reads
the execution reports and the technical events from two separate topics of the publisher, which the publisher sends
independently of each other, so the end-of-day end can arrive while execution reports from earlier in the WAL are still
on their way. The sequence numbers alone cannot settle it: the `execution_reports` topic carries only execution reports,
so gaps between their numbers are normal, and a gap does not say whether a report is still to come. The leading sequencer
writes every execution report into its WAL, and writes the end-of-day begin only once the matching engine holds no report
the WAL does not already hold, and no report follows the begin (R-0173). So when it writes the begin it knows the
sequence number of the day's last execution report, and it records that number in the begin, or 0 if the day had none.
Because the number is in the WAL record, every follower and every replay reads the same one. OAR has every execution
report of the day once its subscription to `execution_reports` has delivered the report with that number. The number is a
fact about the trading day, and any other reader of the WAL can use it in the same way.

**A person is told when a day ends with its external record incomplete.** Two components report it at Critical, because
either may be unable to:

- **OAR**, if `end_of_day_wait` passes before every event has been confirmed. It names the trading day and the last event
  the external messaging system confirmed, so that a person knows from where the record has to be completed.
- **The leading matching engine publisher**, which knows the last record OAR acknowledged, and OAR acknowledges an
  execution report only once it is finished with it: its event is confirmed, or it has no event. The publisher already
  stays up for a short time after the end-of-day end, so that a subscriber reconnecting meanwhile still receives it. The
  leading publisher stays up longer if it has to, until OAR has acknowledged the day's last execution report, the one the
  end-of-day begin names, for no longer than `end_of_day_wait` and five seconds more. The five seconds are because OAR counts
  its own `end_of_day_wait` from when it receives the end-of-day end, which is a little after the publisher writes it; without
  them, an OAR that finishes at the very end of its own wait would be reported as having failed. If OAR has not acknowledged
  the day's last execution report by then, the publisher names the trading day, the last execution report OAR acknowledged,
  the day's last one, and whether any OAR was subscribed when the day ended, and stops. It reports even when OAR is not running at all. The
  publisher that is not leading serves no OAR, so it does not wait. The publisher takes the time from
  `[recorder_backlog] end_of_day_wait` in its configuration, which `deploy.py` fills in from the same `[oar] end_of_day_wait`
  as OAR's own.

Each says that the day's archived WALs must be kept until the record has been completed from them (section 13.8). Critical
records go to syslog, which production monitoring watches.

**If the external messaging system is lost, the venue still trades, and the next day still starts.** What else is done when
the whole cluster is lost is to be decided (section 12.3). Trading goes on, the day ends as usual,
OAR and the publisher report the day as incomplete, and the next day starts as usual. Every record is in the sequencers',
matching engines' and publishers' archived WALs, and OAR publishes each day that is not complete once it can reach the
system again (section 13.8).

If OAR is told to stop at any other time during the day, it stops reading, closes its producer and
finishes. Nothing is lost: whatever was unconfirmed is published again when it next starts during the
same day (section 12.1), or from the archived WALs if the day has ended by then (section 13.8).

### 13.7 How OAR notices that it cannot reach Kafka, and why this is not monitoring Kafka

**What OAR does.** librdkafka keeps its own connections to the brokers, notices when it loses them, and tells
OAR. OAR passes that on to a person when it has lasted too long:

- OAR is **unable to store events** while librdkafka has no connection to any broker, while events are waiting and
  none has been confirmed, or while OAR does not know where to resume (section 12.1), because nobody can say what the last event
  stored is or because it is of a later trading day.
- When that has lasted for `cannot_store_alarm_after` (60 seconds, section 10.2), OAR logs it at Critical, once, with
  the reason librdkafka gave. Critical records go to syslog, which production monitoring watches.
- When OAR can store events again, it logs that at Info.
- The instance that is not leading does the same for its own connection, which only reads (section 12). Its record says that
  it is not the leader, so that a reader knows that events are still being published and that what has been lost is the
  protection of the second instance. Trading is not affected.
- Throughout, OAR leaves librdkafka to reconnect. It never gives up and never shuts down because of it.

OAR sends nothing to Kafka to find this out. It has no health check, no test event and no timer that calls Kafka.

**The objection.** The usual advice is that an application should not check the health of a Kafka cluster. Kafka
manages its own health: it detects a failed broker and chooses new leaders by itself. Its client libraries follow those changes and
reconnect by themselves. librdkafka's manual says of the errors it reports that "an application typically does not
have to perform any action when an error is raised", because the client recovers by itself. Watching the cluster is a job for a monitoring program, run by
whoever runs Kafka. One monitor sees the whole cluster, whereas each application sees only its own connections, and a check in
every application adds load and gives conflicting reports.

**That advice is right, and OAR follows it.** There are two different questions, and OAR answers only the second:

| Question | Who can answer it | Who does |
|---|---|---|
| Is the Kafka cluster healthy? | Something that watches every broker | Kafka's own monitoring, run by whoever runs Kafka |
| Can OAR store its events? | Only OAR | OAR |

The answers can differ. If a firewall rule changes, a password is withdrawn or a certificate expires, Kafka's monitoring
truthfully reports a healthy cluster while OAR can store nothing. A component that reports that it cannot do its own job is
not monitoring Kafka, any more than a gateway that reports that it has lost its sequencer is monitoring the sequencer.
The venue's operators also need to be told by the venue, because systems outside it receive nothing while OAR cannot
publish (section 13), and a day that ends before OAR has published everything has to be completed from its archive (section 13.6).

**Why OAR does not wait until an event fails.** On a quiet day there could be hours between one event and the next. The fault
would come to light only when somebody traded, or at the end of the day. librdkafka already knows sooner, so
saying nothing would keep back something OAR had been told.

**Why OAR does not raise the alarm at once.** A cluster can lose every broker and come back, for example
when it is restarted. In the tests, librdkafka reported that every broker was down, and then connected again without help
once they returned (section 12.2). A report of "all brokers down" is therefore not final. It becomes a matter for a person
only when it has lasted longer than a restart takes. The 60 seconds is a starting value, to be set from how long the
production cluster takes to restart.

**Why OAR does not go further and ask Kafka a question regularly,** such as what the last event on its topic is. This would be
closer to the checking that the advice warns against, and would find little more, because librdkafka already
exchanges messages with the brokers every 10 seconds to keep its knowledge of the topic up to date.

**What this does not notice until an event is published.** OAR can be connected to Kafka while Kafka would refuse its
events, for example because OAR's permission to write has been withdrawn, or because too few machines are running to
store an event safely. The second is a fault in the cluster, which Kafka's own monitoring reports. In both
cases OAR reports the fault once it has an event to publish.

**With Pulsar,** whether its client library tells an idle program as much has not been tested (section 14, question 1).

---

### 13.8 Publishing a past day from its archived WALs

At the end of each trading day the venue's files are archived, and the next day starts without them. OAR can publish a day
that has ended, from that day's archived WALs (R-0241). This is wanted for two reasons:

- **Recovery.** If the external record of a day is not complete when its files are archived, because OAR could not have
  every event confirmed within `end_of_day_wait` (section 13.6), or because events are found to be missing afterwards, OAR publishes the
  day again and the record is completed. The archive of such a day is kept until then.
- **Investigation.** A problem seen in production is investigated by publishing the production day's events from its
  archived WALs to a development environment's own Kafka, so that the consumers there are given what production's
  consumers were given. This is a special case, not routine work. Access to production's machines and data is tightly
  controlled, and developers are not allowed near either. When developers need something from production to investigate a
  problem, they make a special request. If it is granted, the people who run production supply the day's archived WALs,
  outside trading hours. The day is then published to the development environment's own Kafka, never to production's.

**Publishing a day again is safe.** Each event carries the producer identity, the trading day and the sequence number, and
is identical byte for byte each time it is published (section 11). A consumer that already holds an event discards it as a
repeat, so publishing the whole day again adds only the events a consumer did not have.

**How the day is read: a matching engine publisher runs over the archived WAL, and OAR subscribes to it as it does every
day.** The publisher is started in a replay mode, over one of the publisher's own archived WALs of the day. It follows no
sequencer, because there is none, and needs no partner instance or arbiters to lead, because it is the only one. It offers
the day's records on its topics as usual. It is told it is replaying by a command-line option, `--replay` followed by the archived
WAL's directory, given with `--trading-day`; everything else comes from its deployed configuration file, unchanged. With that
option it reads the WAL there instead of the one its configuration names, follows no sequencer, takes no lease, does not consult
its last-state file, which would say the day is over, and finds the day's last execution report and its end from the records the
WAL holds, which on a trading day it learns as they arrive from the sequencer. The option is on the command line because the
archive differs from one replay to the next, as the trading day does, and so that a replay is plain from the command that started it.
OAR is told it is replaying in the same way: `--replay` followed by the prefix, such as `recovery.`, given with `--trading-day`,
everything else coming from its deployed configuration unchanged. With that option it publishes to the topic's full name with the
prefix in front, for example `recovery.dev.venue.order_events`, and publishes at once, without a lease, because no arbiter or other
instance runs during a replay. It finds the replaying publisher at the addresses in its configuration, because that publisher listens
where the deployed one does, and it learns the trading day, finds its position in the topic and stops at the end of the day as it
does every day.

**A replay runs only while the venue is stopped,** between the end of one trading day and the start of the next. The replaying
publisher serves its topics on the ports the everyday publisher uses, and the replaying OAR connects to those addresses, so while
the venue runs the publisher could not open them, and OAR could connect to the venue's own publisher and publish the current day's
events to the replay topic as if they were the day being published. The procedure therefore refuses to start while any program of
the installation is running, as the start of a trading day does. The day's end is when the incomplete day is reported, so the
evening is normally available; if it is missed, the replay waits until after the next day's end. A replay is never run while orders
are being matched, so that recovering a downstream record cannot slow or stop trading.

The archived WAL is copied to a working directory first, and the publisher is given the copy, which is deleted when the replay ends.
The archive itself is never opened: opening a WAL opens it for writing, may add empty segment files kept ready for new records, and
the publisher writes a snapshot file beside it, so a replay over the archive would leave it no longer as the end of day left it.
Until the record is complete the archive is the only complete copy of the day, so it is left exactly as it was. OAR is started in a replay mode too: it subscribes to that publisher, publishes each
execution report, and stops when it reaches the day's end-of-day events. Both are started with `--trading-day` set to the
day being published, as every component is on a trading day, so the archived files are of the day they are told and nothing
is refused. Everything from the subscription onwards is the code that runs every trading day, which is the reason for this
choice: recovery is rare, so it uses the route that runs and is tested every day rather than a second route of its own, such
as OAR reading the WAL file itself. Both ways would make the same events, because OAR makes each event from the execution
report with its own encoder either way. The procedure is the third of `trading_day.py`, beside `start` and `end`:
`trading_day.py replay --trading-day D --prefix recovery.`. It refuses while any program of the installation runs,
copies the publisher's archived WAL of day D to a working directory, starts the publisher and OAR for the replay, waits for both to
stop at the day's end, reports whether OAR had every execution report of the day confirmed, and deletes the copy.

**A past day is published to a topic of its own, never to the everyday topic.** Its name is the everyday topic's name with a
prefix: `recovery.` when production's record is being completed, and a prefix of the developer's choosing, such as `replay.`, in an
investigation. The everyday topic, and the rule section 11 gives consumers for it, are unchanged by either. A consumer that does not
read the recovery topic is not disturbed, and simply does not receive the missing events. Recovery and
investigation are the same mechanism with different prefixes.

**On a replay topic, a later trading day does not stop OAR.** Kafka keeps a replay topic's events for its retention period, so the
topic can hold a later day than the one being published: Tuesday recovered on Wednesday, and Monday found incomplete on Thursday. On
the everyday topic OAR stops when the last event stored is of a later trading day (section 12.1), because there it means the venue
was started for the wrong day or OAR was given another venue's topic. In a replay the day is given on the command line, so neither
can be the cause, and OAR instead publishes the day from its first record, as it does when the last event is of an earlier day. If
the last event is of the same day, from a replay cut short, OAR carries on after it, as on every day. A day partly replayed before
a later day was replayed is therefore published whole again, and consumers discard what they already hold by the rule of section 11.

**The topic for a past day is made by every deployment, before it is needed.** Deploying makes the `recovery.` topic beside each
topic OAR publishes to, as it makes the everyday one (section 10.5): with the same settings, with OAR's user allowed to write to it
and read it, and with its schemas registered in the schema registry under its own name. A development environment that is used to
investigate a problem lists the prefixes it uses in its environment file, and deploying makes those topics too. So a recovery
needs nothing from the people who run Kafka on the day the record is found incomplete, and every deployment checks that the
topic is there and right. The cost is a topic that is usually empty. OAR and consumers find an event's schema by the number the
event carries, which is the same on every topic, so the registration under the topic's own name serves the tools that look a
schema up by topic.

The venue does not control what consumers do with a recovery. It publishes the day whole, tells the people who run the consumers
that it has done so and which day it is, and section 11 tells them what to expect. How each consumer copes is for its owners to
decide.

## 14. Open decisions {#oar_external_stream_open}

Nothing remains open for Kafka. One question remains for Pulsar:

1. **Before section 12.1 is relied on with Pulsar.** Two checks, by experiment: that OAR can read
   the last event stored on a Pulsar topic, whatever the state of the topic; and that a
   Pulsar producer stores OAR's events with no gaps, including when events run out of time, which is the case
   that loses events with Kafka's client library (section 12.2). The same checks with Kafka are done. Also how a new leader waits for the broker to release
   the producer name (section 12), and how long that takes, and whether Pulsar's client library tells an idle
   program that it has lost its connection (section 13.7). The size of a Pulsar
   deployment is also still to be settled, and how split-brain is prevented in each of its layers: the brokers, the
   separate storage layer and the metadata store.

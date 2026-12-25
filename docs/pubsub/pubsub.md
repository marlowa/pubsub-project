# Pub/Sub {#pubsub}

The framework provides a **topic-based publish/subscribe primitive**: a publisher exposes one
or more named topics; any number of subscribers connect, replay the history they have missed,
and then stream new records live. Delivery is reliable and ordered, backed by a
[write-ahead log](../durability/wal.md) and paced by TCP.

This document describes the design and its decisions, then walks two concrete, runnable
examples: **publishing** (the Matching Engine Publisher) and **subscribing** (the `topic_probe`
diagnostic tool).

---

## Overview

A **topic** is a named stream of records. A record is one DSL-encoded message (a PDU) with a
sequence number and a publish timestamp. A **publisher** owns the WAL that records are appended
to and serves them to subscribers; a **subscriber** connects to a publisher, names the topic it
wants and a starting sequence number, and receives every record on that topic from that point
on.

The pieces:

| Piece | Role |
|-------|------|
| `TopicPublisher` | Reusable publisher side, one instance per topic. Streams records from the WAL to subscribers; handles subscribe, backpressure, retention, and leadership. |
| `TopicSubscriberThread` | Reusable subscriber base. Owns connecting to both publishers of a pair, the subscribe handshake, keeping to the publisher that leads, dedup, and acking; delivers each fresh record to `on_pubsub_message()`, and passes every other connection and message to its derived thread. |
| `TopicSubscriberChannel` | The subscriber-side protocol state machine that `TopicSubscriberThread` drives. |
| The [WAL](../durability/wal.md) | The retained backlog. Fan-out is many cursors over one log. |
| The topic **catalog** | The set of recognised topic names and their member message types, generated from the DSL. |

The primitive is transport-agnostic at the seam: `TopicPublisher` decides *what* to send and
*to whom* and defers the actual socket work to its host application through the
`TopicPublisherHost` interface. This is what lets the same publisher run inside any
`ApplicationThread`.

---

## Design decisions

### D1 — Delivery is streamed and paced by the TCP socket, not by acks.

Records are pushed to each subscriber as fast as its socket will accept them. There is **no
per-record or per-page acknowledgement on the data path.** TCP already guarantees no loss, no
duplication, and in-order delivery within a connection, so an application-level ack would add a
round-trip per message for a guarantee the transport already makes.

Backpressure is the socket itself: a slow subscriber's send buffer fills, a non-blocking send
returns `EAGAIN`, and the publisher stops sending to *that* subscriber and resumes when the
socket signals writable again (`EPOLLOUT`). Because a reactor subscriber reads-then-processes-
then-reads, its socket-drain rate tracks its *processing* rate — so TCP backpressure genuinely
reflects how fast the subscriber consumes, not merely network speed.

### D2 — The WAL is the backlog; a lagging subscriber costs a cursor, not RAM.

Each subscriber has its own [WAL cursor](../durability/wal.md#wal_cursor_replay). Catch-up and live
delivery are the *same* path: the publisher reads the next record after the cursor, whether that
record is a year old or a microsecond old. A subscriber that falls behind does not cause the
publisher to buffer anything in memory — it simply holds an older cursor position over the same
retained log. The retained WAL *is* the buffer, shared by every subscriber.

This is the decision that makes fan-out to many subscribers at different positions cheap, and it
is why pub/sub is built on the WAL rather than on per-subscriber queues.

### D3 — Pages batch records to amortise the epoll round-trip, without adding latency.

Delivery is still one `TopicPage` per writable notification — that is what keeps it socket-paced
— but a page carries a *batch* of up to `max_records_per_page` records (default 256), bounded by
an encoded-payload budget kept well under the outbound slab and decode arena. Batching amortises
the one-epoll-round-trip-per-page cost over many records, which is the dominant throughput cost
when catching up. When only one record is available (the live, one-at-a-time case) the page
carries one, so batching **never adds latency** on the live path. The `TopicPage` wire format
carries a record list, so this is purely a pacing choice, not a protocol change.

### D4 — Slow consumers are dropped explicitly and recoverably, never silently.

Transient slowness is absorbed by the WAL and a per-topic retention window, `max_lag_records`, which `TopicPublisher` is given when it is
made; 0 means no window. **The matching engine publisher gives 0 for each of its topics, so it never drops a subscriber for being
behind.** Its setting `subscriber_lag.default_max_lag_records` is read but has no effect ([BUG-0334](../bug_list.md#bug_0334)).

Where there is a window, "too slow" means a subscriber's acknowledged position has fallen more than
that window behind the head of the log. When that happens:

- **Best-effort notice:** a `TopicLagged` signal (reason + oldest-retained sequence number) is
  sent on the subscriber's control channel and the connection is closed.
- **Reliable signal on resubscribe:** however a subscriber dropped, when it reconnects and asks
  for a sequence number older than the window allows (the head minus `max_lag_records`), the
  publisher clamps the start forward and tells it *where the stream now begins*
  (`accepted_from_seq_no` greater than requested). A reconnecting subscriber is by definition
  reading, so this signal always lands.

The window decides what the publisher will serve, not what the log holds: nothing deletes the log's
records while the venue runs (see [WAL](../durability/wal.md)).

Data loss is therefore always **explicit and recoverable** (reconnect and accept the gap),
never a silent hole.

### D5 — A separate control channel keeps signals off the data path.

Each subscriber opens **two** TCP connections to the publisher's single port: a **data** channel
(bulk record delivery) and a **control** channel (rare out-of-band signals — lag warnings, the
periodic truncation cursor, heartbeats). The control channel is kept nearly empty so its socket
never backs up, giving prompt out-of-band delivery even when the data connection is saturated.
Each connection carries a `role` field (`Data` or `Control`) and a shared `subscriber_id`; the
publisher correlates the pair by id. The two connections are **one logical subscription** — if
either drops, the pair is torn down.

### D6 — Acks survive, but only as a coarse position report.

The one thing a publisher still needs from a subscriber is **how far it has consumed**. So
`TopicAck` is not on the hot path: a subscriber reports its cursor *periodically* (every eight records, unless the
subscriber chooses another number), and the publisher compares it with the retention window to decide whether the
subscriber has fallen too far behind (D4). No log is trimmed during the trading day
([wal.md](../durability/wal.md), "Retention and truncation"), so the acknowledged positions are used only to tell how far behind a
subscriber is, never to decide what may be deleted.

**No retention window may ever apply to the order activity recorder**: the publisher keeps every record of the trading day for it, however far behind it falls. For the recorder, a gap would be a permanent loss of
events that R-0049 forbids, not something a consumer can recover from. However far behind it falls,
trading goes on, and the publisher reports at Critical when the oldest event not yet published is older
than a configured age (R-0240). See
[oar_external_stream.md](oar_external_stream.md) section 13.4.

### D7 — Only the leader publishes; on demotion, subscribers are dropped to rediscover.

A publisher runs inside an HA component and publishes only while it holds leadership. A non-leader
that receives a subscribe request answers `TopicNotLeader` and keeps both the connection and the request, which it
answers as soon as it leads. A subscriber connected to both publishers is therefore served by whichever leads, without a
separate discovery service. On losing leadership a publisher drops
all subscribers (`drop_all_subscribers`); they reconnect and rediscover the new leader. The WAL and
topic identity are unaffected by the role change.

### D8 — Topic identity is generated from the DSL; policy is hand-written.

Topics are a **recognised catalog**, not free-form strings. The split:

- **Identity** — a topic's name and its member message types (by pdu id) — is declared in the DSL
  and **generated** into the topic registry. It cannot drift from the pdu ids because it is
  derived from the same schema that defines them.
- **Policy** — per-topic retention window, lag threshold, page size, listener port — is
  hand-written configuration, validated at load against the generated registry.

A publisher's membership test (`is_member(pdu_id)`) therefore comes straight from the generated
catalog: a record is served on a topic if and only if its pdu id is a declared member.

---

## Publishing — worked example: the matching engine publisher

The **matching engine publisher** (`applications/matching_engine_publisher/`) is the reference publisher. It tails the
order flow and republishes it on three topics — `orders` (new-order and cancel PDUs),
`execution_reports` (ERs), and `technical_events` (each `TechnicalEvent`: the venue's phase, trading
day, and whether trading is halted) — for downstream consumers that do not sit on the low-latency
core path.

The publisher owns one `TopicPublisher` per topic over a **shared WAL**, and implements
`TopicPublisherHost` so the publishers can send and disconnect through the owning
`ApplicationThread`. The essential wiring:

1. **Construct one publisher per topic**, giving each its topic name, its membership predicate
   (from the generated catalog), and the WAL directory:

   ```cpp
   orders_publisher_(*this, to_string(Topic::orders), pdu_in_topic(Topic::orders), wal_directory);
   er_publisher_(*this, to_string(Topic::execution_reports), pdu_in_topic(Topic::execution_reports), wal_directory);
   technical_events_publisher_(*this, to_string(Topic::technical_events), pdu_in_topic(Topic::technical_events), wal_directory);
   ```

2. **Route inbound subscribe requests by topic name** to the matching publisher; fan `on_ack`,
   `on_connection_writable`, and `on_connection_lost` to every publisher (each no-ops on a
   connection it does not own).

3. **On every appended record, notify both publishers** so an idle subscriber's cursor wakes and
   streams it:

   ```cpp
   orders_publisher_.notify_record_appended(seq_no, pdu_id);
   er_publisher_.notify_record_appended(seq_no, pdu_id);
   ```

   Each publisher ignores a pdu id that is not a member of its topic, so the same call is safe on
   both. A live record must be **in the WAL before** `notify_record_appended` — catch-up and live
   delivery share the one cursor path (D2).

4. **Track leadership.** On a role change the publisher calls `set_leader(true/false)` on both
   publishers; publishers start non-leader and only begin serving once leadership is adopted, and
   `drop_all_subscribers()` runs on leader→follower (D7).

Everything else — per-subscriber cursors, page batching, backpressure, retention, the
data/control pairing — is inside `TopicPublisher` and is the same for any publisher. To publish a
**new** topic you declare it in the DSL, add a `TopicPublisher` for it, and route its subscribe
requests; you do not touch the streaming, pacing, or retention logic.

---

## Subscribing — worked example: `topic_probe`

`topic_probe` (`applications/topic_probe/`) is a tiny diagnostic subscriber — the minimal way to
watch a topic live — and it is the reference for how to write one. It connects to a publisher,
subscribes to one or more topics, each on that topic's port, and prints each record as a
structured, decoded dump, tagged with its topic name.

A subscriber subclasses `TopicSubscriberThread` and overrides **one** method,
`on_pubsub_message()`. The base class owns all the boilerplate: connecting to the publisher, the
subscribe handshake, routing inbound topic PDUs, dedup, and periodic acking. `topic_probe`'s whole
subscriber is:

```cpp
class ProbeThread : public pubsub_itc_fw::TopicSubscriberThread {
  protected:
    void on_pubsub_message(const pubsub_itc_fw::EventMessage& message) override {
        print_record(topic_name(), message.seq_no(), message.pdu_id(),
                     message.payload(), static_cast<size_t>(message.payload_size()));
    }
};
```

Key points a subscriber author needs:

- **The record is a borrowed, zero-copy view valid only for the duration of the call.** The
  payload points into the framework's buffers; a subscriber that needs to keep the bytes beyond
  the callback must copy them. `topic_probe` decodes and prints within the call, so it copies
  nothing.
- **`from_seq_no` selects the starting point.** `0` replays everything the publisher still retains
  and then streams live; a higher value starts nearer the head. Replay and live are one continuous
  stream to the subscriber (D2) — there is no separate "I am now live" event to handle.
- **Decoding a record is a pdu-id dispatch to the generated view.** `topic_probe` switches on
  `message.pdu_id()` to the matching generated `...View`, decodes it into a `BumpAllocator` arena,
  and prints the generated `to_string`. Because the dump is generated from the same DSL that
  defines the wire format, it cannot drift from the schema:

  ```cpp
  case app::ExecutionReport::message_pdu_id:
      decoded = decode_and_dump<app::ExecutionReportView>(payload, payload_size);
      break;
  ```

- **The thread follows the publisher that leads.** It is given the names of the publishers' services,
  one for each publisher of the pair, connects to each, and asks each for the topic after the last
  record it has applied. The publisher that leads answers with pages; the other replies
  `TopicNotLeader` and keeps both the connection and the request, and answers the request as soon as
  it becomes the leader, so after a change of leader the thread is served by the new leader at once,
  and no connection is opened or closed while the publishers keep their roles. A record that
  arrives from both publishers around the change is delivered once, because a record at or below
  the last sequence number applied is discarded. `topic_probe` is given one service per topic, the
  port named on its command line, so it is pointed at the publisher that leads.
- **A thread with other work can be built on it.** The thread claims only the connections it made
  to the publishers and the messages that arrive on them. Every other connection and message goes
  to `on_other_connection_established()`, `on_other_connection_lost()` and
  `on_other_framework_pdu_message()`, and its first event to `on_started()`, which a derived thread
  implements in place of the `ApplicationThread` functions they stand for. The arbiters, the witness
  and the authentication services are built this way, to learn of the end of the trading day from
  the `technical_events` topic ([start_and_end_of_day.md](../venue/start_and_end_of_day.md),
  section 4.4).

To run it:

```bash
topic_probe                                          # every topic: replay what is retained, then stream live
topic_probe --topics=execution_reports --from-seq-no 9000
topic_probe --topics=orders --host 10.0.0.2
topic_probe --topics=technical_events --port 11047   # the secondary publisher's technical_events topic
```

The ports are the primary publisher's deployed defaults (`orders` → 11040, `execution_reports` →
11041, `technical_events` → 11046). `--port` gives the port of a single topic instead, which is how
a secondary publisher is watched. Stop with Ctrl-C.

---

## A subscriber that waits for confirmation {#pubsub_confirming_subscriber}

Some subscribers have not finished with a record when `on_pubsub_message()` returns. The order activity recorder hands each
event to Kafka and learns only later whether Kafka has stored it
([oar_external_stream.md](oar_external_stream.md), sections 2 and 13.4). `TopicSubscriberThread` gives such a subscriber three
things.

**It says itself how far it has finished.** A thread made with `TopicAcknowledgeWhen::Finished` calls `finish_through()` with the
number of the last record it has finished with, and the publisher is told of no record beyond it. Three details follow from that:

- The publisher is told after every eight numbers, and also as soon as everything delivered is finished with. Otherwise, in a
  quiet period, a subscriber that had finished everything would go on looking a few records behind.
- The publisher also takes the record that a subscription starts after as the subscriber's position. So when such a thread
  connects again it asks for the records after the last one it has finished with, not the last one delivered. Those that were
  delivered already are sent a second time, and discarded by their numbers.
- A publisher that becomes the leader answers a request made when the connection was made, and so takes the subscriber to be where it was
  then. The thread tells it the present position as soon as it answers.

**It can stop reading and start again.** `pause_topic()` stops reading from both publishers and `resume_topic()` starts again. The
publisher's sends are held up, as D1 describes, and the records wait in its WAL. A connection made during the pause is stopped
before the subscription is sent on it, so nothing arrives. Pages the reactor had read before the pause are still delivered; calling
`limit_messages_waiting()` for each connection as it is made sets how many there can be.

**It can ask for records again.** `ask_again_after()` names a record, and the records after it are delivered again. The thread closes
its connections to both publishers, ignores whatever is still to come on them, and connects again at once. It cannot use the same
connections, because pages sent for the earlier subscription may be waiting in its queue. Those pages hold later records, and
nothing in a page says which subscription it was sent for, so applying them would miss the records between.

All three are called on the subscriber's own thread. `finish_through()` and `ask_again_after()` can be called while a record is being
delivered; after `ask_again_after()` the rest of that record's page is not delivered.

---

## Subscribing at several positions in one thread: the drop copy gateway

`TopicSubscriberThread` holds one subscription, to one topic, starting at one position given when the thread is made.
A thread that needs several subscriptions at once, each at its own position in the WAL and each started and stopped on
its own, drives `TopicSubscriberChannel` directly instead, implementing `TopicSubscriberChannelHost` to send the channel's
subscribe requests and acks on its connections.

The drop copy gateway (`applications/drop_copy_gateway/DropCopyThread.cpp`, and
[drop_copy.md](../venue/drop_copy.md), section 4.1) does this. It holds one channel for each drop copy session whose
client is logged on, starting after the last record that session has looked at, so sessions that logged on at
different times, or read at different speeds, are each at their own place in the publishers' WAL. Each channel's
connections to the two publishers are made to services named for that session, because the reactor keeps one
connection for each service name. The channel does the same work for each session as it does inside
`TopicSubscriberThread`: it asks each publisher for the records after its position, is served by the one that leads,
and discards a record it has already had by its number.

---

## The wire protocol, at a glance

The topic PDUs are defined in the DSL alongside the application messages. A subscriber and a
publisher exchange:

| PDU | Direction | Purpose |
|-----|-----------|---------|
| `TopicSubscribeRequest` | subscriber → publisher | Names topic, `subscriber_id`, `from_seq_no`, and channel `role` (Data/Control). One is sent on each of the two connections. |
| `TopicSubscribeAck` | publisher → subscriber | Confirms the subscription and reports `accepted_from_seq_no` — where the stream actually begins (may be clamped forward; see D4) — and `newest_seq_no`, the newest record in the publisher's WAL when it accepted the subscription, which the drop copy gateway uses to mark the copies of reports published before a client's logon ([drop_copy.md](../venue/drop_copy.md), section 4.3). |
| `TopicPage` | publisher → subscriber | A batch of records on the data channel (D3). |
| `TopicAck` | subscriber → publisher | The periodic report of how far the subscriber has consumed (D6). |
| `TopicNotLeader` | publisher → subscriber | The endpoint is not the leader; reconnect to the leader (D7). |
| `TopicLagged` | publisher → subscriber | Best-effort out-of-band lag notice on the control channel (D4). |

Because the identity of every topic and the pdu ids of its members are generated from the DSL,
these PDUs and the topic catalog are always in step with the messages they carry (D8).

---

## See also

- [WAL](../durability/wal.md) — the retained backlog that pub/sub streams from and replays.
- [Serialisation DSL](../framework/serialisation_dsl.md) — how records and topic PDUs are encoded; the
  generated views and `to_string` dumps.
- [Sequencer](../venue/sequencer_app.md) and
  [WAL and High Availability](../availability/wal_and_ha.md) — the order flow the publisher republishes, and the
  leadership model a publisher runs under.
- [Reactor](../framework/reactor.md) — the event loop that drives the writable-pacing and connection paths.

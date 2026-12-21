# Order activity recorder {#order_activity_recorder}

The order activity recorder publishes, outside the venue, an event for each execution report that changes an order. Systems
outside the venue, such as surveillance, reporting and the web page that shows the orders, read the events from an external
messaging system instead of connecting to the venue. Kafka is the external messaging system in use.

This document says what the recorder does and where its parts are. The reasons for each choice, and the measurements behind them,
are in [the design](../pubsub/oar_external_stream.md), and the section of the design is named at each point. How to run it is in
[the operations guide](../operations/order_activity_recorder.md).

## Role

- It reads two topics of the matching engine publishers: `execution_reports`, the records it makes events from, and
  `technical_events`, from which it learns the trading day and when the day ends.
- For each execution report that changes an order it publishes one event, `OrderEvent`, encoded with Avro, to one topic,
  `order_events`, whose full name has the environment's prefix in front, such as `dev.venue.order_events`. The topic has one
  partition, so that consumers receive the events of the whole venue in one order (design, section 9).
- It tells the publisher that it has finished with an execution report only when the report's event, and every event before it,
  has been confirmed as stored by Kafka. Until then the publisher keeps the report in its WAL, so nothing is lost if the recorder
  stops.
- Trading never waits for it. If it falls behind or stops, the venue trades on, and the leading publisher raises an alarm once an
  execution report has waited longer than `backlog_alarm_after` (design, section 13).

## Where it starts publishing

Whenever it starts, and after every failure, the recorder asks Kafka for the last event stored. If that event is of the venue's
trading day, it asks the publisher for the execution reports after it; if it is of an earlier day, or there is none, it asks for
the reports from the start of the day. After a failure it first replaces its connection to Kafka and forgets every event not yet
confirmed: the publisher still has every report of the day, so those are published again (design, section 12.1).

Every event carries the producer identity, the trading day and the sequence number of its execution report, and is the same byte
for byte each time it is published. A consumer recognises an event published twice by those three and keeps one (design,
section 11).

If the last event stored is of a later day than the venue's, the recorder publishes nothing, because consumers would discard what it
published as older than what they hold, and says so at Error: the venue was started for the wrong day, or the external messaging
system holds events it should not. A replay is not refused for this, because it publishes to a topic of its own.

## Two instances, of which one publishes

With high availability on there are two recorders, primary and secondary. Which one leads is decided by leases granted by the
arbiters, as for the venue's other pairs. Only the one that leads reads the execution reports and publishes. The other reads
nothing, and keeps a connection to Kafka that only reads, so that it can report when it could not take over (design, section 12).

## When Kafka is slow or cannot be reached

- **Back-pressure.** When `unconfirmed_high_watermark` events (50,000) have been handed to Kafka and not yet confirmed, the recorder
  stops reading from the publisher, and reads again when no more than `unconfirmed_low_watermark` (25,000) are unconfirmed
  (design, section 13.4).
- **A failed or late publish.** When Kafka says an event was not stored, or the oldest unconfirmed event has waited longer than
  `confirmation_timeout` (30 seconds), the recorder replaces its connection to Kafka, waits `retry_delay`, and starts again after
  the last event stored (design, section 13.5).
- **The alarm.** When the recorder that leads has been unable to have events stored for `cannot_store_alarm_after` (60 seconds), it
  logs at Critical that systems outside the venue are not receiving events, and goes on trying. The recorder that does not lead
  logs at Critical when it has had no connection to Kafka for that long, because it could not take over (design, section 13.7).

## The end of the trading day

The end-of-day begin names the day's last execution report. The leading recorder stops once every report up to that one has its
event confirmed. If `end_of_day_wait` passes after the end-of-day end first, it logs at Critical that the day's external record
is incomplete, naming the last report confirmed, and stops; the rest of the day is then published from the day's archived WALs.
The recorder that does not lead stops when the end-of-day end arrives, because it has nothing to publish. Either exits with
status 3, the status every component uses for the end of the day (design, section 13.6).

The leading matching engine publisher stays up until the recorder has acknowledged the day's last execution report, so that the
acknowledgements have somewhere to go, for no longer than `end_of_day_wait` and 5 seconds more. If that time passes first, the
publisher too reports at Critical that the day's external record is incomplete, which it does even when no recorder is running.
Nothing else waits: the sequencers and the gateways have already stopped.

## Publishing a past day again

`trading_day.py replay` publishes a day that has ended from its archived WALs, while the venue is stopped. It starts a matching
engine publisher over a copy of the day's archived WAL and a recorder, each with `--replay`, and the recorder publishes to the
topic's name with a prefix in front, `recovery.` unless another is given, never to the everyday topic (design, section 13.8).
`[recorder_backlog] replay_execution_reports_per_second` in the publisher's configuration makes the publisher give the day at a
chosen rate instead of all at once, for measuring the recorder; 0, the deployed value, gives the whole day at once
([the start and end of the day](start_and_end_of_day.md), section 4.5).

## Metrics

The recorder's metrics are in the scope `recorder_thread`:

| Metric | What it is |
|---|---|
| `recorder_events_unconfirmed` | Events handed to Kafka and not yet confirmed as stored |
| `recorder_oldest_unconfirmed_event_age_seconds` | How long the oldest unconfirmed event has waited, 0 when none is waiting |
| `recorder_event_confirmation_nanoseconds` | A histogram of the time from an event being handed to Kafka to its being confirmed |
| `recorder_publishes_failed_total` | Times Kafka refused an event or said one was not stored |
| `recorder_publishes_timed_out_total` | Times the oldest unconfirmed event waited longer than `confirmation_timeout` |

The leading matching engine publisher reports how far behind the recorder is, in the scope `publisher_thread`:
`recorder_records_behind`, `recorder_oldest_waiting_age_seconds`, `recorder_backlog_alarm_after_seconds` and
`recorder_backlog_alarm_raised` ([metrics](../operations/metrics.md)).

## Port Allocation

In the development environment, `environments/dev.toml`:

| Port | What listens there |
|---|---|
| 11041, 11043 | The `execution_reports` topic of the primary and secondary publisher, which the recorders connect to |
| 11046, 11047 | The `technical_events` topic of the primary and secondary publisher |
| 11048, 11049 | The primary and secondary recorder, for the other recorder of the pair |
| 9217, 9218 | The primary and secondary recorder's metrics |
| 11310 | Kafka |

## Configuration

`applications/order_activity_recorder/order_activity_recorder_primary.toml` and `_secondary.toml`, filled in by `deploy.py` from
the environment's `[oar]`, `[oar.kafka]` and `[order_activity_recorder_primary]` or `_secondary` sections. Section 10 of the design
explains every setting under `[external_messaging]`. The passwords for Kafka and for the schema registry are never in a file:
they come from the environment variables `PUBSUB_OAR_KAFKA_PASSWORD` and `PUBSUB_OAR_KAFKA_REGISTRY_PASSWORD`.

The environment's `[oar] enabled` says whether the environment runs the recorder at all.

## Code

| File | What it does |
|---|---|
| `applications/order_activity_recorder/RecorderThread.cpp` | Reads the topics, leads or follows, publishes, and stops at the end of the day |
| `applications/order_activity_recorder/OrderEventEncoder.cpp` | Makes an `OrderEvent` from an execution report |
| `applications/order_activity_recorder/UnconfirmedEvents.hpp` | The events handed to Kafka and not yet confirmed, in order |
| `applications/order_activity_recorder/CannotStoreAlarm.hpp` | When to raise and clear the alarm that events cannot be stored |
| `applications/order_activity_recorder/order_events.dsl` | The declaration of `OrderEvent` and its topic, from which the Avro schema and the encoder are generated |
| `libraries/external_messaging` | The interface to the external messaging system, and its Kafka and test implementations |

## See Also

- [The design of the recorder's external stream](../pubsub/oar_external_stream.md)
- [The operations guide](../operations/order_activity_recorder.md)
- [The schema registry](../operations/schema_registry.md)
- [The start and end of the day](start_and_end_of_day.md)

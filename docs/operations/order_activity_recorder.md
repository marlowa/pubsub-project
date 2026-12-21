# Running the order activity recorder

The order activity recorder publishes an event to Kafka for each execution report that changes an order, so that systems outside
the venue can follow the orders without connecting to it. What it does is described in
[the component's document](../venue/order_activity_recorder.md), and why in [the design](../pubsub/oar_external_stream.md). This
guide is for the person who runs it.

Trading never depends on the recorder. If it stops, falls behind or cannot reach Kafka, the venue trades on, the execution reports
wait in the matching engine publisher's WAL, and the recorder publishes them when it can. Every alarm below is about the record
outside the venue being late or incomplete, never about trading.

## What it needs

- **Kafka.** One cluster at each site, with the topic `<prefix>order_events`, such as `prod.venue.order_events`, created with one
  partition. The development environment runs a Kafka of its own on one machine, on port 11310.
- **The schema registry**, which holds the Avro schema of `OrderEvent`. Installing and running it is in
  [the schema registry's guide](schema_registry.md). If the registry does not answer within `startup_check_timeout` (5 seconds)
  as the recorder starts, the recorder carries on without the check; it never waits for the registry to publish.
- **Two passwords**, given in environment variables and never written in a file: `PUBSUB_OAR_KAFKA_PASSWORD` for the recorder's
  Kafka user, and `PUBSUB_OAR_KAFKA_REGISTRY_PASSWORD` for its user in the registry.

## Switching it on

The environment file's `[oar] enabled` says whether the environment runs the recorder. When it is true, `deploy.py` creates the
topics, refusing one that exists with a different number of partitions, and then registers the schemas in the registry. In an
environment that runs a Kafka and a registry of its own, as the development environment does, `deploy.py` also makes them ready,
and `devenv.py` starts them with the venue. When `[oar] enabled` is false, the recorder's configuration is still written, but
nothing is done to Kafka or the registry and no recorder is started.

The settings an operator is most likely to change are in the environment's `[oar]` section:

| Setting | What it does |
|---|---|
| `backlog_alarm_after` | How long an execution report may wait for the recorder before the leading publisher says at Critical that the recorder is behind. 120 seconds in the development environment. It must be longer than a restart of the recorder, the time it then takes to publish what built up meanwhile, and the other recorder taking the lead, each measured on the environment's own machines |
| `end_of_day_wait` | How long the leading recorder goes on after the end of the day for Kafka to confirm the day's last events. 60 seconds in the development environment |
| `producer_identity` | Carried by every event, and used by consumers to recognise an event published twice. It must never change while a consumer may still read events that carry the old one |

## Checking that it works

- **Its metrics** (scope `recorder_thread`; ports 9217 and 9218 in the development environment). On the recorder that leads,
  `recorder_events_unconfirmed` rises and falls with the order flow and comes back to 0 when the flow stops, and
  `recorder_oldest_unconfirmed_event_age_seconds` stays well under a second.
- **The publisher's view of it** (scope `publisher_thread`, on the leading matching engine publisher). `recorder_records_behind`
  stays small and `recorder_backlog_alarm_raised` stays 0.
- **The web page of orders**, at `http://localhost:8083/` in the development environment, shows the orders as consumers see them.

The recorder that does not lead publishes nothing, so its counts stay at 0. That is expected.

## The alarms, and what to do

Each is logged at Critical, which goes to syslog, where production monitoring watches for it.

**"the order activity recorder is behind"**, from the leading matching engine publisher. An execution report has waited longer than
`backlog_alarm_after`. The message says whether a recorder is subscribed. If none is, start the recorders, or find why they cannot
reach the publisher. If one is, it is not getting events confirmed by Kafka as fast as they arrive: look at its own alarms and at
Kafka. Nothing is lost, because the reports wait in the WAL. The alarm clears by itself when the recorder catches up.

**"events have not been stored in the external messaging system for ... or longer"**, from the recorder that leads. Kafka has not
confirmed an event for `cannot_store_alarm_after` (60 seconds). The message gives the reason Kafka gave. Look at Kafka: whether it
is running, reachable from the recorder's machine, and accepting the recorder's user. The recorder goes on trying by itself, and
when Kafka is back it publishes everything that waited.

**"this recorder has had no connection to the external messaging system"**, from the recorder that does not lead. Events are still
being published by the other one, but this one could not take over if that one stopped. Look at the same things for this
recorder's machine.

**"the external record of trading day ... is incomplete"**, from the leading recorder, the leading publisher, or both, at the end of
the day. Kafka did not confirm every event of the day within `end_of_day_wait`. The day has ended as usual. Keep the day's archived
WALs, and complete the record from them as below once Kafka is working.

## Restarting it

Either recorder can be stopped and started at any time, during the day or not. When the one that leads starts, it asks Kafka for
the last event stored and publishes the execution reports after it; events published again are recognised by consumers and kept
once. Stopping the one that leads makes the other take the lead within a few seconds, and it starts in the same way.

## Completing a day's record

After the end of the day, with every program of the installation stopped:

```
python3 scripts/trading_day.py replay --trading-day YYYYMMDD
```

It copies the day's archived WAL, publishes the day from the copy to the topic with `recovery.` in front of its name, such as
`recovery.prod.venue.order_events`, and says whether Kafka confirmed every execution report of the day. `--prefix` gives another
prefix in front of the name, for publishing a day to a development environment's Kafka to investigate a problem. The archive is
left as it was. It refuses to start while any program of the installation is running, because the replay uses the ports the venue
uses. Consumers that need the completed day read the recovery topic as well as the everyday one ([the design](../pubsub/oar_external_stream.md),
section 13.8).

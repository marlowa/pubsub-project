# The plan for building the order activity recorder {#oar_build_plan}

**Status: approved. Steps 1, 2, 2a, 3, 4, 5, 6, 7, 8, 8a, 9, 10, 11, 12, 12a, 14 and 15 are done. Step 13 is withdrawn.**

The design is in [oar_external_stream.md](oar_external_stream.md), and what is required is in the book, in the section on the
order activity recorder (OAR) and the two high availability sections on publishing. This document says only in what order the
parts are built, and how each is tested. "Section" below means a section of the design.

## How the plan is arranged

- **Each step leaves the project complete and working.** It ends with its tests passing, the whole build and test loop
  (`scripts/devsetup.sh`) passing, the documents brought up to date, and a commit.
- **Each new test is made to fail on purpose before it is believed.**
- **OAR is first built against the test implementation of the external messaging library, and Kafka is added afterwards.** The
  rules that keep events from being lost are then tested without Kafka, where a test can choose the exact moment at which
  something fails.
- **OAR runs in the development environment, and in the scenarios of `ha_test.py` written for it, until step 12.** Step 12 makes it
  run in the normal test runs too. The end of the day never waits for it (section 13.6).
- **Only Kafka is built.** Pulsar follows later, and has an open question of its own (section 14).

## The steps

### Step 1: the event, its schema and its encoder

Declare `OrderEvent` and the topic `order_events` in a DSL file of OAR's own. Add an output to the DSL generator that produces
the Avro schema and a C++ encoder (sections 4 and 5).

*Tested by* encoding events of every kind, with every optional field both present and absent, decoding them with Avro's own C++
library, and comparing every field. The Avro C++ library is used by this test only.

### Step 2: the checks on how the schema may change

Add the build's checks: a released schema never changes, every version is compatible with every other, and a new version only
adds, at the end (section 6.3). The check on compatibility uses Avro's Java library, from a small Maven module.

*Tested by* giving the checks schemas that break each rule in turn: a field removed, renamed, inserted in the middle or moved, an
enumeration value removed, and a released file edited. Each must fail the build. Version 1 of the schema is not marked as released
until the project itself releases version 1.0.0, which is not part of this plan, so it can still be corrected until then.

*Meets* R-0212 and R-0213.

### Step 2a: every field of the order is in the event

The matching engine copies every field of a new order into the report that accepts it, the FIX gateway and the drop copy gateway send
them on to their clients, and `OrderEvent` gains the fields it lacks:
`SecurityID`, `SecurityIDSource`, `ExDestination`, `ExecInst` and the group of underlying instruments (section 4.5).

The build gains a check that compares `OrderEvent` with the new order and the execution report made from the FIX data dictionary, and
fails if the event lacks a field that is not listed as left out on purpose. The Avro schema gains a description of the record and of
each field, which gives the field's FIX name and tag number (section 5.3).

*Tested by* unit tests in which an order has every field the venue's message has; by giving the check a dictionary with a field the
event lacks, a list that names a field the event has, and one that names a field no message has, each of which must fail the build; and
by measuring the time an order takes, before and after, because the report is longer.

*Measured:* the longer report adds nothing that can be seen to the time an order takes. The FIX gateway's own figure, from reading the
order to writing the first byte of its report, was 77.9 microseconds for the middle order with the change and 77.8 without it; runs of
the same programs differ by up to 1.6. Each figure is the middle one of five runs of 10,000 orders at 1,000 a second, with the two sets
of programs taking turns.

*Meets* R-0238, and the part of R-0237 that does not need OAR itself: the report and the event have every field, and step 5 fills in the
event from the report.

### Step 3: what OAR needs from the publish and subscribe library

Add three things to the classes a subscriber uses (section 13.4):

- the subscriber can say how far it has finished, and the publisher is told no more than that;
- the subscriber can stop reading from both publishers and start again, and a connection made while it is stopped is stopped too;
- the subscriber can ask for the records again, starting after one it names.

[pubsub.md](pubsub.md#pubsub_confirming_subscriber) describes how each behaves.

The drop copy gateway and `topic_probe` go on working as they do now.

*Tested by* integration tests with a real publisher: one that stops reading long enough for the publisher's sends to be held up,
one that loses its publisher while stopped, and one that asks for records again.

### Step 4: the external messaging library, with its test implementation

Create the library `external_messaging`: the interface, the reading and checking of its configuration, and the test
implementation (sections 3 and 10).

*Tested by* unit tests, and by the ThreadSanitizer build, because the test implementation reports its confirmations from a thread
of its own, as a real client library does.

### Step 5: OAR itself, as one instance, with the test implementation

Build the application. It learns the trading day, finds where to resume, turns each execution report into an event, publishes it,
and acknowledges the record once the event is confirmed. It stops reading at 50,000 unconfirmed events and reads again at
25,000. When a publish fails or takes too long, it starts again after the last event stored (sections 2, 4, 12.1, 13.4 and
13.5). Its configuration file is written in step 7, with the environment settings the file refers to.

*Tested by* integration tests with a real publisher, in which the test implementation:

- holds back confirmations while OAR is stopped and started again;
- fails one event in the middle of many;
- confirms nothing until OAR stops reading, and then confirms everything;
- already holds events of the same day, of an earlier day and of a later day when OAR starts.

In each, no event may be missing, the order must be right, and every repeat must be identical to the first copy.

*Meets*, with the test implementation, R-0049 to R-0051, R-0218, R-0220, R-0221, and R-0230 to R-0233.

### Step 6: the Kafka implementation

Build the part of the library that uses librdkafka: its settings (section 10.6), its helper thread (section 3.3), reading the last
event stored (section 12.1), and noticing that the connection is lost (section 13.7). It is built unless the CMake option
`ENABLE_KAFKA` is off.
Every build already finds librdkafka, version 2.15.1 ([building.md](../orientation/building.md)).

*Tested by* the tests of step 5 run again with a real Kafka. Kafka is also killed and restarted, frozen, and made to refuse
events, as `scripts/kafka_client_test.py` already does to librdkafka alone. All connections are encrypted, and use a password or a
certificate. `scripts/kafka_recorder_test.py` runs these tests. The build does not, because they need a Kafka release.

*Meets* R-0223 and R-0229.

### Step 7: deploying the Kafka side

The environment file describes Kafka. The development environment runs a Kafka of its own. The deploy step creates the topic,
grants OAR its permissions, and refuses settings that could lose events or stop publishing (section 10.5). Clearing the WALs also
empties the topic (section 12.1).

*Tested by* deploying against topics that each have one setting wrong: two partitions, a batch limit that is too small, one copy
enough to confirm an event, as few copies as must confirm one, compaction, and a machine lacking events allowed to take over. Each must
be refused with a message that names the topic and the setting. `scripts/kafka_deployment_test.py` runs these tests. The build does not,
because they need a Kafka release.

OAR does not start from the configuration this step writes until step 8 has added the schema's number to it.

*Meets* R-0219, the checks of R-0227, and the deployment part of R-0232.

### Step 8: the schema registry

Run Apicurio with Apache httpd in front of it. The deploy step registers the schema, writes its number into OAR's configuration
and saves an export of the registry. OAR checks its number when it starts (section 8.2), with libcurl. Java 21, httpd and `mod_ssl`
are added to the Rocky 8 image. The release contains the schemas (section 6.4).

*Tested by* a user without permission trying to register a schema, OAR started with the wrong number, OAR started while the
registry is down, and a registry that has lost its data and is restored from the export. `scripts/schema_registry_test.py` runs these
tests and others. The build does not, because they need a Kafka release and an Apicurio release.

*Meets* R-0211 and R-0214 to R-0217.

### Step 8a: logging in to Kafka with Kerberos

Add `kerberos` to the choices for `authentication`, beside `scram_sha_512` and `tls_certificate` (section 10.2). It is there only in a
build made with the CMake option `ENABLE_KAFKA_KERBEROS`, which uses a second build of librdkafka, in a directory of its own. The normal
build stays as it is, and no deployment uses Kerberos.

**What this step is for** is to study what librdkafka does to a program when it renews a Kerberos ticket. It runs the program `kinit` with
the C library's `system()`, so the kernel sends the program a SIGCHLD signal each time, which a program that handles that signal
for its own purposes does not expect. This is librdkafka's issue 4830.

*Tested by* OAR publishing to a Kafka that accepts only Kerberos, for longer than its first ticket lasts and over a new connection after
that; by a key that has been replaced, which is reported; and by a count of the SIGCHLD signals, which rises with each
renewal. `scripts/kafka_recorder_test.py --kerberos` runs these tests, with a Kerberos server of its own. The build does not.

### Step 9: the test consumer, and the whole path from an order to a consumer

Write the consumer that does what section 11 asks, and reports any event that is missing, out of order or different from an
earlier copy. The deploy step also gives the consumer its permissions, to read the topic and to save its position. Then run the whole venue: orders go in at a gateway, and their events come out at the consumer.

*Tested by* new scenarios in `ha_test.py`: OAR killed and restarted under load, the publisher killed, Kafka restarted, and two
trading days against one Kafka. The consumer itself is tested by giving it a stream with an event missing, two exchanged, one
repeated and one repeat altered.

The consumer is written in Java, in `java/order-event-checker`. `scripts/order_event_checker_test.py` gives it the faulty streams through a
real Kafka, and the scenarios are 150 to 153. Until step 12, OAR does not stop by itself at the end of the trading day, so scenario 153 stops it.

The same Java module holds the order viewer, a web page that shows the orders OAR has published (section 11.1). The same script tests it.

*Meets* R-0052 and R-0234, and gives R-0049, R-0051 and R-0232 their first scenarios.

### Step 10: two instances

Add the secondary instance. The two decide which leads as the venue's other pairs do. The one that does not lead keeps its
connection that only reads, and reports when it loses it (section 12).

*Tested by* scenarios that kill the leader under load, freeze it and let it continue, cut each instance off from Kafka in turn, and
restart the arbiters. They are scenarios 154 to 157 of `ha_test.py`; scenario 156 also tests the hand-over of step 11. Scenarios 150 to 153 run both instances too.

*Meets* R-0078, R-0079, R-0225 and R-0226.

### Step 11: the backlog alarm, and giving up the lead

The matching engine publisher measures the age of the oldest record OAR has not acknowledged, and reports at Critical when it is
older than `backlog_alarm_after`, and at Info when OAR has caught up (section 13.2). Trading goes on throughout (section 13.1).

**A leading OAR that cannot reach Kafka gives up the lead when the other instance says it can reach it** (section 12, R-0239). This
step builds that too: the message by which the instance that is not leading tells the leader whether it is connected, and the way the
leader gives up its lease and stays out of the vote long enough for the other to take over.

*Tested by* a scenario that stops Kafka for longer than `backlog_alarm_after` and shows that every order is still answered, that the
alarm is raised once, and that Kafka afterwards holds every event; one that restarts OAR within that time and shows no alarm; one that
cuts only the leader off from Kafka and shows that the other instance takes over; and one that cuts both off and shows that the lead
does not change hands.

*Meets* R-0239 and R-0240.

**The backlog alarm is built.** The publisher's measurement is `RecorderBacklogAlarm`, with unit tests in
`applications/matching_engine_publisher/tests/RecorderBacklogAlarmTest.cpp`, and the setting is `[oar] backlog_alarm_after`
(section 13.2). Scenario 152 keeps Kafka down until the leading publisher reports that the recorder is behind, and requires it to do
so once, no sooner than the alarm age, and to report that the recorder has caught up once Kafka holds every event. Scenarios 150 and
154 restart the recorders, and have the other instance take the lead, within the alarm age, and require that no publisher reports
the recorder behind.

**Giving up the lead is built.** The lease library's `PairLeaseAgent::give_up_leading` stops a leader acting and renewing its lease,
and keeps it from asking to lead again until it grants its peer a lease or the time it was given has passed; its unit tests are in
`libraries/pubsub_itc_fw/tests/PairLeaseAgentTest.cpp`. The recorder's message `RecorderConnectionReport`, in
`applications/order_activity_recorder/order_activity_recorder_peer.dsl`, carries each instance's connection to the other once a
second. The leading recorder gives way once it has had no connection for longer than `cannot_store_alarm_after` and the other said in
the last 3 seconds that it has one. Scenario 156 cuts the leader off and requires the other to take over and Kafka to hold every
event; scenario 158 cuts both off and requires the lead not to change for well past the alarm time.

### Step 12: the end of the trading day, and switching OAR on

The end of the day does not wait for OAR. On the end-of-day end, OAR goes on until every event of the day is confirmed, for
no longer than `end_of_day_wait`, and then stops. The matching engine publisher stays up until OAR has acknowledged every
execution report of the day, for no longer than the same time. If the time passes first, each reports at Critical that the
day's external record is incomplete (section 13.6). OAR then runs in the normal test runs of `ha_test.py`, as it already runs in
the development environment.

*Tested by* scenarios that end a normal day and show that Kafka holds every event of it; end a day while Kafka is stopped, and
show that the day ends on time, that OAR and the publisher each report it at Critical, and that the next day starts and trades;
and end a day while no OAR is running, and show that the publisher reports it.

*Meets* R-0222.

OAR knows it has every execution report of the day from the end-of-day begin, which carries the sequence number of the day's last
execution report, written by the leading sequencer (section 13.6, R-0242). This step adds that field to the technical event and
has the sequencer fill it in.

**Step 12 is built.** The leading sequencer fills in the sequence number of the day's last execution report in the
end-of-day begin. The leading OAR instance stops once every execution report up to the one the begin names is finished with,
or reports the day incomplete at Critical once `end_of_day_wait` has passed and stops; the instance that is not leading stops
at once; and `deploy.py` takes `end_of_day_wait` from `[oar] end_of_day_wait` in the environment file. The leading publisher
stays up until OAR has acknowledged the day's last execution report, for no longer than the same time and five seconds more,
and reports the day incomplete at Critical otherwise. Scenario 153 requires both recorders to stop of their own accord at the
end of its first day with the day's record complete, 159 ends a day with Kafka stopped, and 160 ends a day with no recorder
running; all three pass. Because the arbiters stop at the end of the day, the recorder and the publisher that lead when
the end arrives go on leading until they stop although their leases run out, and a recorder not leading then stops at once
(section 13.6). OAR runs in every scenario of `ha_test.py` that runs the matching engine publishers, when the Kafka and Apicurio
releases are named. In the 13 such scenarios that are not about OAR, both recorders
must still be running at the end, or have stopped for the end of the day. One Kafka and schema registry serve the whole
run of the suite and are emptied at the start of each scenario, because starting them takes about a minute. All 24
scenarios that run OAR pass in one run of the suite, in 30 minutes.

### Step 12a: publishing a past day from its archived WALs

OAR publishes a trading day that has ended, from that day's archived WALs, to recover a record that was not complete, or to give a
development environment's consumers what production's were given (section 13.8).

*Tested by* a scenario that ends a day while Kafka is stopped, archives its files, and then publishes the day from the archive, after
which Kafka holds every event once with repeats discarded; and one that publishes a whole day again to a topic that already holds it.

*Meets* R-0241.

The day is read by a matching engine publisher started in a replay mode over the archived publisher WAL, with no sequencer and no
partner instance, told so by the command-line option `--replay` with the directory of a copy of the archived WAL, the archive itself never being opened, to which OAR, in a replay mode of its own told by `--replay` with the topic prefix, subscribes as it does every day; both are started with `--trading-day`
set to the day being published (section 13.8). A third procedure of `trading_day.py`, `trading_day.py replay`, starts the two, as `trading_day.py start` starts a trading day.

The day is published to a topic of its own, named as the everyday topic with a prefix: `recovery.` to complete production's record,
another of the developer's choosing in an investigation; never to the everyday topic (sections 11 and 13.8). A replay runs only while the venue is stopped, and the procedure refuses otherwise. On such a topic a later
trading day does not stop OAR, which publishes the given day from its first record. Deploying makes each
such topic beside the everyday one, with its settings, OAR's permissions and its schemas registered, so it is ready before it is needed. Who may see production's
events in a development environment is settled: no developer, except through a special request which, if granted, is carried out by
the people who run production, outside trading hours.

**Step 12a is built.** `trading_day.py replay` is the procedure, described for operators in section 4.5 of
[the start and end of the trading day](../venue/start_and_end_of_day.md#start_and_end_of_day). The publisher's decision
of when a replay is done is `ReplayStop`, with unit tests in `ReplayStopTest.cpp`; the recorder's tests include an event
of a later day on a replay topic, which does not stop it. Scenario 161 of `ha_test.py` ends a day with Kafka stopped,
then publishes it again to the recovery topic, which must hold one event for each execution report of the day, in order,
while the everyday topic gains nothing. Scenario 162 publishes a whole day again twice, the second time adding nothing.
Check 8 of `trading_day_test.py` publishes a day archived by `trading_day.py end` again, and checks that the archive is
left as it was.

### Step 13: withdrawn

A site has one Kafka cluster, whose size is a balance between robustness and cost, so there is no second Kafka to move to. What the venue
does when the whole cluster is lost is to be decided later, and is not part of building OAR; the book and section 12.3 of the
design mark it as to be decided. The later steps keep their numbers.

### Step 14: metrics, speed, and the backlog alarm

Add the metrics of section 13.3 to OAR and the dashboard. Measure OAR at 100,000 events a second, reading from a publisher whose WAL
has been filled beforehand, because the venue's gateways and engine are not the subject of the measurement. Measure how long a
restart, a change of leader and the catching up take, and set `backlog_alarm_after` of step 11 from them.

*Tested by* at least three runs of each measurement, at the target rate and with no limit. The development machine can show whether
OAR's own work is fast enough. The figures for production have to be measured on the production machines.

*Meets* R-0228, as far as the development machine can show it.

**The metrics are built.** The recorder reports the events waiting to be confirmed and the age of the oldest, a histogram of the
time from publishing each event to its confirmation, and how many times its producer was replaced because an event was not
stored or a confirmation was too slow. The external messaging library reports how many of the Kafka cluster's machines the client
is connected to. The matching engine publisher reports how far the recorder is behind, how long the oldest unacknowledged report
has waited, `backlog_alarm_after`, and whether the alarm is raised. Each is listed in
[the metrics document](../operations/metrics.md#metrics), and the dashboard has a panel for each. In the development environment,
with one Kafka machine, 10,000 orders gave 20,000 events, of which 41% were confirmed within 2 ms and all but one within 5 ms.

**The measurements on the development machine.** Each reads a day of 3 million orders that the publisher's WAL holds already:
8,000,017 records, of which 5,000,001 are execution reports, giving 4,000,000 events. `trading_day.py replay` publishes the day
again to the recovery topic, which is emptied first, with `[recorder_backlog] replay_execution_reports_per_second` set in the
publisher's configuration (section 4.5 of [the start and end of the trading day](../venue/start_and_end_of_day.md#start_and_end_of_day)).
The development environment has one Kafka machine, whose files are on a disk of spinning platters, so these figures include that
disk. Each figure is from three runs of each kind, taken in turn.

- **At 100,000 execution reports a second** the recorder keeps up. The publisher writes the day in 50.000 seconds. The most records
  the recorder is behind at any of the once-a-second samples is 3,666 to 5,756, about 35 ms of the day; the most events waiting
  for Kafka's confirmation is 255 to 595, the oldest of them waiting at most 2.2 ms. Events are confirmed in 1.1 ms on average,
  98% within 2 ms and 99.9% within 5 ms.
- **With no limit**, the whole day in the WAL from the start, the recorder has all 4,000,000 events confirmed 12.97 to 13.18
  seconds after it subscribes: about 300,000 events a second, three to four times the target. At most 10,606 to 12,506 events
  wait for confirmation, below the 50,000 at which the recorder stops taking more, and they are confirmed in 8.6 to 9.0 ms on
  average. This is also how fast the recorder catches up after an interruption.
- **A restart and a change of leader**, from `ha_test.py` scenarios 150, 154 and 155, three runs of each, with the publishers'
  `recorder_oldest_waiting_age_seconds` sampled once a second. With both recorders killed and started again two seconds later,
  the oldest execution report waits 5.0 seconds for the recorder in every run; with the leading recorder killed, or frozen, and
  the other taking the lead, 2.0 seconds. The publisher's figure can be up to a second short, so the waits are up to 6 and 3
  seconds.

**`backlog_alarm_after` is 120 seconds**, as deployed. That is twenty times the longest wait a restart or a change of leader
causes, so neither raises the alarm, and a recorder that is down long enough to raise it has a backlog it clears at three to four
times the rate the venue writes it. The figures for production have to be measured on the production machines, with three Kafka
machines.

At the end of the day the end-of-day records reach the recorder 5.0 seconds after they are written, in each of the runs at
100,000 a second, although every execution report is acknowledged within a second: the publisher reads the whole day's records
again for the technical events subscription before it reaches them. That is [BUG-0351](../bug_list.md#bug_0351).

### Step 15: finishing

Check the book's and the design's claims against the code. Write the component's own document and its operations guide.

**Done.** The component's own document is [order_activity_recorder.md](../venue/order_activity_recorder.md), and its operations guide
is [order_activity_recorder.md](../operations/order_activity_recorder.md) in the operations documents. Each statement in them was
checked against the code. The design's names of files, settings and metrics were searched for in the code; its status paragraph and
its command for publishing a past day were corrected, and the book and the other documents that called the recorder unbuilt.

Version 1 of the schema is not marked as released here. That is done when the project releases version 1.0.0, and not before,
because until then the schema may still change without a new version.

## What is needed from Andrew

The decisions for steps 9 and 12 have been made, and are recorded in the design. The decisions for step 12a, in
section 13.8, have been made too.

---

Back to the [pub/sub index](../pubsub/README.md).

# Sequencer Application {#sequencer_app}

## Role

This document is about running the sequencer: its instances, its connections, its configuration and
its ports. What it does with orders, cancels and reports is in [Sequencer Design](sequencer.md).

Two instances run from one binary, `bin/sequencer`: `sequencer_primary` (instance 1) and
`sequencer_secondary` (instance 2), configured by `sequencer_primary.toml` and
`sequencer_secondary.toml`, which differ only in the instance number and the values the environment
file supplies.

```
sequencer <logfile> <config.toml> --trading-day YYYYMMDD
```

Every component takes the same three arguments. The trading day is the one the run is for: the sequencer writes it in
the start of day, and every file it writes during the day records it. Started for another day on files a day has left,
it refuses to start, naming each file and the day it belongs to ([start_and_end_of_day.md](start_and_end_of_day.md),
section 5).

## Startup

**Startup order does not matter.** At start each sequencer connects out to:

<!-- verify: present applications/sequencer/SequencerThread.cpp "connect_to_service(endpoint.service_name())" -->
- the report listener of every gateway instance that has an enabled `[[gateway]]` entry;
- the primary matching engine's order listener, and with high availability on, the secondary's;
- with high availability on, both arbiters and its peer sequencer.

Each connection is retried every two seconds until it answers, without limit. Starting the
sequencers before the gateways costs at most one retry interval before reports can flow, and loses
nothing, because there are no orders yet to report on.

Both instances make all of these connections, whichever of them leads, so a follower that takes the
lead already holds every connection it needs.

**With high availability off** (`[ha] ha_enabled = false`), the sequencer takes the next leadership
epoch and leads at once. It connects to no arbiter, no peer and no secondary matching engine, and
nothing waits for a follower.

**With high availability on**, it leads only while a majority of three voters (itself, its peer and
the arbiter pool) has granted it a lease that has not run out. It asks both other voters, and renews
its lease every renewal interval while it leads. When its lease runs out it stops leading at once.
See [Deciding leadership by majority, with leases](../availability/majority_leases.md). The value of
`ha_enabled` comes from the environment file's `[ha] enabled`, the one switch for the whole venue.

**On every start**, the sequencer opens its log, finds the last sequence number in it so that
numbering carries on from there, and starts writing a snapshot of the log's position every 30
seconds. It also fills its table of the command identifiers in the log, with high availability on
or off, in the background (see [Sequencer Design](sequencer.md)).

## Ports

In the development environment. The preprod, prod and test-1 environment files use the same numbers for the sequencers' own listeners.

| Port | Instance | What listens or connects |
|------|----------|--------------------------|
| 11001, 11002 | primary, secondary | Each sequencer's order listener: the gateways connect here |
| 11021, 11022 | primary, secondary | Each sequencer's report listener: the matching engines connect here |
| 11003, 11004 | primary, secondary | Each sequencer's peer listener; each connects to the other's |
| 11030, 11031 | primary, secondary | Each sequencer's listener for downstream subscribers, such as the matching engine publishers |
| 11050, 11051 | primary, secondary | Each sequencer's listener for operators, over which trading is halted and a halt lifted |
| 11010, 11011 | gateways | The FIX gateway instances' report listeners, which the sequencers connect to |
| 11110, 11111 | gateways | The binary gateway instances' report listeners |
| 11020, 11023 | engines | The primary and secondary matching engines' order listeners |
| 11200, 11201 | arbiters | The two arbiters |

## Configuration

| Section and key | Purpose |
|---|---|
| `[network] listen_port`, `execution_report_listen_port` | This sequencer's order listener and report listener |
| `[[gateway]] protocol`, `instance`, `enabled`, `host`, `port` | One entry for each gateway instance: its protocol (1 for FIX, 2 for binary), its instance number, and its report listener. An entry with `enabled = false` is skipped, and a sequencer with no enabled entry refuses to start |
| `[matching_engine]`, `[matching_engine_secondary]` | The two matching engines' order listeners |
| `[ha] ha_enabled`, `instance_id` | The venue-wide high availability switch, and this instance's number |
| `[ha] arbiter_primary_*`, `arbiter_secondary_*` | The two arbiters |
| `[peer] listen_port`, `host`, `port` | The connection to the peer sequencer: this instance listens on one port and connects to the other's |
| `[lease]` | The lease period, the allowance for clock drift and the renewal interval, from the environment's shared values so that every voter agrees |
| `[commands] most_new_orders_in_a_day` | The most new orders the venue takes in one trading day: 200 million in production. The table that stops a command being sequenced twice is reserved for twice as many entries, one for each new order and one for its first cancel; when the room left in it falls to `open_orders_capacity`, trading halts for the rest of the day ([the_record_of_commands_never_stops_trading.md](../availability/the_record_of_commands_never_stops_trading.md)) |
| `[commands] default_firm_new_orders_in_a_day` | The share of a firm that has none of its own in the database: the most new orders its comp ids together may place in one trading day |
| `[commands] open_orders_capacity` | The matching engine's open-order capacity, `order_book_region_capacity`: the room the table keeps for a cancel of every order that can be resting |
| `[commands] firm_shares_file` | Each firm's share and each comp id's firm, written by `db/export_credentials.py`; empty switches the shares off |
| `[commands] orders_held_at_most` | The most orders the leader holds in memory while it waits for its follower's acknowledgement or a voter's confirmation: 16,384. Orders beyond that wait in the log and are sent from there. Read only with high availability on |
| `[wal_subscriber] listen_port` | The listener for downstream subscribers |
| `[operator] listen_host`, `listen_port`, `tls_certificate_path`, `tls_private_key_path`, `tls_ca_path` | The listener for operators, over which `scripts/operator_halt.py` halts trading or lifts a halt. TLS only; a client is accepted only with a certificate signed by the authority `tls_ca_path` names, which may not be empty. Deployment makes the three files ([sequencer.md](sequencer.md), "Whether trading is halted, and the operator's halt and lift") |
| `[wal] directory`, `segment_size`, `check_interval_seconds` | Where the log is kept, the size of each segment file (4 MiB), and how often the WAL's gauge is published and its size checked (30 seconds) |
| `[wal] records_kept_for_publishers`, `bytes_kept_for_publishers` | The room for the copies of committed records kept in memory, so that records are sent to the publishers and to a following matching engine without being read back from the log: 32,768 records and 16 MiB |
| `[recovery] automatic_recovery_limit_seconds` | The longest the venue recovers by itself while no matching engine can trade: when the time without one, added to how long the catch-up under way will still take, passes it, the leading sequencer voids the orders it holds, cancels the book and halts trading, and the gateways refuse orders with the reason (R-0117). 10 seconds, from the environment's shared value, so that both instances agree. See [Sequencer](sequencer.md#sequencer_absence) |
| `[recovery] orders_held_at_most_seconds` | The longest orders are held while no matching engine leads: after it, the gateways are told to refuse new orders until one leads. 5 seconds, from the environment's shared value |
| `[catch_up] send_every_report` | Whether a matching engine catching up is told to send every report again, rather than only the reports of commands after the last one the WAL holds every report of: false. True only in the check of `ha_test.py` that runs both engines on a copy of a scenario's WAL and compares every report with a replay. See [far_back_catch_up.md](../availability/far_back_catch_up.md) |
| `[metrics]` | The Prometheus endpoint, and the bucket bounds for the log write time and the order path histograms |
| `[reactor]`, `[logging]`, `[event_queue_pool]`, `[command_queue_pool]` | CPU pinning and waiting, log levels, and the pools the reactor's queues take their entries from |

## See Also

- [Sequencer Design](sequencer.md) — what the sequencer does with commands and reports
- [WAL and High Availability](../availability/wal_and_ha.md) — the commit and replication rules, and failover
- [Architecture](../orientation/architecture.md) — the order flow and the components

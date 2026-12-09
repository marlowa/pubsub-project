# Time synchronisation {#time_synchronisation}

**In production, the wall clock of every machine the venue runs on is synchronised with PTP, the Precision Time
Protocol (IEEE 1588).** The venue relies on this and does not implement PTP itself. The site provides it: a
grandmaster clock disciplined by GPS, network cards that timestamp packets in hardware, and switches that act as
boundary or transparent clocks. That is standard infrastructure at an exchange. On a correctly built local network PTP
keeps the machines' clocks within about a microsecond of one another. NTP, the Network Time Protocol, is accurate only
to milliseconds, and is not enough. The requirement is stated as R-0193 in the book's operations chapter, under "Host
and configuration prerequisites".

This is a fact about the host, like the [filesystem](filesystem_requirements.md) and
[locked memory](locked_memory_requirement.md) requirements: the venue depends on it, no configuration file the venue's
processes read can provide it, and nothing in the venue can make up for its absence.

## What it makes true

One fact, synchronised wall clocks, is what several separate things depend on.

- **Timestamps taken on different machines can be compared.** `TransactTime` on an execution report and the time the
  sequencer stamps on each record of the write-ahead log (WAL) are each taken from the wall clock of the machine that
  wrote them. An auditor expects two such times, taken on two machines, to say which came first.
- **Measurements from different processes can be compared.** A Prometheus sample or histogram is recorded by one
  process on one machine. `order_path_elapsed_nanoseconds` goes further: the gateway stamps the time it read an order,
  and the sequencer and the matching engine, on other machines, subtract that stamp from their own wall clocks. Such a
  figure is only as accurate as the agreement between the two machines' clocks ([metrics.md](metrics.md)).
- **The trading day's schedule is kept.** The leading sequencer enters each phase of the trading day when its own clock
  reaches the time recorded in the WAL (requirement R-0167, in the book's chapter on the technical event). That needs
  the sequencers' clocks to agree to well within one second, which PTP provides with a wide margin.

## What it does not affect: leases

Leases do not read the wall clock. Each machine measures elapsed time on its own steady clock
(`std::chrono::steady_clock`), so a difference between two machines' clock readings does not move a lease
([wal_and_ha.md](../availability/wal_and_ha.md), section "Time"). What could matter is a difference in the rate at
which two clocks run, and each instance takes a lease it holds to be shorter than it is, by the drift allowance, to
cover that and the moment between a leader checking its lease and what it then sends leaving the machine
([majority_leases.md](../availability/majority_leases.md), section 9).

PTP keeps the difference in rate to microseconds. The allowance in the environment files,
`lease_drift_allowance_milliseconds` in `[shared]`, is 250 milliseconds: far larger, on purpose. Development and test
machines are not promised PTP, and there the allowance is what the lease rules rely on.

## What is not yet watched

Nothing checks that the machines' clocks stay synchronised. A check for an operations team's monitoring system, that
each machine's offset from the grandmaster stays well inside the drift allowance, is an open item on the
[roadmap](../roadmap.md), under "Operational monitoring of PTP, leases and the arbiters". It does not exist yet.

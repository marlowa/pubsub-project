# Operations

Running the venue, watching it, and securing it.

- **[filesystem_requirements.md](filesystem_requirements.md) — the filesystem holding the write-ahead logs and the small synced state files must be mounted `lazytime`, and the matching engines' open-order regions must be on a different filesystem. Without the first, the sequencer stalls for hundreds of milliseconds; without the second, leases run out at startup. Read this before deploying to a new machine.**
- **[locked_memory_requirement.md](locked_memory_requirement.md) — the user the venue runs as must be allowed to lock as much memory as each matching engine needs for its order book and the reports it keeps while following, about 65 GB in production, or the engine refuses to start. Read this before deploying to a new machine.**
- **[time_synchronisation.md](time_synchronisation.md) — in production every venue machine's wall clock must be synchronised with PTP (IEEE 1588), provided by the site. Timestamps and measurements taken on different machines, and the trading day's schedule, are only correct if it is; leases do not depend on it. Read this before deploying to a new machine.**
- [metrics.md](metrics.md) — The Prometheus endpoint, what is exported, and why metrics stay out of the control plane
- [order_activity_recorder.md](order_activity_recorder.md) — Running the order activity recorder: what it needs, switching it on, checking it, its alarms and what to do about each, restarting it, and completing a day's record from the archive
- [schema_registry.md](schema_registry.md) — Installing and running Apicurio, the schema registry the order activity recorder needs: its settings, users and certificates, checking it, restoring it from an export, and upgrading it
- [secure_comms.md](secure_comms.md) — TLS and SCRAM
- [trading_day_load.md](trading_day_load.md) — The compressed trading-day profile, and what a passing run does and does not prove
- [latency_findings.md](latency_findings.md) — What is established about this venue's latency, what measurement has ruled out, and what is still unexplained. Read it before changing a machine setting in the hope of a faster venue

---

Back to the [documentation contents](../README.md).

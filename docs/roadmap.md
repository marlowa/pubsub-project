# Roadmap

## Slices

Each slice leaves the system in a working state. Slices 1–8 and 10 are complete.

| # | Description | Status |
|---|-------------|--------|
| 1 | Add seqNo to `EventMessage` and wire format | ✓ Done |
| 2 | In-memory WAL | ✓ Done |
| 3 | mmap'd WAL on disk, single-host, no fsync | ✓ Done |
| 4 | Snapshot (single, no rolling) | ✓ Done |
| 5 | Move FixSession ↔ ClOrdID mapping into sequencer state | ✓ Done |
| 6 | Single-host failover infrastructure (leader-follower state machine) | ✓ Done |
| 7 | Network WAL replication (leader streams records; follower acks; ER gated on ack) | ✓ Done |
| 8 | Arbiter implementation — replaces file-based fencing with real lease+epoch arbiter; PSA+witness topology | ✓ Done |
| 9 | Dual snapshots, snapshot validation, operational polish | Not started |
| 10 | WAL multi-subscriber generalisation + the matching engine publisher (`MatchingEnginePublisher`); topic pub/sub over the WAL | ✓ Done |
| 11 | The order activity recorder (OAR) — a topic subscriber to the matching engine publisher; Kafka/Pulsar publisher | Built for Kafka, and run by the development environment: [order_activity_recorder.md](venue/order_activity_recorder.md); [oar_build_plan.md](pubsub/oar_build_plan.md) lists the steps |
| 12+ | Market data; seamless matching engine failover; a disaster recovery site; multi-instrument scaling | Forward-looking, not yet planned |

The matching engine already runs as a pair: both engines apply every command from the sequencer's log,
leadership is by majority lease, and a new leader catches up over the last few records before it acts
and keeps every resting order ([both engines apply the WAL](availability/both_engines_apply_the_wal.md)). The venue has two gateways, FIX
and binary, each run as two instances; that is not the pool of gateways of slice 12+.

See [WAL and High Availability](availability/wal_and_ha.md) for the full design behind slices 1–11.

---

## Outstanding Items

Near-term tasks not tied to a specific slice.

### Priority order, agreed 2026-08-23

Set after reading the bug list and this roadmap together. The ordering is by what each item
costs while it is left alone, not by how interesting it is or how long it would take.

**1. The FIX session layer, taken as one piece.** Inbound sequence-number validation, inbound
`PossDupFlag`, `EndSeqNo` on a ResendRequest, and the gap tests that are missing. Four entries
in the bug list, one piece of work: they share the same per-session state and the same test
harness, and splitting them means touching the same code four times.

It goes first because it is the only open item where the venue can lose a member's order
without either side noticing. A member sends an order, the connection drops before it arrives,
the member reconnects and carries on numbering; nothing compares the number it receives against
the number it expected, so the missing order is never asked for. See
`docs/fix/sequence_numbers_and_gaps.md` for what the protocol requires and where this
venue departs from it.

The objection to doing it is that the order gateway is a sample application rather than a
product, and session-layer conformance sounds like polish on a shell. **That is the argument
for doing it.** The inbound counter has to survive a gateway failover, because the sequence
series belongs to the session and not to the connection. That is a framework question -- which
session state migrates on promotion, and by what mechanism -- and the venue currently answers
it for the outbound counter and for nothing else. Fleshing out the FIX layer is how the
framework question gets answered, and the answer is not specific to FIX.

**The extension point already exists, and is the most useful fact for whoever picks this up.**
The session's sequence state does not live in the gateway: the sequencer holds it and hands it
to whichever gateway binds the session, over `SessionUnbound` (121), `SessionBoundAck` (122)
and `SessionSequenceUpdate` (126) in `leader_follower.dsl`. That is how the outbound number
already survives a promotion, and it is the mechanism an inbound number would use unchanged.

The DSL says so itself, at the `outbound_seq_num` field of `SessionUnbound`:

> Only the outbound number is carried. The gateway does not track what the member sends it --
> there is no inbound gap detection to hold a number for -- so a field for it would be one
> nothing populates. When that is built, it belongs here beside this one.

So the framework question this work answers has in fact been answered; what is missing is the
field and the checking behind it. There is no wire-compatibility constraint before 1.0.0, so
adding a field to those three PDUs costs nothing beyond regenerating them. That makes this a
smaller piece of work than its position at the top of this list suggests -- it leads on what it
costs to leave alone, not on how long it takes.

Start with the three cheap tests: that `PossDupFlag` is set inside the requested gap and not
beyond it, that `OrigSendingTime` is present on every resent message, and that the terminating
gap-fill leaves the member expecting the number the venue will send next.

**Started 2026-08-27, and starting there was right for a reason worth keeping.** The three tests
are written, along with four more, and `EndSeqNo` is honoured: BUG-0037 and BUG-0039 are closed.
The advice above was wrong on one point -- the `resend_recovery` scenario produced no such bytes,
because nothing in an ordinary reconnect creates a gap, and the scenario had to be made to
manufacture one before any of the three had anything to run against.

What that turned up was **BUG-0051**, and then two siblings of it. The venue replayed by rewinding
its outbound sequence number and filling the range with reports, and the range holds messages the
WAL knows nothing about, so a number went out twice -- after a resend that reported success and
that every message-level assertion passed over. BUG-0053: a bounded resend was answered with the
most recent reports rather than the ones asked for. BUG-0052: the truncation warning fired on every
healthy resend.

**All three are fixed**, by [Resend provenance](availability/resend_provenance.md), built the same
day. They came from one missing fact: the venue has no outbound message store, deliberately, and
the trade was made for gateway HA -- but that store was doing two jobs and only one of them was
replaced by the WAL. It now records which outbound number each report went out on, in the session
state that already carries a member's numbering between gateway instances, so the record outlives
the gateway that made it. Scenarios 22, 23 and 40 each failed on this until it was built and now
pass; on a failover the surviving instance replays a thousand real reports for a session it never
served, where before it filled the range with whatever came back.

**Inbound validation, the half this item leads on, is done -- 2026-08-28, BUG-0038 closed.** The
venue checks every inbound `MsgSeqNum`, asks for what is missing, discards a marked retransmission,
ends a session whose numbering has gone backwards, and bounds how long it waits before giving up.
Designed first in [Inbound sequence checking](fix/inbound_sequence_checking.md).

**So item 1 is complete**, and the framework question it was chosen to answer has been answered in
the doing: which session state migrates on promotion, and by what mechanism. The inbound counter
travels on the same three PDUs the outbound one already used -- and is resumed in the opposite
direction, which is the part worth carrying to whatever migrates next.

What it cost is worth recording alongside what it fixed. Four defects were found while building it,
none in the original scope and all by running rather than reasoning: BUG-0055, BUG-0056, BUG-0057
and BUG-0058. That ratio is the argument for the bug list as a way of working, not against it.

**2. The order book grows without bound, and the venue does not say so.** Two bug list entries
with one cause: nothing fills orders, so an order rests until it is cancelled and roughly nine
in ten never are. Measured on 2026-08-23: 8.6 million resting orders, a single table allocation
of 9.5 GiB, 8.0 GB resident, growing dead-linearly with no plateau after 84 minutes. A longer
run ends in the OOM killer, which has happened before at 9.9 GB.

Real matching is a large piece of work and is not what this asks for. Bounding the book,
rejecting past the bound, and saying so is not large, and the gauges to drive it were added on
2026-08-23.

**3. The idle-connection reaper tears down the pre-warmed failover link.** Availability quietly
reduced, and only observable during a failover, which is when it is too late to notice.

**4. Instruments that report something other than what happened.** The order-accounting check
that reports "could not measure" as "orders were lost"; `cmake --install` re-laying
configuration templates unexpanded; `deploy.py` ignoring a changed environment file. None of
these break the venue. All of them cost time by sending someone to look in the wrong place.

**5. Everything else** -- the lint gate, the Doxygen
`\ref` handling, the five-second logon delay. Worth doing, cheap to do, and nothing depends on
when.

### Active / Next

- **CPU core layout: declared allocation and background by default** — **DONE.** Design agreed
  2026-07-27, ranks and reserve settled and the whole design implemented and live-verified
  2026-07-28.  
  Raised 2026-07-26 while planning item 16. The Prometheus endpoint's civetweb thread must not run
  on any pinned core, and the CPU registry cannot answer that reliably: it records what has claimed
  so far, and no process knows when machine-wide claiming has finished, so a component that starts
  early computes a mask that silently permits cores pinned moments later. The same root cause —
  greedy, start-order-dependent claiming — is why both gateways landed on E-cores under full HA and
  on P-cores under `--no-ha`, which would make the FIX-versus-binary comparison measure core type
  rather than protocol.  
  The agreed design is in
  [CPU Core Layout](framework/cpu_pinning_anti_affinity.md). In outline: a per-machine manifest in the
  environment TOML declares which components run on each host; a machine-invariant `hot_path_rank`
  per component declares the order in which entitlement to a good core is surrendered, with whole
  rank groups admitted atomically so the two gateways can never be split; `deploy.py` runs on the
  target host, reads the real topology and resolves rank to core ids, so the same declaration works
  on a 32-core workstation, a 20-core work machine and a small VM. At runtime every process starts
  masked to the background pool — applied by a `deploy.py`-generated wrapper script, which also
  covers the JVM components and doubles as a `perf` / `valgrind` interposition point — and the
  Reactor explicitly promotes only the threads that earn hot-path cores. Forgetting a thread becomes
  harmless, and the anti-affinity requirement dissolves rather than being solved.  
  All three points originally flagged as proposals were ratified and built: the binary reports its
  hot-path thread count through `--hot-path-thread-count`, `CpuRegistry` is now a record and
  cross-installation collision detector rather than an allocator, and one machine-wide layout file
  (`run/cpu_layout.toml`) carries both tiers.  
  Verified on the 32-core workstation: every ranked component landed on the cores it was allocated,
  `matching_engine_secondary` was demoted at rank 5 with its reason logged, and both JVMs —
  `fix_test_client` included — start masked to the background tier. `cpu_audit.py` checks every
  running thread's real mask from `/proc` against the layout and exits non-zero on a mismatch, so a
  performance run can be gated on it.  
  **This unblocks item 16.** The civetweb thread now needs no anti-affinity calculation of its own:
  it is background by default like every other unpinned thread, which is what the requirement was
  asking for all along.

- **Prometheus metrics** (item 16).  
  Continuous observability, so latency analysis stops being log archaeology. This is now the
  head of the queue for a second reason: it is the prerequisite for a meaningful FIX-versus-binary
  gateway comparison, and gateway performance work is paused until it lands. A day spent comparing
  the two gateways by profiling and log timestamps produced one solid number and three things that
  could not be concluded; the metrics that would settle each of them are specified in the summary's
  item 16 note dated 2026-07-26.  
  Priority metrics: `order_latency_ns` histogram by phase (`gw_nos_received`, `seq_wal_roundtrip`, `me_roundtrip`, `gw_er_sent`); `seq_pending_er_count` gauge; `seq_wal_replication_lag_records` gauge; `seq_sequence_number` counter; queue depth gauges per `ApplicationThread`.  
  For the gateway comparison specifically: `gw_ingress_ns` and `gw_egress_ns` histograms on both
  gateways with a `gateway` label and **identical bucket boundaries**, `gw_decode_ns`/`gw_encode_ns`
  on the FIX gateway only, `gw_sessions_active` gauge (latency is meaningless without the session
  count that produced it), and `gw_orders_received_total`/`gw_reports_sent_total` counters. Both
  gateways must be instrumented at the same points and to the same depth — the first comparison was
  dominated by one gateway logging more than the other, and metrics can reproduce that mistake
  exactly.  
  Hot-path instrumentation: `std::atomic` increments only — no locks, no allocation. Dedicated metrics-serving thread on a non-hot CPU, excluded from the hot-path CPU registry.

- **Gateway availability, fairness and identity** — what remains of it. The gateways' high
  availability is built and described in [Gateway High Availability](availability/gateway_ha.md).
  Decided and not built: a comp id may hold a session only once venue-wide. Enforcing it needs the
  sequencer as the one authority every gateway asks, so it is a change to the protocol between the
  gateways and the sequencers. The sequencer
  already logs when a session identity binds while it is bound elsewhere.

- **Framework-level replay** — raised 2026-08-06 as a conversation, not a task. Notes toward a
  design in [Replay](durability/replay.md), written up 2026-08-08 so the conclusions are not
  rediscovered. In short: decide between *state reconstruction* (largely already working, and the
  remaining work is access rather than determinism) and *faithful re-execution* (hard, probably not
  worth it). The framework is well placed for the first — the clock is injected, the matching
  engine is told the time rather than reading it, and the sequencer resolves ordering before the WAL
  is written, so replay never has to reproduce thread interleaving. Timers are handled by replaying
  their *consequences* through the sequencer rather than the timers themselves. Two traps are
  recorded there, including one audit to do before building anything.

- **Transport encryption on the binary order gateway and the internal PDU paths** — undecided, awaiting
  a security specialist. The binary order gateway authenticates with SCRAM but has no TLS listener, so
  it is not equivalent to the FIX gateway on this point. The wider question is whether order-flow
  PDUs need encrypting on the internal hops too (gateway to sequencer, sequencer to ME, WAL
  replication, topic streams — all plain TCP today), which pulls against the latency work above.
  Nothing to be built until the question is settled.

### Deferred

- **A two-tier order record, so fields stop going missing from `OrderEntry` one at a time** (matching engine).  
  Raised 2026-08-07 by commit `557b185`, which fixed a GoodTillDate order being acknowledged with no
  expiry on it and named this as the cause. Recorded here 2026-08-23 because until now it existed only
  in that commit message, which is not where anyone would look for it.  
  `OrderEntry` is a hand-written struct holding what the matching engine's own logic touches, rather
  than what the venue has to be able to say about an order. Anything the engine does not itself act on
  is simply absent, so each feature that needs a field discovers its absence separately and adds it.
  That has now happened twice: `TimeInForce` was added when cancel-on-disconnect needed it, and
  `ExpireTime` when reporting the terms back to the member needed it. Neither was an oversight; the
  structure guarantees it recurs.  
  The failure is quiet in a way that matters. A missing field costs nothing until something has to
  report on an order long after the NewOrderSingle has gone.  
  The shape of the fix is to separate the two things the struct is currently doing at once: the fields
  the engine matches on, and the full record of what the member sent and is entitled to be told. The
  second tier is written once at acceptance and echoed thereafter, so a new reportable field does not
  need the engine to care about it. **Not yet designed** -- the tiers, where replication draws the
  line, and what it costs per resting order all need settling before any code moves, and the book is
  the venue's largest structure, so a per-order size increase is not free. Deferred rather than active:
  nothing is broken today, but the next missing field is a matter of time.

- **Adopt Conan for C++ dependency management** (build tooling).  
  Replace the current `THIRDPARTY_DIR` + `*_VERSION` env-var scheme with a Conan `conanfile.py` pinning the C++ third-party deps (fmt, quill, argparse, tsl-robin-map, googletest — all in ConanCenter) plus a gcc / `cppstd=17` profile. Low-churn fit: the build already uses config-mode `find_package(<pkg> CONFIG)`, so Conan's `CMakeDeps` / `CMakeToolchain` generators slot in with minimal `CMakeLists` change. Conan is pip-installable, so no root needed on RHEL8. **Must be designed first:** the Docker build is deliberately offline/air-gapped (deps prebuilt, liquibase copied from host), whereas Conan defaults to fetching from ConanCenter — so it needs a local Conan remote or a pre-seeded cache baked into the image. Approach when picked up: spike on a branch, validate the offline path in the Rocky 8 container. Deferred for now — the current env-var scheme works; not urgent.

### Completed since this list was last revised

Kept as a record of what the "Active / Next" and "Deferred" lists used to hold. The full
account of each is in <a href="history/framework_notebook.md">framework_notebook.md</a> under the same item number.

- **Gateway high availability** (gateways) -- built 2026-08-05 and 2026-08-06. Two instances of each
  gateway protocol, any of which a member may log on to, sessions identified by comp id and
  protocol so that a member's orders and reports follow it to a new connection, FIX numbering kept
  across a reconnect, missed execution reports sent again on request, and cancel-on-disconnect per
  comp id with a grace period. Described in [Gateway High Availability](availability/gateway_ha.md).

- **Find out why a first-time reader concludes the arbiter is unfinished** (documentation) -- done
  2026-10-03. `docs/framework/summary.md` mixed the description of the framework with plans,
  numbered work items and session notes, among them "Arbiter full implementation (slice 8)" in a list
  of work not yet done. The plans, work items and notes are now in
  <a href="history/framework_notebook.md">framework_notebook.md</a>, which says it is not maintained, and the
  summary describes the code as it is.

- **Check the high availability design with TLA+** (high availability) -- done 2026-09-27.
  The design the code implements, in which an instance leads only while a majority of three voters
  grants it a lease, is specified in two TLA+ descriptions and checked with the model checker TLC.
  `MajorityLeaseHA.tla` describes the leases, for a pair of component instances and for the pair of
  arbiters. `FollowerBehindHA.tla` describes rule 11, which keeps an instance whose WAL lacks commands
  the matching engine has acted on from taking the lead. The results are in
  [findings.md](availability/tla/findings.md), the design in
  [majority_leases.md](availability/majority_leases.md), and the functional specification states
  the checking and its requirement (R-0145) in the high availability chapter. The install step
  reruns every recorded counterexample of both descriptions and writes a page that steps through
  them; see [building.md](orientation/building.md#tla_pages). The configurations in which the
  properties must hold are not rerun by the build ([BUG-0311](bug_list.md#bug_0311)).

- **Pub/sub WAL** (item 7) — done as slice 10. Topic-based fan-out over the WAL, streamed and
  socket-paced, with replay from a cursor. See [Pub/Sub](pubsub/pubsub.md). The MEP is the
  reference publisher, `topic_probe` the reference subscriber, and OAR (slice 11) is the next
  consumer to build on it. This also removes the rendezvous problem that the connection-retry
  workaround exists to paper over.

- **WAL replication jitter — Option B fix** (item 11) — done 2026-07-03.
  `ApplicationThread::prioritise_data_over_timers()` (virtual, default `false`) makes the drain
  loop buffer `Timer` events until all non-timer events in the cycle are exhausted;
  `SequencerThread` overrides it to `true`, so a heartbeat or snapshot timer can no longer add
  latency ahead of a `WalAck` that arrived in the same `epoll_wait` wakeup. FIFO ordering is
  unchanged for every other subclass. The unit test proves the ordering guarantee; the magnitude
  of the tail improvement needs `seq_wal_roundtrip` from item 16 to quantify.

- **cpu_registry_shm_path configurable from TOML** (item 12) — done 2026-07-03. Present in every
  application configuration struct and loader, and in every application and environment TOML.

- **FixCapture: replace mutex/vector with SPSC lock-free queue** (item 13) — done. `FixCapture`
  packs records straight into a pre-allocated ring (`ring_bytes`, default 64 MB) with
  cache-line-aligned `write_offset_`/`read_offset_` atomics and a sentinel record for wrap-around.
  No mutex and no per-record allocation. A contiguous ring beat `LockFreeMessageQueue` plus a pool
  allocator here because it removes per-record node allocation entirely.

- **fix-test-client: idempotent ClOrdID (`fix.uniqueId()`)** (item 14) — done 2026-07-03.
  `FixHelper.uniqueId()` returns `currentTimeMillis() + "-" + counter.getAndIncrement()` over a
  never-reset `AtomicLong`. `example.groovy` and `buys_sells_and_cancels.groovy` both use it, so
  both are safely re-runnable.

- **fix-test-client smoke test** (item 15) — done 2026-07-05. `fix_client_smoke_test.py`
  (stdlib only) drives the REST/Groovy API: NOS burst, cancels, then a heavy idempotent loop,
  and validates sent-versus-acked from the script output because the blotter records inbound ERs
  only. Verified live at 128 orders plus 3 cancels.

- **Burst test with WAL replication active** (item 17) — done 2026-07-05.
  `fix_client_burst_test.py` submits N orders with `ha_enabled = true`, waits for every New ER,
  and scans the sequencer log delta for WAL-path distress. Verified at 50,000 orders,
  ~34,500 orders/s, zero drops, no slab or pool exhaustion — `pending_er_` and the WAL TCP
  channel absorbed the burst. A 1M-order run via `perf_run.py`'s multi-client driver also passed.

- **Doxygen navigation layer — clickable architecture maps** (item 18) — done 2026-07-05.
  `docs/architecture.dot` carries `URL="\ref <page-label>"` on each component node and is embedded
  via `\dotfile` in `docs/architecture_map.dox`, giving a clickable image map that links straight
  to the existing markdown docs — no per-component stub pages needed. `doxygen Doxyfile` builds
  clean under `WARN_AS_ERROR = FAIL_ON_WARNINGS`.

- **Matching Engine HA wiring** (item 19) — done 2026-07-05. Role config and a second instance,
  `BookUpdate` replication, arbiter-mediated promotion keyed by `(component-group, instance_id)`,
  and WAL reconciliation before cancel-on-failover. `ha_test.py` scenario 16 passes, as does a run
  with 15,000 orders WAL-committed during the failover gap and all replayed to the promoted ME.

### Known Issues

Moved to **[Bug List](bug_list.md)**, which records for each defect the date it was found and how
it was found. Keeping defects here mixed them with planned work, and one of them was overlooked for
four days as a result.

---

## Decision Log

Key architectural decisions and the reasoning behind them.

### Decided

Each entry is a decision. Where what it describes is not built, the entry says so.

- **Per-component HA, no central broker.** Each component that needs a single writer -- the
  sequencer, the matching engine, the matching engine publisher and the arbiters -- runs as a pair of
  instances with its own replication and its own decision about which instance leads. The
  authentication service runs two instances that both serve, and each gateway protocol has two
  instances to which each member is provisioned. Components share framework-level building blocks
  (the write-ahead log, `PairLeaseAgent` and the lease rules) but compose them independently. See
  [WAL and High Availability](availability/wal_and_ha.md).

- **Leadership by majority lease.** An instance leads only while a majority of three voters grants it a lease: itself, its peer, and a third voter that never leads, which is the active arbiter for a component pair and the witness for the arbiters. A lease runs for a fixed period and is renewed; a leader whose lease runs out stops acting. Every leadership generation has an epoch. See [majority_leases.md](availability/majority_leases.md).

- **Arbiter is itself HA — PSA+witness topology.** Two full arbiter instances plus one witness in a failure-independent location. Three votes; majority is two. Three machines is the structural minimum and stays at three. The arbiters decide which of them is active by the same majority lease as every other pair, with the witness as the third voter, implemented by hand rather than with a consensus library.

- **Write-ahead log format.** Segmented, memory-mapped, one writer. Each entry is a 24-byte header
  (`magic`, `payload_size`, `record_id`, and eight reserved bytes), the payload, and a CRC-32C of
  header and payload. Replay reads each segment from the start and stops at the first entry that
  fails its checks. If nothing valid follows it, that is the unfinished last entry a crash leaves.
  If a valid entry follows it, the log is damaged in the middle, and the reader refuses to go on,
  naming the file and the byte, so the component stops ([BUG-0106](bug_list.md#bug_0106), fixed).

- **No `fsync` on the write-ahead log.** Nothing in the venue calls `fsync` or `msync` on the log:
  the operating system writes the mapped pages back to disk in its own time. Durability across a
  machine failure comes from replication to the other machine, not from the disk.

- **Two-tier commit.** An order is appended to the leader's own log before it is sent to the
  matching engine, and a member's report is forwarded only once the follower has acknowledged the
  order's record. [change_of_sequencer_leader.md](availability/change_of_sequencer_leader.md)
  proposes sending an order to the engine only once the follower holds it; that is under review.

- **Epochs travel on the lease messages and on the matching engine's announcement of its role.** A receiver refuses a lease request or an announcement at an epoch lower than one it has already seen. Order-path messages do not carry an epoch; an instance that is not leading forwards nothing and acts on nothing, which is what keeps a stale leader off the order path.

- **A promoted matching engine keeps every open order.** The follower applies every command from the
  leading sequencer's log as it follows it, and on promotion catches up over the last few records, so
  its book is the one the members were told of. An engine whose open-order region cannot be used
  rebuilds its book from the WAL, which reaches the first command of the day.

- **Integer prices and quantities, once the venue matches.** Prices and quantities are to be held
  as integers scaled by a constant, so that replay and comparison between instances cannot be
  affected by floating-point rounding. Not built: the venue does not match buyers with sellers, and
  holds each price and quantity as the decimal text the member sent.

- **Halt rather than guess.** Where the venue cannot establish what it holds, it stops and says
  so rather than carry on with a guess. A matching engine sent a WAL that does not reach the first
  command of the day stops, no instance leads without a majority of voters, and a sequencer whose
  write-ahead log is damaged in the middle stops rather than read past the damage ([BUG-0106](bug_list.md#bug_0106)).

- **PTP (IEEE 1588), not NTP** for cross-machine clock synchronisation, provided by the site; see
  [time_synchronisation.md](operations/time_synchronisation.md).

- **`CLOCK_MONOTONIC` for local interval measurement.** `CLOCK_MONOTONIC_RAW` was considered and rejected: unaffected by NTP/PTP slewing is a disadvantage for interval timers on long-running processes.

- **The time of day is injected.** A component that reads the time of day takes a `WallClock` as a
  constructor parameter, so that a test can set it and a replay can reproduce it. Intervals are
  measured with the monotonic clocks `HighResolutionClock` and `MillisecondClock`.

- **Two distinct timer mechanisms.** Operating-system timers (`timerfd`) for the venue's own
  housekeeping -- idle timeouts, connect retries, lease renewals, the FIX logon timeout -- which
  nothing in matching can observe. Timers for events the matching engine must reproduce on replay,
  such as good-till-date expiry and the end of an auction, are to travel through the sequencer's log.
  The second kind is not built: the engine records a good-till-date order's expiry time and reports
  it, and nothing expires the order.

- **Prometheus for statistics, outside the control plane.** Each process serves its own metrics
  over HTTP for Prometheus to scrape, on a port set in its configuration. Prometheus is optional, so
  nothing in the venue's operation depends on it.

- **WAL-follower pattern for a single downstream consumer** (e.g. a Kafka publisher). The consumer opens a connection to the sequencer leader with a position cursor and receives WAL records from cursor onward, reusing the existing replication primitive. For multi-subscriber fan-out with replay, the framework now provides the [topic pub/sub primitive](pubsub/pubsub.md) (slice 10) instead; the two coexist and are chosen per consumer.

- **Messages kept for each member.** A recovery service keeps, for each comp id, the most recent
  application messages sent to that comp id during the current trading day, up to one count that
  applies to every comp id, in storage allocated at the start of the day. A resend request for
  anything older is answered with a FIX gap fill, and nothing from an earlier trading day can be
  asked for. This is R-0008, and it is the practice of the London Stock Exchange and Turquoise,
  chosen because members already know how to work with it. Because the count is in messages, the
  busiest member gets the shortest window in time. Giving each comp id its own count, with a
  default, would size the store by what each member does and spare the busiest members a window of
  seconds, but no other exchange is known to do it, and it is not followed for that reason. The
  count is 100,000 messages. The recovery service is not built
  ([BUG-0113](bug_list.md#bug_0113)); the measurement and arithmetic behind the count are in
  [BUG-0048](bug_list.md#bug_0048).

- **The write-ahead log is never trimmed.** Decided by Andrew on 25 December 2026. The sequencer's
  WAL is kept whole for the whole trading day: no segment is deleted, reclaimed or truncated while the
  venue runs, and `Wal::truncate_below` is not used by the venue. The WAL is the venue's record of the
  day, not only a way to recover: it is archived at the end of the day, a past day is replayed from it,
  and `wal_replay_check` replays the whole of it. It is also what a matching engine rebuilds its book
  from when its saved open orders cannot be read, so trimming it would turn that failure, which a full
  replay recovers from, into one that halts the venue. The disk is therefore sized to hold a day's WAL:
  measured at about 1,566 bytes per order, which is about 63 GB for one sequencer's WAL in a day of 40
  million orders and 125 GB on a machine running both sequencers. A disk too small for that cannot be made to
  work by software, so the remedy is a larger disk, documented and checked at start-up. If disk ever
  became short, complete segments would be moved to other storage after a verified copy, never deleted.

### Leaning

- **High availability building blocks shared by every component.** The write-ahead log is in the
  framework, and `PairLeaseAgent` and the lease rules are shared by every pair from
  `applications/fix_common`. The leaning is to move what is still written separately in each
  component, such as how a follower is brought up to date, into shared building blocks too.

- **Quill backtrace logging** — when an `Error` or `Critical` record fires, a ring of recent diagnostic context is also flushed. Quill v11 supports this directly. Planned when convenient.

### Open

- **How fast a sequencer failover should be.** A follower takes the lead once the old leader's lease
  has run out, so the lease period sets the failover time. The period, the renewal interval and the
  drift allowance are set in the environment file (`[lease]`: 3,000, 1,000 and 250 milliseconds in
  development), and a change of leader took 2.6 to 4.2 seconds in the measured runs. How short to make
  them is undecided: a shorter lease means a faster failover and less tolerance of a slow machine.

- **Which side opens the connections between gateways and sequencers.** Each gateway opens the
  connection on which it sends commands to a sequencer, and each sequencer opens the connection on
  which it sends reports to a gateway, so each sequencer must be configured with every gateway's
  address. Having the gateways open both connections is more conventional and would make adding a
  gateway a change to that gateway alone. Open until a deployment with more gateways forces the
  choice.

- **Disaster recovery to a second site.** Real venues publish a third connection point at a second site, for
  members to use when the main site is lost. It works under different rules from the gateway instances at the main
  site: typically the session's sequence numbers start again at the start of the day, and orders in flight are not
  carried over. So it must never be built as a third gateway instance that members may log on to: that would claim a
  continuity it cannot deliver, discovered at the moment it is needed. Not designed, and deliberately left until the
  venue at one site is complete.

- **Market data integration mechanism.** Depends on requirements from the downstream market data consumer. Possibilities: another WAL follower, topic-based pubsub, or bespoke mechanism. Under investigation.

- **Long-term retention and archival of audit records.** How long the write-ahead log, the matching
  engine's records and the published activity must be kept, which depends on the regulation of the
  place the venue runs, and therefore how segments are archived, copied off the machine, protected
  against tampering and restored without the live system. Not core framework code, but the log's
  segment format must allow it. The log itself is never trimmed during the day (see "The write-ahead
  log is never trimmed" under Decided). Needed before any production deployment.

- **Operational monitoring of PTP, leases and the arbiters.** Checks for an operations team's
  monitoring system: whether the machines' clocks are synchronised within the drift allowance the
  leases assume, whether each pair has a leader holding a current lease, and whether both arbiters
  and the witness are reachable. The lease and epoch state now exists to monitor. Needed before any
  deployment beyond the test setup.

- **DR site topology.** Second site, cross-site replication, separate arbiter pair. Out of scope until main-site design is implemented.

- **Multi-instrument scaling.** Single sequencer vs sharded vs per-instrument. Out of scope until single-instrument is operationally proven.

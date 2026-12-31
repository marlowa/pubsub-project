# Metrics and Prometheus {#metrics}

How this project exposes measurements, and the decisions behind the shape of it.

> **Status: in use.** `MetricKey`, the recording handles, the `Exposer` and the configuration below are all built. Metrics are
> enabled in `dev.toml`, and so in `prod.toml`, `preprod.toml` and `test-1.toml`, which take the setting from it. Every
> component with metrics enabled exposes the reactor's own series. The sequencer, the matching
> engine and both order gateways also name a `metrics_scope`, so their application threads
> expose per-thread series and the metrics specific to each; the other components leave the
> scope empty. "Instrumentation" below describes each metric. Items under **Open** are
> undecided.

---

## Why pull, and why prometheus-cpp

Prometheus scrapes; it is not sent to. Each process therefore runs a small HTTP listener
that renders its current metrics on demand. This suits every component here, because they
are all long-running processes that can be scraped in place.

The alternative in the same library is the *pushgateway* client, which exists for jobs too
short-lived to be scraped before they exit. Nothing here is like that, so the push library is
deliberately not linked: the framework links only prometheus-cpp's `core` and `pull`
libraries. `scripts/build_prometheus_cpp.sh` does build the push library, with the same options as
the installation on the development host, because those options are recorded in the installed
package configuration and every platform must match it.

The client library is **prometheus-cpp 1.3.0**, wired in as an ordinary third-party
dependency (`PROMETHEUS_VERSION`); see the top-level `CMakeLists.txt`. Not to be confused
with Prometheus itself, which is a Go server and forms no part of this build.

---

## Naming: `MetricKey`

A metric is identified by a **metric key**, written in a dotted form:

    <application>.<component>[.<scope>].<metricName>

Three tokens, or four when a scope is present. `MetricKey` parses and validates it, and
splits it into the parts Prometheus wants:

| Token    | Becomes                |
|----------|------------------------|
| first    | `application` label    |
| second   | `component` label      |
| third    | `scope` label (if any) |
| last     | the metric name        |

So `pubsub.gateway.binary.socket_latency_seconds` yields:

    socket_latency_seconds{application="pubsub", component="gateway", scope="binary"}

**The metric key is never given to Prometheus in its dotted form.** Only the parts are. This is why the
grammar can use dots freely as separators without needing to escape anything.

### Validation rules

Checked in the constructor, which throws `ConfigurationException` -- metric keys come from
configuration, so a malformed one is a deployment error rather than a programming one.
Failing at configuration-load time means the operator gets a message naming the key and
the fault, instead of a metric quietly missing from a dashboard weeks later.

- three or four tokens, no more and no fewer;
- every token is one or more of `[A-Za-z0-9_]`, so no token may be empty -- which also
  rejects a leading dot, a trailing dot and a doubled dot;
- the **metric name may not start with a digit**, because Prometheus requires metric names
  to match `[a-zA-Z_:][a-zA-Z0-9_:]*`. The other tokens become label *values*, which have no
  such restriction, so a component or scope of `5xx` is fine while a metric name of
  `5xx_total` is not.

Because the token count is capped at four, a scope containing a dot cannot be expressed --
it simply reads as too many tokens, and the error message says so. That is the intended
design: scope is one token.

Colons are excluded even though Prometheus permits them in metric names, because Prometheus
reserves them by convention for recording rules.

`MetricKeyTest.cpp` covers the grammar exhaustively, including the cases where the metric
name is stricter than the other tokens.

---

## Metric types and the on/off switch

Counters and gauges are recorded by prometheus-cpp's own types, `prometheus::Counter` and
`prometheus::Gauge`. Histograms are recorded by `SingleWriterHistogram`, the framework's own, for
the reason given under "Metric objects and locking" below. `PrometheusEndpoint::register_*`
returns a handle -- `CounterHandle`, `GaugeHandle` or `HistogramHandle` -- that holds a pointer to
that object itself (see "Recording handles" below).

That is what makes metrics switchable at one point. When metrics are disabled the endpoint
returns a handle holding a null pointer, and recording through it does nothing. No call site
needs to know whether metrics are on.

Two consequences worth knowing at call sites:

- recording makes no virtual call and no call through a function pointer. The handle's
  `observe`, `increment` and `set` test the pointer and then do the work of the metric itself,
  and for a histogram all of that is compiled into the caller. Measured on the development
  machine at `-O2`, pinned to one core, a histogram observation costs about 5.7 nanoseconds
  this way, against 6.4 through a virtual call; nearly all of it is the search of the bucket
  bounds and the two stores. A counter costs about 7.9 nanoseconds either way, almost all of it
  the atomic update inside prometheus-cpp. On a disabled metric recording costs about 0.2
  nanoseconds for a histogram and 0.5 for a counter;
- **the argument is still evaluated.** `observe(expensive())` pays for `expensive()` whether
  or not metrics are on. Where computing the value is itself costly, guard the computation
  rather than relying on the handle to do nothing.

The interfaces are named for what they are, not for Prometheus, so a second backend would
not make every call site a lie.

---

## Configuration {#configuration}

A `[metrics]` section per component:

```toml
[metrics]
enabled     = ${shared_metrics_enabled}
application = "${shared_metrics_application}"
component   = "${component_name}"
listen_host = "${<component>_metrics_listen_host}"
listen_port = ${<component>_metrics_listen_port}
```

`enabled` comes from a shared placeholder so metrics can be turned on or off venue-wide in
one edit, exactly as `reactor_cpu_pinning_reserve_cpu0` already is. It is `true` in
`dev.toml` and `false` in the other environment files. `component` is the component
*instance*, such as `fix_order_gateway_a`, which `deploy.py` fills in for each file. A
component with no `[metrics]` section at all runs with metrics off. The endpoint is
per-process, so **host and port are per component**: roughly fifteen processes run on one
host in dev and they cannot share a port.

`listen_port = 0` binds an ephemeral port. This is deliberately supported: it lets tests run
in parallel without colliding on a fixed port, and `Exposer::GetListeningPorts()` reports
what was actually bound. The endpoint should log the real port at startup -- with fifteen
scrape ports in play, reading it from the log beats deriving it from placeholder expansion.

Validation: when `enabled` is true, the host must be non-empty. When it is false both are
ignored, because a disabled endpoint should not fail on a port nobody will bind.

### Which host to bind

Dev binds `127.0.0.1`; preprod, prod and test-1 bind `0.0.0.0`. This is not an oversight in
either direction:

- `0.0.0.0` is required where Prometheus scrapes from another host, which is the normal
  production topology. `127.0.0.1` would be unreachable.
- `127.0.0.1` is right in dev, where fifteen processes on a workstation would otherwise each
  expose an unauthenticated port to the local network, and right anywhere the scrape is done
  by a local agent or sidecar.

**The endpoint is unauthenticated and unencrypted.** civetweb is built without SSL —
prometheus-cpp's default, which `build_prometheus_cpp.sh` does not change — so whatever can
reach the port gets the whole metric set -- order counts, per-component latencies, error rates, session counts. That
is commercially meaningful for a venue, not merely operational. Which interfaces it is
exposed on is therefore a security decision per environment, and it belongs with the wider
open question about encrypting internal traffic in
[Secure Communications](secure_comms.md).

---

## Threading

### The scrape threads

`Exposer` starts civetweb worker threads (two by default). These must not land on hot-path
cores.

They inherit the affinity of whichever thread creates them, and **ordering alone does not
place them correctly**, as measurement shows.

`CpuLayout` masks the whole process to the background cores and *then* pins individual
hot-path threads to their own cores. `Reactor::run()` starts the listener after that, by
which point the calling thread is itself pinned to a hot-path core, so listener threads
created from it would inherit that core. Measured without the step below, all three civetweb
threads of `fix_order_gateway_a` were on core 3, shared with that gateway's reactor thread:
precisely the core the layout exists to keep clear.

`Reactor::start_metrics_endpoint()` therefore widens its own affinity to the background
cores for the duration of the call and restores it immediately afterwards. Checked on a
running venue: the civetweb threads report `15-31` while the reactor thread stays on core 3
and the application thread on core 4.

This is also the reason **construction is separate from starting**. The caller needs a point
at which it can arrange the affinity, and the background core list is not known until the
layout has been read -- so a constructor could not do it.

Worth watching: two civetweb threads per process across fifteen processes is thirty threads
sharing the background tier. `Exposer` takes a thread count; one may well be enough.

### Metric objects and locking

- prometheus-cpp's `Counter` and `Gauge` hold a `std::atomic<double>`. In the build of
  prometheus-cpp 1.3.0 the project uses, each update is a `lock cmpxchg` loop. That is an atomic
  instruction, not a lock: it never sleeps and never makes a system call. `Counter::Increment`
  measured 7.9 ns on the development machine.
- **Histograms take no lock.** prometheus-cpp's `Histogram::Observe` locks a mutex, and the
  scrape thread locks the same mutex while it reads, so a thread recording a value during a
  scrape went to sleep in the kernel until the scrape let go. That was measured on the venue:
  under load, with Prometheus scraping every 5 seconds, the matching engine's reactor thread
  waited on that mutex twice in 40 seconds. The project therefore records histograms with
  `SingleWriterHistogram` instead.

A `SingleWriterHistogram` has exactly one thread that records into it. That thread increments a
count by reading it and writing it back with relaxed atomic loads and stores, which compile to
ordinary moves on x86-64, with no lock prefix and no fence. The scrape reads the counts with
relaxed loads and never stops the writer. Recording a value measured 3.3 ns, against 12.6 ns for
prometheus-cpp's histogram with nothing else touching it. Builds with
`PUBSUB_ITC_FW_THREAD_CHECKS` (Debug, AddressSanitizer and coverage) raise `PreconditionAssertion`
if a second thread records into one. The design, the measurements, and what a scrape can and
cannot see are in [the framework's histogram design](../framework/single_writer_histogram.md).

So **a histogram must be recorded into by one thread only**. Where two threads need to record the
same quantity, register two children of one metric, told apart by scope. The sequencer's
`wal_append_nanoseconds` does this for its two writing threads.

---

## Ownership and lifetime

The Reactor owns the endpoint. Every handle handed out by `register_*` points into the
registry the endpoint owns, so **the endpoint must outlive every holder** -- constructed
early, destroyed last.

prometheus-cpp's registry owns the counter and gauge families, and the families own their
children. A `SingleWriterHistogramRegistry` owns every histogram, grouped into families in the same
way, and is the second collectable the `Exposer` reads. Neither needs manual teardown. One
ordering rule does matter: the `Exposer` must be destroyed before both of the things it collects
from, or a scrape in flight can touch freed memory.
Declaring `exposer_` last achieves that, since members destruct in reverse declaration
order. It looks like arbitrary field ordering otherwise, so it is worth a comment.

---

## Recording handles

`register_counter`, `register_gauge` and `register_histogram` return a **`CounterHandle`,
`GaugeHandle` or `HistogramHandle` by value**, not a reference to the metric.

A handle holds one pointer: to a `prometheus::Counter`, a `prometheus::Gauge` or a
`SingleWriterHistogram`, or a null pointer when metrics are disabled. Each kind of metric has
exactly one implementation, so there is no class hierarchy and no virtual call; the handle's
recording function is defined in its header and is compiled into the caller.

Returning a reference to the metric would be the obvious shape, and it is wrong for
reasons that all bite at the call site:

- A reference member must be initialised in the constructor's initialiser list, which runs in
  member *declaration* order. A metric whose scope is built from another member then depends
  on the two being declared in the right order, and getting it wrong captures an empty string
  silently rather than failing to compile. A value member is assigned in the constructor body
  and the ordering trap disappears.
- A reference member makes its enclosing class non-assignable -- a lasting restriction to have
  acquired from the decision to count something.
- A default-constructed handle is a safe no-op, so a class can hold one unconditionally and
  register only on the paths that need it. This is what makes the opt-in scope below possible.

What handles do **not** provide is lifetime safety: the pointer dangles if the endpoint is
destroyed first, exactly as a reference would. That is acceptable because the endpoint is a
Reactor member and outlives every registrant by construction, and because no registered metric
moves as further metrics are registered: prometheus-cpp holds each counter and gauge in its
family by `std::unique_ptr`, and each histogram is allocated on its own and held by a `std::unique_ptr`.
`PrometheusEndpointTest.HandlesStayValidAsMoreMetricsAreRegistered` pins that down.

---

## Registration rules

A metric family is keyed on the metric *name* alone. Two keys sharing a name is the normal
case, not an error:

    pubsub.gateway.fix.orders_total
    pubsub.gateway.binary.orders_total

One family, two children, distinguished by their labels. That is what the labels are for.

Prometheus allows one help string per family, so a second registration of the same name with
*different* help would silently keep the first. Help text comes from code rather than
configuration, so that is a programming error, and `PrometheusEndpoint` throws
`PreconditionAssertion` naming both strings. Registering the same full key twice throws
too. Either exception stops the component, at startup or, for a registration made on the
reactor thread, out of the event loop, which is why two registrations of one name from
different places must use identical help text.

---

## Who supplies which token

A key is `<application>.<component>[.<scope>].<metricName>`, and the four tokens have quite
different origins:

| token | source |
|---|---|
| `application` | `MetricsConfiguration.application` -- process-wide configuration |
| `component` | `MetricsConfiguration.component` -- process-wide configuration |
| `scope` | the registering object |
| `metricName` | a literal at the call site |

**A caller never supplies the application or the component.** The three-argument
`register_counter(scope, metric_name, help)` composes them from configuration, which is why it
exists: framework code declares the same metric in every component, so it cannot name any one
of them and a literal key would be wrong in nearly every process.

### The scope is named separately from the thread

`ApplicationThreadConfiguration::metrics_scope` carries the scope for a thread's metrics. It is
deliberately **not** derived from the thread name:

- Thread names are chosen for people reading logs. Renaming one would silently break every
  dashboard and alert built on it.
- They are CamelCase (`SequencerThread`) where the application and component label values are
  lowercase.
- They are not always legal metric tokens. The topic probe names its thread
  `"ProbeThread-" + topic_name`, and a hyphen is not permitted -- using the thread name
  verbatim would throw `ConfigurationException` and the probe would not start.

**An empty scope means the thread registers nothing**, and its handles stay unbound so
recording is a safe no-op. That is the default, and it is what makes the feature opt-in rather
than mandatory: two threads in one process both leaving the scope empty would compose the same
key, and registering a key twice is an error. Making it opt-in means the many test processes
that construct several threads against one Reactor need no changes, while a component that
wants the metric names its threads:

```cpp
// Alongside the make_queue_config() / make_allocator_config() helpers each component
// already has. A designated initialiser at the call site would be shorter but does not
// compile: this project builds as C++17, and designated initialisers are C++20.
pubsub_itc_fw::ApplicationThreadConfiguration make_thread_config() {
    pubsub_itc_fw::ApplicationThreadConfiguration configuration;
    configuration.metrics_scope = "sequencer_thread";
    return configuration;
}
```

The alternative defaults were considered and rejected: registering unconditionally with an
empty scope breaks every multi-threaded process at startup, and defaulting to the thread id
yields `scope="3"`, which never becomes meaningful.

---

## Instrumentation

### `framework_pdu_messages_total`

The first metric, and the pattern for those that follow. `ApplicationThread` registers a
counter when its configuration names a scope, and increments it in the `EventType::FrameworkPdu`
branch of its dispatch switch, immediately before `on_framework_pdu_message`.

    framework_pdu_messages_total{application="pubsub",component="sequencer",scope="sequencer_thread"}

It counts PDUs *delivered to the application*, not PDUs parsed off the wire -- the two differ
if delivery ever drops one, and the delivered count is what an application author reasons
about.

One series per thread, never one per process. A component that grows a second thread gets a
second series automatically, with no shared counter and no contention; the process total is a
`sum()` at query time. Aggregating in the exporter would throw away the breakdown and could not
be recovered later.

### `orders_processed_total`

New orders accepted onto the book by the matching engine.

    orders_processed_total{application="pubsub",component="matching_engine_primary",scope="matching_engine_thread"}

Incremented on the one path that puts an order on the book, immediately after
`order_book_.emplace`, and deliberately not at entry to `handle_new_order_single`. That
function has three paths that must not count:

- **Reconciling**, which replays the WAL into the book without emitting an execution report. Counting it
  would make the series jump by the whole replayed backlog at each failover, and an order
  rate derived from it would show a spike that never happened.
- **Follower**, which discards order PDUs outright — the primary is authoritative.
- The **duplicate-ClOrdID rejection**, which sends a rejection execution report and books nothing.

Cancels are not counted. A cancel is a different operation on an order that already exists,
and folding the two into one number leaves neither rate readable. If cancel throughput is
wanted it gets its own counter.

### `follower_report_differences_total`

Reports a matching engine produced while following the WAL that differ from the leader's report of
the same command, or that one of the two produced and the other did not.

    follower_report_differences_total{application="pubsub",component="matching_engine_secondary",scope="matching_engine_thread"}

Zero in a healthy pair, because the two engines apply the same commands alike. The first
difference makes the follower stop asking to lead and mark its open-order region unusable, so that,
restarted, it rebuilds its book from the WAL; the count goes on rising for each later difference
([both_engines_apply_the_wal.md](../availability/both_engines_apply_the_wal.md), section 4).

### `order_round_trip_nanoseconds`

A histogram, registered by **both** order gateways, measuring from the moment a gateway took
a client's order in hand to the moment it starts sending the acknowledging ExecutionReport.

    order_round_trip_nanoseconds_bucket{application="pubsub",component="fix_order_gateway_a",scope="gateway_thread",le="250000"}
    order_round_trip_nanoseconds_bucket{application="pubsub",component="binary_order_gateway_a",scope="gateway_thread",le="250000"}

One family, told apart by the component label, exactly as the registration rules above
describe. Comparing the two protocols is therefore one query grouped by `component`, and a
third protocol would cost a label value rather than a new metric and a new dashboard panel.
The trap that comes with it: a query written without `by (component)` blends the protocols
into a number describing neither. That is true of every metric here, since all of them are
per-instance, so it is a querying habit rather than a reason to fold the protocol into the
name.

**What it excludes, and why.** It ends when the encoded execution report is handed to the reactor to send,
not when the client receives it. What happens after that — kernel, wire, client — the gateway
cannot observe, and it is not what the venue is answerable for.

**Which execution report stops the clock.** Only the one acknowledging a new order (`OrdStatus=New`).
Every execution report for an order carries the same ingress stamp, so a later `Canceled` one would
otherwise be recorded as a round trip lasting as long as the order rested on the book. A
cancel's own round trip is a different measurement of a different thing.

### `order_ingress_to_forward_nanoseconds`

A histogram, registered by **both** order gateways, measuring from the moment a gateway took
a client's order in hand to the moment it forwards that order to the sequencer.

    order_ingress_to_forward_nanoseconds_bucket{application="pubsub",component="fix_order_gateway_a",scope="gateway_thread",le="25000"}
    order_ingress_to_forward_nanoseconds_bucket{application="pubsub",component="binary_order_gateway_a",scope="gateway_thread",le="25000"}

**This is the metric that compares the two protocols, and the round trip is not.** It covers
the work that is a gateway's alone: parsing the client's bytes, validating the fields, and
building the envelope. Everything after it — sequencer, matching engine, write-ahead log,
and the whole report path back — is byte-identical work whichever gateway took the order.

Measured under load on 2026-09-19, the two gateways' round trips differed by 57us inside
900us, and their `itc_queue_latency_nanoseconds` figures by 1us. An end-to-end number is
dominated by what the protocols share, so it can show that they differ without ever showing
where, and a real improvement to FIX decoding would move it by a few per cent at most.

**It shares the round trip's time origin.** The same `gateway_ingress_ns` stamp starts both,
so the two are directly comparable: the difference between them is everything the gateway
does not control. No wire change was needed, because that stamp already existed.

**Recorded for a NewOrderSingle only**, which is the population the round trip measures, so
the two can be read against each other without correcting for message mix. A cancel the
gateway invented on a client disconnect carries no ingress stamp and is skipped, on the same
reasoning as the round trip.

**Both gateways are instrumented identically** — one shared metric name, one shared help
string, one shared set of bucket bounds from a single placeholder, and the observation made
at the same point in each: immediately before the envelope is handed to the sequencers.
Instrumenting them differently would produce a comparison of the instrumentation rather than of
the protocols.

Its bucket bounds are much lower than the round trip's and must be, since it measures a part
of what the round trip measures. Bounds chosen for the whole would put every observation in
the lowest bucket and report the same percentile whatever the truth was.

#### How the ingress time travels

The measurement starts in the gateway and ends in the gateway, but the order visits the
sequencer and the matching engine in between, so the start time has to travel with it. It
rides on the `WalRecord` envelope as `gateway_ingress_ns`, alongside the routing metadata
already there — **not** in the execution report PDU, which is DD-derived and must stay a genuine FIX50SP2
subset, so a nanosecond ingress stamp cannot be smuggled in as an invented tag.

1. The gateway stamps it when it takes the order off the client. The FIX gateway does so at
   its raw-socket read, before parsing; the binary gateway at entry to its client PDU
   dispatch, after the execution report and authentication branches. Both are the earliest point at which
   the process has the order in hand, which is what makes the two comparable.
2. The sequencer passes it to the matching engine on the order's envelope. The engine puts
   it on the envelope of every report it sends of that command, and the sequencer stamps it
   onto the execution report envelope it sends to the gateway. Nothing is kept for the order on the way:
   the time travels with the command and comes back with the report. A report that may
   repeat one already sent goes to the gateway without it.
3. The gateway subtracts it from the current time just before the send.

**The matching engine is not involved at all** — it neither reads nor forwards the stamp,
and needed no change.

Three cases deliberately produce no observation rather than a wrong one:

- **WAL replay.** A replayed order carries the ingress time of the original client read,
  minutes or hours earlier. Propagating it would put every replayed order in the overflow
  bucket and drag the venue's tail latency with it — an invented stall, reported at exactly
  the moment a failover makes people look. The sequencer drops the stamp on replay.
- **Gateway-generated cancels.** The cancels issued when a client disconnects are the
  gateway's own doing; the client has already gone, so nobody waited on them.
- **A negative delta.** After a gateway failover the two ends are stamped by different
  processes, whose clocks share no origin. Recording it would put a nonsense value into
  `_sum` and bias every average drawn from the family thereafter, which no later query can
  undo. The stamp is a wall clock rather than a steady clock for the same reason: a steady
  clock's origin is per-process and the two ends are not always the same process.

#### Bucket bounds

Configured, not fixed in code — `metrics.order_round_trip_buckets`, a TOML array of
nanoseconds. Bucket bounds that do not bracket the latencies actually being served are worse
than no histogram: every observation lands in one bucket and every percentile reads as that
bucket's bound. There is deliberately no default, which would be the one value nobody ever
revisits.

**Both gateways must use the same bounds**, so the value comes from a single shared
placeholder, `${shared_metrics_order_round_trip_buckets}`, expanded into each gateway's
file. Histograms with different boundaries cannot be compared or aggregated. Nothing can
detect divergence at run time — each process sees only its own configuration — and nothing
downstream will either, since bucket bounds belong to each *child* rather than to the
family, so prometheus-cpp will happily render two children of one family with different
bounds. The single placeholder is the only thing keeping them in step.

`load_order_round_trip_buckets` rejects empty bounds, non-ascending ones, and a
non-finite bound. That last is the plausible-looking mistake, since every rendered histogram
ends in `le="+Inf"`: **that bucket is added by the library, and must not be listed.**
prometheus-cpp allocates one more counter than there are boundaries and renders it as
infinity itself. Nothing above the top bound is lost by leaving it out — such an observation
lands in that automatic bucket and still counts towards `_sum` and `_count`, so the mean and
the total stay exact. What degrades is quantile resolution, since `histogram_quantile`
cannot interpolate within an unbounded bucket. That is the reason the top bound belongs well
above the working range, not a reason to try to cap it.

The dev bounds run from 10µs to 250 seconds, with the boundaries between 100µs and 250µs set
by measurement rather than guessed. Over 12,000 orders at 100 per second, 11,597 of them landed
between those two figures. With nothing in between, a median could only be arrived at by
assuming the orders were spread evenly across a gap 150 microseconds wide, which they are
not: the figure that came out barely moved whatever happened inside the gap, which reads as a
venue whose timing never changes. Those boundaries are the same ones
`order_path_elapsed_nanoseconds` uses, so a figure from one can be subtracted from a figure
from the other.

### `order_path_elapsed_nanoseconds`

Where an order's time goes on its way through the venue.

The round trip says how long an order took altogether and nothing about which part of the
journey was slow. So every component on the path records, at each point an order or its
report passes through, how long that order had already been inside the venue when it got
there. Every one of them counts from the same moment -- when a gateway read the order off the
client connection -- so subtracting one component's figure from the next one's gives how long
the order spent in between.

    order_path_elapsed_nanoseconds{component="sequencer_primary",scope="order_in"}
    order_path_elapsed_nanoseconds{component="matching_engine_primary",scope="order_in"}
    order_path_elapsed_nanoseconds{component="fix_order_gateway_a",scope="er_in"}

The `scope` label says which point on the journey: `order_in` and `order_out` on the way out,
`er_in` and `er_out` on the way back. It names the point and not the component, because the
`component` label already says which process recorded it.

This needs no extra plumbing, because the order carries its own starting time. The gateway
writes it into the envelope's `gateway_ingress_ns` field, the sequencer passes it on to the
matching engine and keeps a copy to put back on the report, and the matching engine sends it
back with the report it produces.

The starting time is read from the gateway machine's wall clock, and each later point subtracts it from the wall clock
of the machine it runs on, so a figure is only as accurate as the agreement between those machines' clocks: in
production they are synchronised with PTP ([time_synchronisation.md](time_synchronisation.md)).

Read it as differences and not as values. One point's figure on its own only says how far
along the journey that point sits, which is a fact about the venue's shape rather than about
its speed.

**A reading is only recorded when it can be a true one.** An envelope with no starting time
records nothing: records one sequencer sends another have no originating client, reports the
matching engine produces after a failover never had one, and an order replayed from the log
carries a starting time from hours ago, which the sequencer deliberately does not pass on.
A negative elapsed time records nothing either, which happens after a gateway failover when
the two ends of the measurement were taken by different processes. Only the report that
acknowledges a new order is timed, matching the orders the round trip is measured over --
every report for an order carries the same starting time, so timing a Canceled report would
record the whole period the order rested on the book.

The whole journey therefore reads as a list of legs that add up to the round trip, which is
also the check that the points are in the right places. Measured over 6,000 orders at 100 per
second, the legs summed to 185.02 microseconds against a round trip of 185.01.

### `itc_queue_depth`

How many messages were still waiting on an application thread's queue when one was taken off
for dispatch.

    itc_queue_depth{application="pubsub",component="sequencer_primary",scope="sequencer_thread"}

Recorded by `ApplicationThread` over exactly the same messages as
`itc_queue_latency_nanoseconds`, so the two can be read against each other. That pairing is
the point of it: a message that waited a long time behind an empty queue was waiting for its
thread to be scheduled, and one that waited a long time behind a hundred others was waiting
its turn. The two call for opposite remedies and the waiting time alone cannot tell them
apart.

The count is taken as the message leaves the queue, so it is how many are still behind it.
Reading it costs one relaxed atomic load of a count the queue already maintains for its
watermark handlers.

### Other metrics

The remaining metrics, with the help text each is registered with. Each scope given here is
the `scope` label.

| Metric | Type | Registered by, and scope | Measures |
|---|---|---|---|
| `itc_queue_latency_nanoseconds` | histogram | `ApplicationThread`, the thread's `metrics_scope` | Nanoseconds a message spent between being enqueued and being dispatched |
| `itc_queue_latency_unstamped_total` | counter | `ApplicationThread`, the thread's `metrics_scope` | Messages dispatched with no enqueue stamp, so excluded from the latency histogram |
| `reactor_command_latency_nanoseconds` | histogram | The reactor; scope `waited` or `routine` (see `SendLatencyClass`) | Nanoseconds a command spent between an application thread enqueueing it and the reactor picking it up. `order_path` holds commands a member was waiting on |
| `reactor_command_latency_unstamped_total` | counter | The reactor; scope `reactor` | Commands picked up with no enqueue stamp |
| `reactor_send_path_nanoseconds` | histogram | The reactor; scope `waited` or `routine` (see `SendLatencyClass`) | Nanoseconds from the reactor taking a send request to the end of the gathered write, at the end of the pass, that put its bytes on the socket ([gathering_sends.md](../framework/gathering_sends.md)); a send that had to wait behind an earlier one is not recorded |
| `reactor_receive_path_nanoseconds` | histogram | The reactor; scope `reactor` | Nanoseconds the reactor took to turn readable bytes into a message on an application thread's queue |
| `reactor_lap_nanoseconds` | histogram | The reactor; scope `reactor` | Nanoseconds between one look for work and the next, during which nothing is noticed |
| `wal_append_nanoseconds` | histogram | The sequencer; scope `sequencer_thread` | Nanoseconds spent committing one record to the write-ahead log, on the leader and the follower alike: the sequencer's thread is the only one that writes it |
| `sequencer_gateway_protocols_down` | gauge | The leading sequencer; scope `sequencer_thread` | How many protocols, FIX and binary, have had no gateway instance up for longer than `[recovery] gateway_outage_alarm_after_seconds`. Expected to be 0 |
| `sequencer_wal_bytes`, `sequencer_wal_disk_free_bytes`, `sequencer_wal_disk_needed_bytes` | gauge | Both sequencers; scope `sequencer_thread` | The size of this instance's WAL; the bytes free on its disk; and about how many more the WAL needs for the rest of the day, if as many orders arrive as the venue is configured to take. Set at start-up and then every `wal.check_interval_seconds`, which is 30. The third is worked out from the configured size of a command until enough commands have been recorded to judge by |
| `arbiter_active`, `arbiter_other_voters_connected`, `arbiter_may_be_behind` | gauge | Both arbiters; scope `arbiter_thread` | 1 on the active arbiter; how many of the other arbiter and the witness this one is connected to, expected to be 2; and 1 while an active arbiter answers no lease request because it may lack a statement the other confirmed, expected to be 0 |
| `arbiter_leases_granted_total`, `arbiter_leases_refused_total`, `arbiter_leader_changes_total`, `arbiter_statement_writes_failed_total` | counter | Both arbiters; scope `arbiter_thread` | Leases granted to sequencers and matching engines, renewals included, and refused; grants to an instance other than the last one granted to in its pair, the first in each pair included; and failures to write the leaders' statements to disk. The first three rise only on the active arbiter |
| `witness_arbiters_connected` | gauge | The witness; scope `witness_thread` | How many arbiters are connected to it. Expected to be 2 |
| `witness_votes_granted_total`, `witness_votes_refused_total` | counter | The witness; scope `witness_thread` | Votes given to an arbiter to be active, renewals included, and refused |
| `authentication_logons_granted_total`, `authentication_logons_wrong_password_total`, `authentication_logons_unknown_comp_id_total` | counter | Both authentication services; scope `authentication_thread` | Members whose password was found to be right; requests refused for a wrong password; and requests naming a comp id the venue does not know |
| `throttled_new_orders_total`, `throttled_amends_total`, `throttled_cancels_total` | counter | Both order gateways; scope `gateway_thread` | Orders, amends and cancels refused because the session had reached its limit per second |
| `gateway_orders_received_total`, `gateway_execution_reports_sent_total`, `gateway_execution_reports_dropped_total`, `gateway_orders_refused_total`, `gateway_sessions_established_total`, `gateway_sessions_lost_total`, `gateway_gap_fills_sent_total` | counter | Both order gateways, through `GatewayProgressMetrics`; scope `gateway_thread`. The binary gateway sends no gap fills, so its last counter stays at zero | New orders taken from members; execution reports delivered, and dropped because the member's session had gone; new orders refused because the venue could not process orders; member sessions that logged on, and connections that closed; gap fills sent in answer to a resend request. `perf_run.py` and `callgrind_run.py` read them to decide when a run has finished: in a run of new orders alone, every order has been answered when reports sent, reports dropped and orders refused together reach the orders received |
| `gateway_sessions_awaiting_resend`, `gateway_oldest_open_gap_start_timestamp_seconds` | gauge | The FIX order gateway; scope `gateway_thread` | The member sessions whose orders are not processed because their numbering has a gap the gateway has asked them to fill, and when the oldest of those gaps began, in seconds since the epoch, 0 when none is open. A dashboard shows the time now less the second, which climbs while a member is stuck; the gateway ends a session whose gap is not filled within fifteen seconds. Set when a gap opens or closes and when a session goes. The binary gateway has no sequence numbers to fall behind on, and does not register them |
| `order_book_entries`, `order_book_slots`, `order_book_migrating`, `order_book_largest_allocation_bytes` | gauge | The matching engine, through `OrderBookMetricsReporter` | Orders resting in the book; hash slots claimed to hold them; 1 while the book is being moved into a larger table; the largest single table allocation the book has made |
| `recorder_events_unconfirmed`, `recorder_oldest_unconfirmed_event_age_seconds` | gauge | The order activity recorder; scope `recorder_thread` | Events handed to the external messaging system that it has not yet confirmed as stored, and how many seconds the oldest of them has waited, 0 when none is waiting. Set ten times a second ([the recorder's design](../pubsub/oar_external_stream.md#oar_external_stream_when_publishing_stops), section 13.3) |
| `recorder_event_confirmation_nanoseconds` | histogram | The order activity recorder; scope `recorder_thread` | Nanoseconds from each event being handed to the external messaging system to its being confirmed as stored. Its bounds are `metrics.event_confirmation_buckets` in each instance's configuration, the same in both, close together from 1 ms to 5 ms, where Kafka confirms most events, and reaching up to the 30-second confirmation timeout |
| `recorder_publishes_failed_total`, `recorder_publishes_timed_out_total` | counter | The order activity recorder; scope `recorder_thread` | Times the recorder replaced its producer: because the producer refused an event as broken or said an event it had accepted was not stored; and because the oldest unconfirmed event waited longer than `confirmation_timeout` |
| `external_messaging_machines_connected` | gauge | The external messaging library's Kafka report thread, in the order activity recorder; scope `kafka_report_thread` | How many of the Kafka cluster's machines the client is connected to, read from librdkafka's statistics once a second. librdkafka connects only to the machines it has work for, which with one partition is the one that leads it, so 1 is the normal figure however many machines the cluster has |
| `recorder_records_behind`, `recorder_oldest_waiting_age_seconds`, `recorder_backlog_alarm_after_seconds`, `recorder_backlog_alarm_raised` | gauge | The matching engine publisher, when `[recorder_backlog] enabled`; scope `publisher_thread` | The publisher's view of the order activity recorder: records of its WAL from the last execution report the recorder acknowledged to the newest written, 0 on a publisher that does not lead, because the recorder acknowledges only the leader; seconds the oldest unacknowledged report has waited, up to a second less than the true time; `backlog_alarm_after` in seconds; and 1 while the backlog alarm is raised. Set once a second, at each check of the backlog |
| `pool_objects_allocated`, `pool_objects_available`, `pool_bytes_in_use`, `pool_bytes_reserved`, `pool_allocations`, `pool_expansion_events`, `pool_allocation_failures` and six more `pool_*` gauges | gauge | Both order gateways, through `PoolMetricsReporter`, for the pool of open orders; scope names the pool | One pool allocator's statistics, sampled by its owner: occupancy, bytes, allocations by path, and expansions |

The reactor registers its metrics for every component whose metrics are enabled, whether or not
any of its threads names a scope. Its histograms use the same bucket bounds as
`itc_queue_latency_nanoseconds`, so that the two halves of one hand-off between threads can be
added together or compared.

---

## What a scrape returns

Prometheus fetches a plain-text body over HTTP, which its documentation calls the
*exposition format*. It is line-based, with two comment lines introducing each family:

    # HELP orders_total Orders accepted
    # TYPE orders_total counter
    orders_total{application="pubsub",component="gateway",scope="fix"} 12
    orders_total{application="pubsub",component="gateway",scope="binary"} 7

`HELP` carries the description, `TYPE` says counter, gauge or histogram, and each remaining
line is one time series: a metric name, its labels, and its current value. The two lines
above are one family with two children, which is what a shared metric name with differing
scopes produces.

A histogram renders as several lines per series -- one `_bucket` line per boundary, then
`_sum` and `_count`:

    latency_seconds_bucket{component="gateway",le="0.001"} 3
    latency_seconds_bucket{component="gateway",le="+Inf"} 5
    latency_seconds_sum{component="gateway"} 0.42
    latency_seconds_count{component="gateway"} 5

`PrometheusEndpoint::exposition_text()` returns exactly this, which is what the tests assert
against.

---

## Alerts

`environments/alert_rules.yml` holds the alerts Prometheus raises about the venue:

| Alert | Raised when |
|---|---|
| `TradingWithoutAStandbySequencer` | A sequencer has led without waiting for its follower, for any reason, for 30 seconds. A few seconds of it are normal after a start or a change of leader |
| `EveryGatewayOfAProtocolIsDown` | The leading sequencer says that no FIX gateway, or no binary gateway, has been up for `[recovery] gateway_outage_alarm_after_seconds` |
| `NoArbiterIsActive` | An arbiter is up, and for 30 seconds none has been active. Trading goes on, but a leader that failed could not be replaced |
| `WalDiskTooSmallForTheDay` | For a minute, the disk holding a sequencer's WAL has had less room than the rest of the day may need |

`release.py` puts the file in a release, and `devenv.py` names it in the configuration it writes for Prometheus. The dashboard
that `scripts/make_grafana_dashboard.py` writes shows the first two alerts' gauges and the alerts raised now at the top of the page, and the figures behind the other two below them. Prometheus
only decides that an alert is raised; sending it to a person's telephone or mailbox needs Prometheus's Alertmanager or Grafana's own notifications, which
each site sets up for itself.

Prometheus is optional, so an alert is never the only way an operator is told. The sequencer also logs each condition, at Error or
Critical. `environments/alert_rules_test.yml` tests the rules with `promtool`, and `scripts/tests/test_alert_rules.py` runs it.

---

## Testing

`PrometheusEndpoint` is testable directly, without a fake registry. `Registry` is a
`Collectable`, and prometheus-cpp ships a text serializer, so a test can register metrics and
assert on the real exposition output -- names, label sets, help text, bucket boundaries -- and
that a disabled endpoint produces nothing at all. That is a stronger check than a fake would
give, because it tests the mapping the design is actually about.

Binding port 0 keeps such tests free of fixed-port collisions.

An abstraction over the endpoint itself would only be needed to test *call sites* without a
real registry. It is deliberately not there yet: the per-metric interfaces already provide
that seam if it turns out to be wanted.

---

## Open

- **Several components set no `metrics_scope`.** Both order gateways, the matching engine and
  the sequencer are opted in; the arbiter, witness, authentication services, matching engine
  publisher and topic probe are not, so they expose only the reactor's series and the metrics listed for them above.
- **Bucket boundaries beyond the gateway histogram**, for any later latency metric.
- **Scrape interval and retention**, and whether a Prometheus server is deployed alongside
  the venue or scrapes from outside it.
- **Whether the endpoint should be exposed at all in preprod and prod**, pending the wider
  discussion about internal traffic in [Secure Communications](secure_comms.md).

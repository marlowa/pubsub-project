# Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
# SPDX-License-Identifier: Apache-2.0
"""A synthetic DashboardData, for --demo, built without Prometheus from a fixed seed so that it is the same every time.
Only the standard library."""

import random
import sys
import time

from metrics_components import BAND_QUANTILES, DEMO_BUCKET_BOUNDS_NS, UNSET_APPLICATION, build_demo_component_config
from metrics_dashboard_data import DashboardData, add_counter, add_gauge, add_histogram, add_latency_bands, format_latency_ns, set_component


def _demo_bucket_counts(random_module, bounds, centre_ns, spread, total, counts=None):
    """Draw ``total`` lognormal latencies and bin them into ``bounds``.

    Observations above the last bound land in the last band, matching the histogram
    demo's long-standing behaviour. ``counts`` accumulates into an existing list, which
    is how one interval can be built from two populations -- a normal one, and a few
    deliberately late orders.
    """
    if counts is None:
        counts = [0] * len(bounds)
    for _ in range(total):
        latency = random_module.lognormvariate(0.0, spread) * centre_ns
        for index, bound in enumerate(bounds):
            if latency <= bound:
                counts[index] += 1
                break
        else:
            counts[-1] += 1
    return counts


def _demo_histogram(random_module, name, centre_ns, spread, total):
    counts = _demo_bucket_counts(random_module, DEMO_BUCKET_BOUNDS_NS, centre_ns, spread, total)
    return name, list(DEMO_BUCKET_BOUNDS_NS), counts


# --- The demo band chart's trading day ------------------------------------- #
#
# A session carrying the patterns a percentile chart exists to tell apart, all of which
# raise a short-window arithmetic mean by a similar amount:
#
#   open volatility   every track lifts together    -- the venue really is slower
#   tail excursion    p50 and p90 flat, p99 climbs  -- a few orders are late
#   volume collapse   nothing moves at all          -- an averaged alarm is lying
#
# The ceiling is placed ON a configured bucket bound, because that is the only way the
# breach count underneath can be exact rather than interpolated.

DEMO_BAND_STEP_SECONDS = 30
DEMO_BAND_SESSION_MINUTES = 480        # 08:00 to 16:00
DEMO_BAND_OPEN_HOUR = 8
DEMO_BAND_CEILING_NS = 2_500_000       # 2.5ms -- a bound present in DEMO_BUCKET_BOUNDS_NS
DEMO_BAND_BASELINE_CENTRE_NS = 300_000
DEMO_BAND_BASELINE_SPREAD = 0.55
DEMO_BAND_BASELINE_VOLUME = 900

# (first minute, last minute, centre_ns, spread, volume, late orders per interval)
DEMO_BAND_PHASES = [
    (0, 22, 900_000, 0.75, 2600, 0),          # the open: heavier flow, genuinely slower
    (168, 180, DEMO_BAND_BASELINE_CENTRE_NS, DEMO_BAND_BASELINE_SPREAD,
     DEMO_BAND_BASELINE_VOLUME, 30),          # tail excursion, mass unmoved
    (300, 330, DEMO_BAND_BASELINE_CENTRE_NS, DEMO_BAND_BASELINE_SPREAD, 90, 0),
    (462, 480, 700_000, 0.7, 2100, 8),        # the close
]


def _interpolated_percentile(bounds, counts, fraction):
    """Estimate a percentile the way Prometheus's histogram_quantile does.

    Linear interpolation WITHIN the bucket the rank falls in, rather than snapping to that
    bucket's upper bound. This exists so the demo behaves like the live path: snapping
    makes a percentile sitting near a bound flick between it and its neighbour from one
    interval to the next -- across a 1ms/2.5ms bucket step, a 2.5x sawtooth that is purely
    an artefact of the bounds and reads as violent instability the venue never had.

    The interpolation assumes observations are spread evenly across the bucket, which they
    are not. It is an estimate, and its quality is a property of how well the bucket bounds
    suit the traffic.
    """
    total = sum(counts)
    if total == 0:
        return None
    target = total * fraction
    running = 0.0
    lower = 0.0
    for bound, count in zip(bounds, counts):
        if running + count >= target and count > 0:
            return lower + (bound - lower) * (target - running) / count
        running += count
        lower = bound
    return bounds[-1] if bounds else None


def _demo_band_phase(elapsed_minutes):
    """Return the (centre_ns, spread, volume, late) in force ``elapsed_minutes`` in."""
    for first, last, centre_ns, spread, volume, late in DEMO_BAND_PHASES:
        if first <= elapsed_minutes <= last:
            return centre_ns, spread, volume, late
    return (DEMO_BAND_BASELINE_CENTRE_NS, DEMO_BAND_BASELINE_SPREAD,
            DEMO_BAND_BASELINE_VOLUME, 0)


def _demo_band_start_epoch_seconds():
    """Epoch second of the most recent 08:00 local, so the axis reads as a trading day."""

    now = time.localtime()
    open_struct = (now.tm_year, now.tm_mon, now.tm_mday,
                   DEMO_BAND_OPEN_HOUR, 0, 0, 0, 0, -1)
    open_epoch = int(time.mktime(open_struct))
    return open_epoch if open_epoch <= time.time() else open_epoch - 86400


def _demo_latency_bands(random_module, name, ceiling_ns=None):
    """Synthesise percentile tracks and a breach count across a trading session.

    Percentiles are taken from a freshly drawn distribution per interval, at the bucket
    granularity a real histogram would impose, so the tracks step rather than glide -- the
    resolution really is that coarse and the demo should not pretend otherwise.

    The breach count is derived from the same draws by summing the bands ABOVE the
    ceiling, which is precisely what the live query does by subtracting two bucket
    counters. It is deliberately not derived from the percentiles, because the point of
    showing both is that neither can be recovered from the other -- and it is deliberately
    refused when no bucket bound sits on the ceiling, even though the demo holds the raw
    draws and could count them anyway. A demo that quietly did what the live path cannot
    would teach the one lesson this chart exists to teach, backwards.
    """
    if ceiling_ns is None:
        ceiling_ns = DEMO_BAND_CEILING_NS
    bounds = list(DEMO_BUCKET_BOUNDS_NS)
    countable = any(bound == ceiling_ns for bound in bounds)
    if not countable:
        print(f"warning: no bucket bound at {format_latency_ns(ceiling_ns)}, so orders over "
              f"the ceiling cannot be counted exactly. The ceiling line is still drawn.",
              file=sys.stderr)

    intervals = DEMO_BAND_SESSION_MINUTES * 60 // DEMO_BAND_STEP_SECONDS
    start = _demo_band_start_epoch_seconds()

    times, breaches, observations = [], [], []
    values = {label: [] for _, label in BAND_QUANTILES}
    for interval in range(intervals):
        elapsed_minutes = interval * DEMO_BAND_STEP_SECONDS // 60
        centre_ns, spread, volume, late = _demo_band_phase(elapsed_minutes)
        counts = _demo_bucket_counts(random_module, bounds, centre_ns, spread, volume)
        if late:
            _demo_bucket_counts(random_module, bounds, ceiling_ns * 4, 0.5, late, counts)

        for quantile, label in BAND_QUANTILES:
            values[label].append(_interpolated_percentile(bounds, counts, quantile))
        breaches.append(sum(count for bound, count in zip(bounds, counts)
                            if bound > ceiling_ns))
        observations.append(sum(counts))
        times.append(start + interval * DEMO_BAND_STEP_SECONDS)

    tracks = [(label, values[label]) for _, label in BAND_QUANTILES]
    return (name, times, tracks, ceiling_ns,
            (breaches if countable else None), observations)


def _demo_synthetic_counter(rng):
    """Return a plausible (total, rate/s) pair of artificial counter values."""
    total = rng.randint(1_000, 90_000_000)
    rate = round(rng.uniform(0.0, 25_000.0), 1)
    return total, rate


def _demo_synthetic_gauge(rng, name):
    """Return a plausible artificial gauge value, loosely shaped by its name."""
    lowered = name.lower()
    if "pct" in lowered:
        return round(rng.uniform(0.0, 100.0), 1)
    if any(token in lowered for token in ("queue", "depth", "flight", "backlog", "pending", "acks", "msgs")):
        return rng.randint(0, 50_000)
    return rng.randint(0, 5_000)


def _build_demo_for_component(component, metrics_requested, hist_filter, config=None,
                              ceiling_ns=None):
    """Synthesise artificial data using ``component``'s configured series."""

    if metrics_requested is None:
        metrics_requested = {"histogram", "bands", "counter", "gauge"}
    spec = (config or build_demo_component_config(UNSET_APPLICATION))[component]
    # Seed from the component name so each component looks distinct but stable.
    rng = random.Random(42 + sum(ord(char) for char in component))

    data = DashboardData()
    set_component(data, component)

    # Centres inside the real bucket bounds: a demo clustered below the first bound would
    # render as one bar and teach nothing about reading the distribution.
    centres_ns = [80_000, 150_000, 400_000, 900_000, 20_000_000, 90_000_000]
    if "histogram" in metrics_requested:
        for histogram in spec["histograms"]:
            name = histogram["name"]
            if hist_filter and name not in hist_filter:
                continue
            _, bounds, counts = _demo_histogram(
                rng, name, rng.choice(centres_ns), rng.uniform(0.6, 1.0), rng.randint(12_000, 55_000)
            )
            add_histogram(data, name, bounds, counts)

    # The bands are drawn from the same underlying series as the histogram beside them --
    # the histogram is that series summed over the window, the bands are its percentiles
    # kept per interval -- so one is synthesised wherever a histogram is configured.
    if "bands" in metrics_requested:
        for histogram in spec["histograms"]:
            name = histogram["name"]
            if hist_filter and name not in hist_filter:
                continue
            _, times, tracks, ceiling, breaches, seen = _demo_latency_bands(rng, name, ceiling_ns)
            add_latency_bands(data, name, times, tracks, ceiling, breaches, seen)

    if "counter" in metrics_requested:
        for name in spec["counters"]:
            total, rate = _demo_synthetic_counter(rng)
            add_counter(data, name, total, rate)

    if "gauge" in metrics_requested:
        for name in spec["gauges"]:
            add_gauge(data, name, _demo_synthetic_gauge(rng, name))

    return data


def build_demo_dataset(component=None, metrics_requested=None, hist_filter=None, config=None,
                       ceiling_ns=None):
    """Return a DashboardData of synthetic data -- for testing without Prometheus.

    With ``component`` given, the synthetic data uses that component's configured
    series (histogram paths, counter and gauge names) so the demo mirrors what a
    live fetch of that component would show -- but with artificial numbers.
    Without it, a generic 'sample' dataset is produced.

    ``metrics_requested`` is honoured on both paths. It used to be ignored here, which
    only became visible once there was a series worth asking for on its own: --metrics
    bands drew the band chart and then four histograms and both tables underneath it.
    """
    if component is not None:
        return _build_demo_for_component(component, metrics_requested, hist_filter, config,
                                         ceiling_ns)


    if metrics_requested is None:
        metrics_requested = {"histogram", "bands", "counter", "gauge"}

    random.seed(42)
    data = DashboardData()

    if "histogram" in metrics_requested:
        for name, centre_ns, spread, total in [
            ("order_ingress_latency", 3000, 0.7, 50000),
            ("match_engine_latency", 6000, 0.8, 48000),
            ("market_data_publish_latency", 2000, 0.6, 52000),
            ("wal_fsync_latency", 15000, 0.9, 15000),
        ]:
            if hist_filter and name not in hist_filter:
                continue
            hname, bounds, counts = _demo_histogram(random, name, centre_ns, spread, total)
            add_histogram(data, hname, bounds, counts)

    if "bands" in metrics_requested:
        bname, times, tracks, ceiling, breaches, seen = _demo_latency_bands(
            random, "order_round_trip_latency", ceiling_ns)
        add_latency_bands(data, bname, times, tracks, ceiling, breaches, seen)

    counters = [] if "counter" not in metrics_requested else [
        ("orders_accepted_total", 4_821_337, 1250.4),
        ("orders_rejected_total", 12_904, 3.2),
        ("executions_total", 9_113_882, 2380.7),
        ("market_data_msgs_total", 88_442_019, 21500.9),
        ("wal_records_written_total", 4_834_241, 1255.1),
        ("reconnects_total", 37, 0.0),
        ("heartbeats_sent_total", 1_204_557, 12.0),
    ]
    for name, total, rate in counters:
        add_counter(data, name, total, rate)

    gauges = [] if "gauge" not in metrics_requested else [
        ("open_orders", 18_442),
        ("subscribers_connected", 214),
        ("wal_backlog_bytes", 3_112_960),
        ("memory_slab_free_pct", 61.4),
        ("cpu_reactor_pct", 73.2),
        ("epoch", 7),
        ("leader", 1),
    ]
    for name, value in gauges:
        add_gauge(data, name, value)

    return data

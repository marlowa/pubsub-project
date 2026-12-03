# Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
# SPDX-License-Identifier: Apache-2.0
"""What each of the venue's components publishes to Prometheus, for discovering it live and for synthesising it in the
demo, and the reading of a moment of the day from the command line. Only the standard library."""

from datetime import datetime
import time as time_module


# =========================================================================== #
# ACQUISITION  (produces DashboardData)
# =========================================================================== #
#
# The only layer that knows where data comes from. Live fetch, file replay and
# synthetic demo all return the same DashboardData shape.

# --- Component configuration: maps each component to its Prometheus series -- #
#
# Every series this venue exposes is identified by application + component + scope.
# 'application' is the same everywhere, 'component' is the process INSTANCE
# (fix_order_gateway_a, not fix_order_gateway), and 'scope' names the thread within
# it. See docs/operations/metrics.md.
#
# Only components that set a metrics_scope expose series of their own; the rest
# serve nothing but the exposer's own counters and are deliberately absent here.
#
# A histogram entry may carry its own 'labels', overriding the component's. That is
# what the "gateways" comparison view below uses to draw all four order gateways on
# one figure -- the whole reason order_round_trip_nanoseconds is a single metric
# distinguished by label rather than one metric per protocol.

# Stands in for the application label when the demo table is built without one. Not a real
# application name on purpose: were it ever to reach a query, Prometheus returns nothing and
# the message names it, which is diagnosable. A plausible default here is what made
# --application inert.
UNSET_APPLICATION = "unset"

# The gateways are identical in what they expose, so their entries are generated
# rather than repeated four times. Written out, the differences would be one word
# each and the temptation to edit only one of them would be real.
_GATEWAY_INSTANCES = [
    "fix_order_gateway_a",
    "fix_order_gateway_b",
    "binary_order_gateway_a",
    "binary_order_gateway_b",
]

_MATCHING_ENGINE_INSTANCES = [
    "matching_engine_primary",
    "matching_engine_secondary",
]


def histograms_wanted(spec, hist_filter):
    """The histograms of the component description @p spec, leaving out any whose name @p hist_filter does not hold,
    when @p hist_filter holds any names."""
    return [histogram for histogram in spec["histograms"] if not hist_filter or histogram["name"] in hist_filter]


def labels_for(component, application):
    """The Prometheus label selector for @p component of @p application, as the venue labels its series."""
    return f'application="{application}", component="{component}"'


def _gateway_spec(component, application):
    return {
        "labels": labels_for(component, application),
        "histograms": [
            {
                "metric": "order_round_trip_nanoseconds_bucket",
                "scope": "gateway_thread",
                "name": "order round trip",
            },
        ],
        "counters": ["framework_pdu_messages_total"],
        "gauges": [],
    }


def _matching_engine_spec(component, application):
    return {
        "labels": labels_for(component, application),
        # The matching engine has no histogram: the round trip is measured at the
        # gateway, which is where both ends of it are observable.
        "histograms": [],
        "counters": ["orders_processed_total", "framework_pdu_messages_total"],
        "gauges": [],
    }


def build_demo_component_config(application):
    """The component table used by --demo, built for a named application.

    A function rather than a module-level dict so the application is a parameter rather than
    a global read at import. The global version is how --application came to be inert: the
    value was baked in before the flag had been parsed.

    Only --demo uses this. Anything that queries Prometheus gets its components from
    discovery, because a built-in table describes THIS venue and would answer a question
    about pubsub when the caller asked about another application.
    """
    config = {component: _gateway_spec(component, application)
              for component in _GATEWAY_INSTANCES}
    config.update({component: _matching_engine_spec(component, application)
                   for component in _MATCHING_ENGINE_INSTANCES})

    # The comparison view. One figure holding every gateway's round-trip histogram, which
    # is the question the metric exists to answer: how does the ASCII FIX gateway compare
    # with the binary one, on identical bucket bounds. An idle gateway contributes an
    # empty histogram, which is honest -- it observed nothing.
    config["gateways"] = {
        "labels": f'application="{application}"',
        "histograms": [
            {
                "metric": "order_round_trip_nanoseconds_bucket",
                "scope": "gateway_thread",
                "name": component,
                "labels": labels_for(component, application),
            }
            for component in _GATEWAY_INSTANCES
        ],
        "counters": [],
        "gauges": [],
    }
    return config


def parse_moment_to_epoch_seconds(text, now_epoch_seconds=None):
    """Turn a --from/--to value into an epoch second.

    Accepts, in the order tried: a bare epoch second; a clock time meaning today; a date and
    time; a date alone, meaning its midnight. Times are LOCAL, because the reader is looking
    at a chart whose axis is local and reasoning about when something happened to them, not
    about UTC.

    A date alone is accepted for --from and --to alike even though "--to 2026-08-09" means
    that midnight rather than the end of the day. Guessing the end of the day for one and the
    start for the other would make the same text mean two things.
    """

    candidate = text.strip()
    if candidate.isdigit() and len(candidate) >= 9:
        return int(candidate)

    reference = datetime.fromtimestamp(now_epoch_seconds if now_epoch_seconds is not None
                                       else time_module.time())
    formats = (
        ("%Y-%m-%d %H:%M:%S", None),
        ("%Y-%m-%dT%H:%M:%S", None),
        ("%Y-%m-%d %H:%M", None),
        ("%Y-%m-%dT%H:%M", None),
        ("%Y-%m-%d", None),
        ("%H:%M:%S", "today"),
        ("%H:%M", "today"),
    )
    for layout, relative in formats:
        try:
            parsed = datetime.strptime(candidate, layout)
        except ValueError:
            continue
        if relative == "today":
            parsed = parsed.replace(year=reference.year, month=reference.month,
                                    day=reference.day)
        return int(parsed.timestamp())

    raise ValueError(f"cannot read '{text}' as a time. Use HH:MM for today, "
                     f"'YYYY-MM-DD HH:MM', a date alone, or an epoch second")


# The percentiles the band chart tracks, lowest first so the renderer can shade between
# the outermost two without being told which they are.
#
# There is no min and no max. A Prometheus histogram cannot supply either: its top bucket
# is unbounded, so the largest thing it can ever say is "something exceeded the last
# bound", never by how much, and the bottom bucket is the same in reverse. A "max" line
# drawn from bucket data would be the last bound -- a number that says more about the
# configuration than about the traffic. Orders above the ceiling are counted exactly
# instead, which is the question a max was being asked to answer.
# The 99.9th as well as the 99th: outliers one order in a thousand meets are hidden by the 99th.
BAND_QUANTILES = [(0.50, "p50"), (0.90, "p90"), (0.99, "p99"), (0.999, "p99.9")]


# --- Synthetic demo source (imports 'random' lazily) ----------------------- #

# The venue's real bucket bounds (environments/*.toml, metrics_order_round_trip_buckets), so
# demo shows the shape a real fetch would. It spans two regimes deliberately: microseconds
# for service time, and up to seconds for the queueing a saturating load test produces.
DEMO_BUCKET_BOUNDS_NS = [
    10_000, 25_000, 50_000, 100_000,
    250_000, 500_000, 1_000_000, 2_500_000,
    5_000_000, 10_000_000, 25_000_000,
    50_000_000, 100_000_000, 250_000_000,
    500_000_000, 1_000_000_000, 2_500_000_000,
    5_000_000_000,
]


def print_discovered(config, source):
    """Print what is available to plot, and where the knowledge came from."""
    print(f"components ({source}):\n")
    for component in sorted(config):
        spec = config[component]
        print(f"  {component}")
        for histogram in spec["histograms"]:
            scope = histogram["scope"] or "(no scope)"
            print(f"      histogram  {histogram['name']}  [{scope}]")
        for metric in spec["counters"]:
            print(f"      counter    {metric}")
        for metric in spec["gauges"]:
            print(f"      gauge      {metric}")
        if not (spec["histograms"] or spec["counters"] or spec["gauges"]):
            print("      (nothing exposed)")
        print()

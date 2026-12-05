# Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
# SPDX-License-Identifier: Apache-2.0
"""The one value pubsub_metrics.py's parts pass between them, DashboardData, the functions that fill it, and the
formatting of a latency as text. Only the standard library, so any part can use it."""

from dataclasses import dataclass, field


# =========================================================================== #
# DATA MODEL
# =========================================================================== #
#
# The single value object exchanged between the three layers. Populated only
# through the builder functions, so every producer -- live fetch, file replay,
# synthetic demo -- travels one code path. Bounds and counts are numeric
# (float or int); real Prometheus values are floats.

@dataclass
class DashboardData:
    """Container for the four kinds of series shown on the dashboard."""

    component: str = "sample"                             # label shown in the figure title
    histograms: list = field(default_factory=list)        # list of {"name", "bounds", "counts"}
    bands: list = field(default_factory=list)             # list of {"name", "times", "tracks", "ceiling_ns",
                                                          #          "breaches", "observations"}
    counters: list = field(default_factory=list)          # list of (name, total, rate)
    gauges: list = field(default_factory=list)            # list of (name, value)


def set_component(data, name):
    """Set the component label carried by ``data``."""
    data.component = name


def add_histogram(data, name, bounds, counts):
    """Append one latency histogram to ``data``, ordered by bucket bound.

    A Prometheus scrape can return buckets in arbitrary order, so we sort the
    (bound, count) pairs here -- the single choke point every histogram passes
    through, whether fetched, replayed or synthetic.
    """
    ordered = sorted(zip(bounds, counts), key=lambda pair: pair[0])
    data.histograms.append(
        {
            "name": name,
            "bounds": [bound for bound, _ in ordered],
            "counts": [count for _, count in ordered],
        }
    )


def add_latency_bands(data, name, times, tracks, ceiling_ns=None, *, breaches=None,
                      observations=None):
    """Append one percentile-over-time chart: how the distribution moved during the window.

    ``times`` are the epoch second each interval begins at, and ``tracks`` is an ordered
    [(label, [value per time])] list running from the lowest percentile to the highest, so
    the renderer can shade between the outermost two without being told which they are.
    A value may be None where the interval had no traffic to take a percentile of.

    ``ceiling_ns`` is the latency a round trip is not supposed to exceed, and ``breaches``
    the count of orders that exceeded it in each interval. The two are separate on purpose:
    a percentile line sitting under the ceiling does NOT mean nothing breached it -- p99
    under the ceiling still permits one order in a hundred above it, which for a day's
    order flow is a large number. The line answers "how is the venue behaving", the count
    answers "how many orders were late", and only the second is the compliance question.

    ``observations`` is how many orders were measured in each interval, and it is here
    because a fall in it can raise an averaged alarm all by itself, with no latency change
    whatever. Without it a reader seeing steady percentiles and a firing alarm has no way
    to reach the explanation, and will go looking for a slowdown that never happened.
    """
    data.bands.append(
        {
            "name": name,
            "times": list(times),
            "tracks": [(label, list(values)) for label, values in tracks],
            "ceiling_ns": ceiling_ns,
            "breaches": list(breaches) if breaches is not None else None,
            "observations": list(observations) if observations is not None else None,
        }
    )


def add_counter(data, name, total, rate):
    """Append one counter, carrying both its absolute total and its rate/s."""
    data.counters.append((name, total, rate))


def add_gauge(data, name, value):
    """Append one gauge (int or float) to ``data``."""
    data.gauges.append((name, value))


# =========================================================================== #
# RENDERING  (DashboardData -> on-screen figure; imports matplotlib/tkinter
#            lazily so the headless fetch+write side never needs them)
# =========================================================================== #

def format_latency_ns(value_ns):
    """Render a nanosecond value with the unit that suits its magnitude.

    Seconds once the value reaches one, rather than carrying milliseconds upward without
    limit. A log axis labels its decades, so stopping at ms leaves the region above 1000ms
    labelled 10000ms and 100000ms -- and a peak between two such labels has no landmark to
    read it against. A reader then takes the highest labelled gridline for the highest
    value, which is how a spike at 5s came to be read as 1s.
    """
    if value_ns < 1000:
        return f"{value_ns:g}ns"
    if value_ns < 1_000_000:
        return f"{value_ns / 1000:g}us"
    if value_ns < 1_000_000_000:
        return f"{value_ns / 1_000_000:g}ms"
    return f"{value_ns / 1_000_000_000:g}s"

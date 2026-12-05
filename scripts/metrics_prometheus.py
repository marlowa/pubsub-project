# Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
# SPDX-License-Identifier: Apache-2.0
"""Fetching a DashboardData from Prometheus: discovering each component's series and reading its histograms, counters,
gauges and latency bands. Needs requests, which only the machine that fetches must have."""

import math
import sys
import time as time_module

from metrics_components import BAND_QUANTILES, UNSET_APPLICATION, build_demo_component_config, histograms_wanted, labels_for
from metrics_dashboard_data import DashboardData, add_counter, add_gauge, add_histogram, add_latency_bands, format_latency_ns, set_component


def _labels_for_path(component, application, path):
    return (
        f'application="{application}", component="{component}", '
        f'path="{path}"'
    )



# --- Discovery: ask Prometheus what exists, rather than being told ---------- #
#
# The static table above is a fallback for working without a live Prometheus
# (--demo, or --input on a machine that has none). When Prometheus IS reachable
# the configuration is derived from it instead, which is strictly better: a
# component added to the venue appears here with no edit, and one renamed cannot
# leave a stale entry behind that silently returns nothing.
#
# It rests on the metric key design (docs/operations/metrics.md): every series this
# venue exposes carries application, component and -- where a thread names one --
# scope. So one series query for {application="pubsub"} yields the whole shape:
# which components exist, which metrics each has, and which thread scope each
# metric belongs to.

def query_series(selector, prom_url):
    """Return the full label set of every series matching selector."""
    import requests  # pylint: disable=import-outside-toplevel

    response = requests.get(f"{prom_url}/api/v1/series", params={"match[]": selector}, timeout=10.0)
    response.raise_for_status()
    return response.json()["data"]


def query_metric_types(prom_url):
    """Return {metric_name: type}, where type is 'counter', 'gauge', 'histogram', ...

    Taken from Prometheus's own metadata, which comes from the TYPE lines in the
    exposition, so it is what the exporting process declared rather than a guess
    made from the metric's name.
    """
    import requests  # pylint: disable=import-outside-toplevel

    response = requests.get(f"{prom_url}/api/v1/metadata", timeout=10.0)
    response.raise_for_status()
    payload = response.json()["data"]
    types = {}
    for metric_name, entries in payload.items():
        if entries:
            types[metric_name] = entries[0].get("type", "unknown")
    return types


# Suffixes Prometheus appends to a histogram's own series. They must not be mistaken
# for counters in their own right: _sum and _count are parts of the histogram, and
# _bucket is the series the distribution is actually read from.
_HISTOGRAM_SUFFIXES = ("_bucket", "_sum", "_count")


def _base_metric_name(metric_name):
    for suffix in _HISTOGRAM_SUFFIXES:
        if metric_name.endswith(suffix):
            return metric_name[: -len(suffix)]
    return metric_name


def discover_component_config(prom_url, application):
    """Build a component config by asking Prometheus what this application exposes.

    Returns {} if nothing is found, so the caller can say so and stop.
    """
    series = query_series(f'{{application="{application}"}}', prom_url)
    if not series:
        return {}
    types = query_metric_types(prom_url)

    # component -> {"histograms": {(metric, scope): name}, "counters": set, "gauges": set}
    found = {}
    for labels in series:
        component = labels.get("component")
        metric_name = labels.get("__name__")
        if not component or not metric_name:
            continue
        entry = found.setdefault(component, {"histograms": {}, "counters": set(), "gauges": set()})

        base = _base_metric_name(metric_name)
        declared = types.get(base) or types.get(metric_name) or ""

        if declared == "histogram" or metric_name.endswith(_HISTOGRAM_SUFFIXES):
            # A histogram is identified by metric, scope and path. Several logical
            # latency histograms use the same metric name and scope, with path
            # distinguishing them. Omitting path here causes later discoveries to
            # overwrite earlier ones.
            path = labels.get("path", "")
            display_name = path if path else base
            entry["histograms"][
                (base + "_bucket", labels.get("scope", ""), path)
            ] = display_name
        elif declared == "counter":
            entry["counters"].add(metric_name)
        elif declared == "gauge":
            entry["gauges"].add(metric_name)
        else:
            # Unknown type. Counted rather than dropped, because a metric nobody can
            # classify is still a metric somebody wanted; _total is the strong hint.
            (entry["counters"] if metric_name.endswith("_total") else entry["gauges"]).add(metric_name)

    config = {}
    for component, entry in sorted(found.items()):
        config[component] = {
            "labels": labels_for(component, application),
            "histograms": [
                {
                    "metric": metric,
                    "scope": scope,
                    "path": path,
                    "name": display_name,
                    **(
                        {
                            "labels": _labels_for_path(
                                component,
                                application,
                                path,
                            )
                        }
                        if path
                        else {}
                    ),
                }
                for (metric, scope, path), display_name
                in sorted(entry["histograms"].items())
            ],
            "counters": sorted(entry["counters"]),
            "gauges": sorted(entry["gauges"]),
        }

    _add_comparison_views(config, application)
    return config


def _add_comparison_views(config, application):
    """Add a pseudo-component per histogram shared by two or more components.

    A histogram is identified by metric, scope and path. The path must remain
    part of the identity because several logical latency measurements can share
    the same Prometheus metric and scope.
    """
    owners = {}

    for component, spec in config.items():
        for histogram in spec["histograms"]:
            metric = histogram["metric"]
            scope = histogram["scope"]
            path = histogram.get("path", "")
            owners.setdefault((metric, scope, path), []).append(component)

    for (metric, scope, path), components in sorted(owners.items()):
        if len(components) < 2:
            continue

        base_name = _base_metric_name(metric)
        view_name = f"compare:{path}" if path else f"compare:{base_name}"

        config[view_name] = {
            "labels": f'application="{application}"',
            "histograms": [
                {
                    "metric": metric,
                    "scope": scope,
                    "path": path,
                    "name": component,
                    "labels": (
                        _labels_for_path(component, application, path)
                        if path
                        else labels_for(component, application)
                    ),
                }
                for component in sorted(components)
            ],
            "counters": [],
            "gauges": [],
        }


def resolve_component_config(prom_url, use_live, application):
    """Return (config, source): discovered from Prometheus, or the demo table offline.

    Discovery is the only source for anything that will be queried, and a failure is an
    error rather than a fallback. The built-in table describes THIS venue, so offering it
    when an application returns no series answers a question about pubsub that the caller
    did not ask -- in the tool's own voice, listing component names that do not exist for
    them. It also buys nothing: if Prometheus cannot be reached for discovery, the queries
    that follow cannot reach it either.
    """
    import requests  # pylint: disable=import-outside-toplevel
    if not use_live:
        return build_demo_component_config(application or UNSET_APPLICATION), "demo table"


    try:
        discovered = discover_component_config(prom_url, application)
    except requests.ConnectionError as error:
        # Nothing is listening, which is a different problem from Prometheus answering badly
        # and has a different remedy. Said plainly, because the underlying exception says it
        # in two hundred characters of urllib3 internals with "Connection refused" in the
        # middle -- and the reader has to know what urllib3 is to find it.
        #
        # It is worth a message of its own because it is the common case: perf_run.py owns the
        # venue and does NOT start Prometheus, so a run driven that way has metrics collected
        # by nothing unless somebody started it first.
        raise SystemExit(
            f"error: nothing is listening at {prom_url} -- Prometheus is not running.\n"
            f"       Start it with:  python3 scripts/devenv.py --env environments/dev.toml start prometheus\n"
            f"       Start it BEFORE a load run: perf_run.py starts the venue but not Prometheus,\n"
            f"       so a run without it collects no percentiles and cannot answer a latency question.\n"
            f"       To work without it: --demo for synthetic data, or --input to replay a snapshot."
        ) from error
    except (requests.RequestException, ValueError, KeyError) as error:
        # Deliberately not `except Exception`. A defect in the discovery code raises here
        # too, and catching everything reported a NameError as "could not discover from
        # http://localhost:9090" -- a programming error wearing a connection failure's
        # clothes, which is the most expensive kind of message to read.
        raise SystemExit(
            f"error: Prometheus at {prom_url} did not answer usefully ({error}).\n"
            f"       It is reachable, so this is not a missing process: check that it is ready\n"
            f"       ({prom_url}/-/ready) and that it has scraped this venue at least once.\n"
            f"       Discovery is the only source of component names, so there is nothing "
            f"to plot. Use --demo for synthetic data, or --input to replay a snapshot."
        ) from error

    if not discovered:
        raise SystemExit(
            f'error: {prom_url} has no series for application="{application}".\n'
            f"       Check the label spelling, or that the application has been scraped "
            f"within the retention window."
        )

    return discovered, f"discovered from {prom_url}"


# --- Prometheus REST access (imports 'requests' lazily) -------------------- #

def query_prometheus(query, prom_url):
    """Execute a synchronous Prometheus instant query and return its result."""
    import requests  # pylint: disable=import-outside-toplevel

    url = f"{prom_url}/api/v1/query"
    response = requests.get(url, params={"query": query}, timeout=5.0)
    response.raise_for_status()
    return response.json()["data"]["result"]


# How far back to look when the venue has stopped. A cumulative counter goes stale a
# few minutes after its process exits, so a plain instant query returns nothing even
# though Prometheus still holds every sample it scraped. Falling back to
# max_over_time recovers the last value it saw.
#
# max_over_time is right for cumulative series specifically because they only rise --
# the maximum over a window IS the final value. The exception is a process restart,
# which resets a counter to zero: across one, this returns the pre-restart peak rather
# than the current value. That is why it is a FALLBACK and not the default; a live
# venue answers the plain query and never reaches this path.
STALE_LOOKBACK_MINUTES = 60


def query_with_stale_fallback(instant_selector, stale_selector, prom_url):
    """Run an instant query; if nothing is live, run the stale-window form instead.

    The two expressions are passed separately rather than the second being derived by
    wrapping the first, because the obvious wrapping is wrong. `max_over_time((expr)[60m:])`
    is a SUBQUERY: it re-evaluates expr at fixed steps -- one minute by default -- and takes
    the maximum of those evaluations. A short run whose data spans less than one step can
    fall entirely between them and report zero. That is not hypothetical: a 20-second load
    run against the binary gateway read as "no observations" while its raw series held
    20,000, and it looked exactly like the gateway had recorded nothing.

    Applying max_over_time to the raw selector instead uses every stored sample, with no
    stepping, so the length of the run does not matter.
    """
    result = query_prometheus(instant_selector, prom_url)
    if result:
        return result
    return query_prometheus(stale_selector, prom_url)


def query_prometheus_range(query, start_epoch_seconds, end_epoch_seconds, step_seconds, prom_url):
    """Execute a Prometheus RANGE query, returning one value per step rather than one value.

    This is the whole difference between the histogram view and the band view. A histogram
    is an instant query: one distribution, however long it took to accumulate. A band chart
    needs the same expression evaluated repeatedly across the window, which is what
    /api/v1/query_range does -- and it is why no new instrumentation is required to draw
    one. Prometheus has been storing this all along.
    """
    import requests  # pylint: disable=import-outside-toplevel

    url = f"{prom_url}/api/v1/query_range"
    parameters = {
        "query": query,
        "start": start_epoch_seconds,
        "end": end_epoch_seconds,
        "step": step_seconds,
    }
    # Longer than the instant-query timeout: a range query is many evaluations, and a
    # day-long window at a fine step is a lot of them.
    response = requests.get(url, params=parameters, timeout=30.0)
    response.raise_for_status()
    return response.json()["data"]["result"]


def parse_range_values(results):
    """Turn a single-series range-query result into [(epoch_second, value)].

    NaN is mapped to None. Prometheus returns it for an interval in which nothing was
    observed -- histogram_quantile of an empty distribution is undefined, not zero -- and
    plotting it as zero would draw a latency cliff to the floor where there was simply no
    traffic. The two are opposite findings and must not render alike.
    """
    if not results:
        return []
    pairs = []
    for timestamp, text in results[0]["values"]:
        value = float(text)
        pairs.append((float(timestamp), None if math.isnan(value) else value))
    return pairs


def resolve_band_window(band_options):
    """Return (start, end) epoch seconds for the band chart's window.

    An explicit --from/--to pair wins; otherwise the window is --since minutes back from now.
    """

    if band_options.get("window_start") is not None:
        start = band_options["window_start"]
        end = band_options.get("window_end")
        return start, int(time_module.time()) if end is None else end

    end = int(time_module.time())
    return end - band_options["since_minutes"] * 60, end


def align_to_step_grid(pairs, start_epoch_seconds, end_epoch_seconds, step_seconds):
    """Place fetched points on every step of the window, with None where there is no data.

    Prometheus omits empty regions from a range query rather than returning them as null,
    so a window in which the venue was not running comes back as points either side of the
    gap and nothing between. Plotted directly, two points three hours apart are adjacent
    samples, and the line drawn between them reads as steady latency throughout -- the most
    reassuring part of the chart, describing the interval with no data at all.

    Rebuilding the series on the full grid turns that into an explicit absence, which the
    renderer already knows how to break a line on. Doing it here rather than by guessing at
    suspicious gaps means the rule is exact: a step with no sample is a hole, whatever its
    neighbours look like.
    """
    by_timestamp = {int(timestamp): value for timestamp, value in pairs}
    grid = []
    moment = start_epoch_seconds
    while moment <= end_epoch_seconds:
        grid.append((moment, by_timestamp.get(moment)))
        moment += step_seconds
    return grid


def get_percentile_range(metric, scope, labels, quantile, start_epoch_seconds,
                         *, end_epoch_seconds, step_seconds, prom_url):
    """Fetch one percentile of a histogram, evaluated at every step across the window.

    histogram_quantile does the work server-side, and the rate() inside it is what makes
    each point describe only its own interval rather than the venue's whole lifetime.

    The lookback given to rate() is twice the step, not the step itself. rate() needs at
    least two samples in its window to return anything, so at a step equal to the scrape
    interval a one-step lookback silently yields gaps; doubling it guarantees overlap at
    the cost of neighbouring points sharing a little data.

    A caveat worth knowing when reading the result: histogram_quantile INTERPOLATES within
    the bucket the percentile falls in. It reports a value the venue may never have
    produced, and its accuracy is entirely a property of how well the bucket bounds suit
    the traffic -- which is why the bounds matter more than the query does.
    """
    selector = f'{metric}{{{labels}, scope="{scope}"}}'
    query = (f'histogram_quantile({quantile}, '
             f'sum by (le) (rate({selector}[{step_seconds * 2}s])))')
    return parse_range_values(
        query_prometheus_range(query, start_epoch_seconds, end_epoch_seconds,
                               step_seconds, prom_url))


def find_bucket_bound_label(metric, scope, labels, ceiling_ns, prom_url):
    """Return the exact `le` label string naming ``ceiling_ns``, or None if none does.

    The label is DISCOVERED rather than formatted from the number, because `le` is a
    string and the match is exact: le="100000" and le="100000.0" name the same latency and
    are different labels. Which of them the exporter writes is a property of the exporter's
    serialiser, not of the value, and getting it wrong returns an empty result that looks
    exactly like a venue with no late orders. Asking Prometheus what labels it actually
    holds cannot be wrong in that way.
    """
    series = query_series(f'{metric}{{{labels}, scope="{scope}"}}', prom_url)
    bounds = {entry["le"] for entry in series if "le" in entry}
    for bound in bounds:
        if bound != "+Inf" and float(bound) == float(ceiling_ns):
            return bound
    return None


def describe_nearest_bounds(metric, scope, labels, ceiling_ns, prom_url):
    """Return the two configured bucket bounds either side of ``ceiling_ns``, as text.

    Used only to explain a ceiling that no bucket bound sits on. Naming the neighbours
    turns "cannot count breaches" into "move the ceiling here, or add a bound there".
    """
    series = query_series(f'{metric}{{{labels}, scope="{scope}"}}', prom_url)
    bounds = sorted(float(entry["le"]) for entry in series
                    if entry.get("le") not in (None, "+Inf"))
    below = [bound for bound in bounds if bound < float(ceiling_ns)]
    above = [bound for bound in bounds if bound > float(ceiling_ns)]
    parts = []
    if below:
        parts.append(f"nearest below {format_latency_ns(below[-1])}")
    if above:
        parts.append(f"nearest above {format_latency_ns(above[0])}")
    return ", ".join(parts) if parts else "no finite bucket bounds configured"


def get_observation_range(metric, scope, labels, start_epoch_seconds,
                          end_epoch_seconds, *, step_seconds, prom_url):
    """Fetch how many observations the histogram recorded in each interval.

    Read from the _count series, which is the same population the percentiles are taken
    from -- so a fall here explains a percentile that went quiet, and rules in or out the
    one cause of an averaged alarm that involves no latency change at all.
    """
    total = f'{metric.replace("_bucket", "_count")}{{{labels}, scope="{scope}"}}'
    query = f'sum(increase({total}[{step_seconds * 2}s]))'
    return parse_range_values(
        query_prometheus_range(query, start_epoch_seconds, end_epoch_seconds,
                               step_seconds, prom_url))


def get_breach_range(metric, scope, labels, bound_label, start_epoch_seconds,
                     *, end_epoch_seconds, step_seconds, prom_url):
    """Fetch how many observations exceeded the ceiling in each interval.

    This is a subtraction of two cumulative bucket counters, not an estimate: everything
    observed, minus everything at or below the ceiling. No interpolation and no percentile
    is involved, so unlike the percentile tracks the answer is EXACT -- which is what makes
    it the right instrument for a question about how many orders were late.
    """
    total = f'{metric.replace("_bucket", "_count")}{{{labels}, scope="{scope}"}}'
    under = f'{metric}{{{labels}, scope="{scope}", le="{bound_label}"}}'
    query = (f'sum(increase({total}[{step_seconds * 2}s])) - '
             f'sum(increase({under}[{step_seconds * 2}s]))')
    return parse_range_values(
        query_prometheus_range(query, start_epoch_seconds, end_epoch_seconds,
                               step_seconds, prom_url))


def get_histogram_counts(metric, scope, sample, labels, prom_url, *, window):
    """Fetch cumulative bucket counts (grouped by 'le') for one histogram series.

    ``window`` selects what the counts mean:
      * "instant" -- the lifetime distribution: the raw cumulative bucket
                     counters as they stand now. Never spuriously empty as long
                     as any observation was ever recorded; ignores ``sample``.
      * "rate"    -- only the observations that landed in the last ``sample``
                     minutes (increase over the window). Reflects current
                     behaviour but is zero when the window is quiet.

    Either way the result is a set of cumulative per-'le' values, so the
    downstream cumulative_to_counts step is identical.
    """
    if window == "instant":
        series = f'{metric}{{{labels}, scope="{scope}"}}'
        # max_over_time INSIDE the aggregation, so it acts on raw samples per series.
        return query_with_stale_fallback(
            f"sum by (le) ({series})",
            f"sum by (le) (max_over_time({series}[{STALE_LOOKBACK_MINUTES}m]))",
            prom_url,
        )
    selector = f'sum by (le) (increase({metric}{{{labels}, scope="{scope}"}}[{sample}m]))'
    return query_prometheus(selector, prom_url)


def get_counter_total(metric, labels, prom_url):
    """Fetch the current absolute value of a counter."""
    result = query_with_stale_fallback(
        f'{metric}{{{labels}}}',
        f'max_over_time({metric}{{{labels}}}[{STALE_LOOKBACK_MINUTES}m])',
        prom_url,
    )
    return float(result[0]["value"][1]) if result else 0.0


def get_counter_rate(metric, sample, labels, prom_url):
    """Fetch a counter's rate (events/sec) over the sample window."""
    result = query_prometheus(f'rate({metric}{{{labels}}}[{sample}m])', prom_url)
    return float(result[0]["value"][1]) if result else 0.0


def get_gauge_value(metric, labels, prom_url):
    """Fetch the current instantaneous gauge value.

    Unlike a counter a gauge can fall, so a stale-window maximum would misreport it.
    It is queried live only: a gauge with no current value is genuinely unknown.
    """
    result = query_prometheus(f'{metric}{{{labels}}}', prom_url)
    return float(result[0]["value"][1]) if result else 0.0


def parse_buckets(results):
    """Convert a Prometheus 'sum by (le)' result into a sorted [(le, value)] list."""
    buckets = [(r["metric"]["le"], float(r["value"][1])) for r in results]
    buckets.sort(key=lambda pair: float("inf") if pair[0] == "+Inf" else float(pair[0]))
    return buckets


def cumulative_to_counts(buckets):
    """Turn cumulative histogram buckets into per-bucket counts."""
    values = []
    prev = 0.0
    for le, val in buckets:
        values.append((le, val - prev))
        prev = val
    return values


def buckets_to_bounds_counts(per_bucket):
    """Map per-bucket [(le, count)] to numeric (bounds, counts) for the renderer.

    The '+Inf' overflow bucket, if it holds anything, is placed at 1.5x the last
    finite bound so tail traffic is visible rather than silently dropped.
    """
    bounds, counts = [], []
    last_finite = None
    overflow = None
    for le, count in per_bucket:
        if le == "+Inf":
            overflow = count
            continue
        bound = float(le)
        bounds.append(bound)
        counts.append(count)
        last_finite = bound
    if overflow:
        bounds.append(last_finite * 1.5 if last_finite is not None else 1.0)
        counts.append(overflow)
    return bounds, counts


def fetch_band_series(spec, labels, prom_url, band_options, hist_filter, *, data):
    """Fetch the percentile-over-time tracks for every histogram a component exposes."""
    step_seconds = band_options["step_seconds"]
    start_epoch_seconds, end_epoch_seconds = resolve_band_window(band_options)
    ceiling_ns = band_options["ceiling_ns"]

    for histogram in histograms_wanted(spec, hist_filter):
        name = histogram["name"]
        series_labels = histogram.get("labels", labels)
        metric, scope = histogram["metric"], histogram["scope"]

        # Every series is placed on the same grid rather than each carrying its own
        # timestamps, so the parallel lists the renderer indexes really are parallel. They
        # are fetched by separate queries and a point missing from one but present in
        # another would otherwise shift a track against its own breach counts.
        tracks, times = [], []
        for quantile, label in BAND_QUANTILES:
            pairs = align_to_step_grid(
                get_percentile_range(metric, scope, series_labels, quantile,
                                     start_epoch_seconds, end_epoch_seconds=end_epoch_seconds,
                                     step_seconds=step_seconds, prom_url=prom_url),
                start_epoch_seconds, end_epoch_seconds, step_seconds)
            if not times:
                times = [timestamp for timestamp, _ in pairs]
            tracks.append((label, [value for _, value in pairs]))

        observations = [value for _, value in align_to_step_grid(
            get_observation_range(metric, scope, series_labels,
                                  start_epoch_seconds, end_epoch_seconds,
                                  step_seconds=step_seconds, prom_url=prom_url),
            start_epoch_seconds, end_epoch_seconds, step_seconds)]

        breaches = None
        if ceiling_ns is not None and times:
            bound_label = find_bucket_bound_label(metric, scope, series_labels,
                                                  ceiling_ns, prom_url)
            if bound_label is None:
                # Refused rather than approximated. The breach count is worth having only
                # because it is exact, and an interpolated one would be a percentile
                # wearing a counter's name.
                print(f"warning: no bucket bound at {format_latency_ns(ceiling_ns)} for "
                      f"'{name}', so orders over the ceiling cannot be counted "
                      f"({describe_nearest_bounds(metric, scope, series_labels, ceiling_ns, prom_url)}). "
                      f"The ceiling line is still drawn.", file=sys.stderr)
            else:
                breaches = [value for _, value in align_to_step_grid(
                    get_breach_range(metric, scope, series_labels, bound_label,
                                     start_epoch_seconds, end_epoch_seconds=end_epoch_seconds,
                                     step_seconds=step_seconds, prom_url=prom_url),
                    start_epoch_seconds, end_epoch_seconds, step_seconds)]

        add_latency_bands(data, name, times, tracks, ceiling_ns, breaches=breaches, observations=observations)


def fetch_from_prometheus(component, sample, prom_url, metrics_requested, hist_filter, *, window,
                          config=None, band_options=None):
    """Query Prometheus for one component and return a populated DashboardData."""
    spec = config[component]
    labels = spec["labels"]

    data = DashboardData()
    set_component(data, component)

    if "histogram" in metrics_requested:
        for histogram in histograms_wanted(spec, hist_filter):
            name = histogram["name"]
            # A histogram may override the component's labels; the comparison view uses
            # that to put one series per gateway on a single figure.
            series_labels = histogram.get("labels", labels)
            per_bucket = cumulative_to_counts(
                parse_buckets(get_histogram_counts(histogram["metric"], histogram["scope"], sample,
                                                   series_labels, prom_url, window=window))
            )
            bounds, counts = buckets_to_bounds_counts(per_bucket)
            add_histogram(data, name, bounds, counts)

    if "bands" in metrics_requested and band_options is not None:
        fetch_band_series(spec, labels, prom_url, band_options, hist_filter, data=data)

    if "counter" in metrics_requested:
        for metric in spec["counters"]:
            total = get_counter_total(metric, labels, prom_url)
            rate = get_counter_rate(metric, sample, labels, prom_url)
            add_counter(data, metric, total, rate)

    if "gauge" in metrics_requested:
        for metric in spec["gauges"]:
            add_gauge(data, metric, get_gauge_value(metric, labels, prom_url))

    return data

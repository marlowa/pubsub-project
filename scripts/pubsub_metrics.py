#!/usr/bin/env python3
# Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
# SPDX-License-Identifier: Apache-2.0
"""Visualise this venue's Prometheus metrics, especially the latency histograms.

Fetch and render can be done in one go, or split across machines: acquire on the
box running the venue, render wherever there is a display.

  1. Fetch and view in one step:

         python3 pubsub_metrics.py --application pubsub --component fix_order_gateway_a --graphic

  2. Compare every order gateway on one figure -- the question
     order_round_trip_nanoseconds exists to answer:

         python3 pubsub_metrics.py --application pubsub --component compare:order_round_trip_nanoseconds --graphic

     The view is named for the metric it compares. 'gateways' is the --demo table's name
     for the same idea, and is not a component that Prometheus discovery ever returns.

  3. Fetch on the venue host, save, and render elsewhere:

         python3 pubsub_metrics.py --application pubsub --component compare:order_round_trip_nanoseconds --output gateways.dash
         python3 pubsub_metrics.py --input gateways.dash --graphic

  4. Track the round trip through the session against a ceiling it must not exceed,
     with the orders that did exceed it counted underneath:

         python3 pubsub_metrics.py --application pubsub --component fix_order_gateway_a \
                 --metrics bands --ceiling 2.5ms --since 480 --graphic

     The band chart needs no new instrumentation -- it is the existing histogram read
     back with a RANGE query instead of an instant one, so Prometheus has been storing
     it all along. Two things it cannot give you, whatever the resolution: a true
     minimum or maximum (the outer buckets are unbounded), and individual outliers as
     points (a histogram keeps counts, not observations).

Three data sources, resolved by the CLI:

  * live Prometheus fetch   (default; needs --component)
  * --input FILE            (replay a saved snapshot; needs --graphic)
  * --demo                  (synthetic data, no Prometheus; with --component,
                            synthesises that component's configured series)

Architecture -- three concerns kept physically separate, with LAZY imports so
each environment only needs what it has:

  * ACQUISITION   produces a DashboardData. Live fetch imports 'requests' only
                  when it runs, so a display-only machine never needs it.
  * SERIALIZATION writes/reads the replayable snapshot file. Pure stdlib.
  * RENDERING     displays a DashboardData. Imports matplotlib/tkinter only when
                  it runs, so the headless fetch+write side never needs them.

Rules:
  - at least one of --graphic or --output is required
  - --input and --output are mutually exclusive
  - --input requires --graphic
  - --component is required when fetching live (no --input, no --demo)

Prometheus is started with the venue by devenv.py; see docs/operations/metrics.md.
"""

import argparse
import sys

from metrics_components import UNSET_APPLICATION, build_demo_component_config, parse_moment_to_epoch_seconds, print_discovered
from metrics_demo import build_demo_dataset
from metrics_snapshot import read_dataset, write_dataset

PROM_URL = "http://localhost:9090"


# =========================================================================== #
# Command-line interface (wires the three layers together)
# =========================================================================== #

def parse_arguments(argv=None):
    """Parse and validate the command line, returning the argparse namespace."""
    parser = argparse.ArgumentParser(
        description="Visualise this venue's Prometheus metrics, especially the latency histograms.",
        formatter_class=argparse.RawDescriptionHelpFormatter,
        epilog=(
            "Compare every order gateway:\n"
            "  pubsub_metrics.py --application pubsub --component gateways --graphic\n"
            "Fetch + save on the venue host:\n"
            "  pubsub_metrics.py --application pubsub --component gateways --output gateways.dash\n"
            "View a saved snapshot elsewhere:\n"
            "  pubsub_metrics.py --input gateways.dash --graphic\n"
        ),
    )
    parser.add_argument("--graphic", action="store_true",
                        help="render the dashboard in a window")
    parser.add_argument("--overlay", action="store_true",
                        help="draw every histogram on ONE axes as step outlines instead of "
                             "separate panels, for comparing distributions directly. Off by "
                             "default: separate panels read better when the series are not "
                             "meant to be compared")
    parser.add_argument("--save-figure", metavar="FILENAME",
                        help="render the dashboard to an image file (PNG/SVG/PDF) instead of "
                             "a window; needs no display, so it works over ssh")
    parser.add_argument("--input", metavar="FILENAME",
                        help="read a saved snapshot and render it (requires --graphic)")
    parser.add_argument("--output", metavar="FILENAME",
                        help="write the acquired data to a replayable snapshot file")
    parser.add_argument("--component",
                        help="component to fetch, or a compare:<metric> view "
                             "(required when fetching live; --list shows what is available). "
                             "Deliberately not a fixed choice list: the valid set is whatever "
                             "Prometheus currently has, not what this script was written knowing")
    parser.add_argument("--list", action="store_true",
                        help="list the components and metrics available, then exit")
    parser.add_argument("--application",
                        help="application label to discover. REQUIRED when reading from "
                             "Prometheus, and deliberately without a default: one script "
                             "serves more than one system, and a default that is right for "
                             "one of them silently produces a confident answer about the "
                             "wrong one. Not needed with --input or --demo")
    parser.add_argument("--sample", type=int, default=5,
                        help="lookback window in minutes for --window rate (default: 5)")
    parser.add_argument("--window", choices=["instant", "rate"], default="instant",
                        help="histogram source: 'instant' = lifetime cumulative distribution "
                             "(default; never spuriously empty), 'rate' = only the last --sample "
                             "minutes of traffic (needs live traffic)")
    parser.add_argument("--prom-url", default=PROM_URL,
                        help=f"Prometheus base URL (default: {PROM_URL})")
    parser.add_argument("--metrics", default="all",
                        help="comma list of histogram,bands,counter,gauge,all (default: all)")
    parser.add_argument("--ceiling", metavar="DURATION",
                        help="latency a round trip is not supposed to exceed, e.g. 2.5ms, "
                             "500us, or a bare nanosecond count. Drawn on the band chart, and "
                             "orders above it counted EXACTLY -- which needs a bucket bound "
                             "sitting on the same value, or the count is refused rather than "
                             "estimated")
    parser.add_argument("--since", type=int, default=60, metavar="MINUTES",
                        help="how far back the band chart reaches (default: 60). Ignored "
                             "when --from is given")
    parser.add_argument("--from", dest="window_start", metavar="WHEN",
                        help="start of the band chart window: HH:MM for today, "
                             "'YYYY-MM-DD HH:MM', a date alone, or an epoch second. Local "
                             "time. Scopes a chart to one run or one incident, which --since "
                             "can only do by arithmetic against the current time")
    parser.add_argument("--to", dest="window_end", metavar="WHEN",
                        help="end of the band chart window (default: now). Same formats as "
                             "--from")
    parser.add_argument("--step", type=int, default=30, metavar="SECONDS",
                        help="band chart resolution (default: 30). Below the scrape interval "
                             "the extra points carry no extra information; much above 60 and a "
                             "burst lasting a minute or two is a single point with no shape")
    parser.add_argument("--hist", action="append", metavar="PATH",
                        help="restrict histograms to this path (repeatable)")
    parser.add_argument("--demo", action="store_true",
                        help="use synthetic data instead of Prometheus; with --component, "
                             "synthesises that component's configured series (for testing)")

    arguments = parser.parse_args(argv)

    if arguments.input and arguments.output:
        parser.error("--input and --output cannot be used together")
    if arguments.input and arguments.demo:
        parser.error("--input and --demo cannot be used together")
    if arguments.input and not (arguments.graphic or arguments.save_figure):
        parser.error("--input requires --graphic or --save-figure")
    if arguments.step < 1:
        parser.error("--step must be at least 1 second")
    if arguments.since < 1:
        parser.error("--since must be at least 1 minute")
    if arguments.window_end is not None and arguments.window_start is None:
        parser.error("--to requires --from")
    for flag, value in (("--from", arguments.window_start), ("--to", arguments.window_end)):
        if value is None:
            continue
        try:
            parse_moment_to_epoch_seconds(value)
        except ValueError as error:
            parser.error(f"{flag}: {error}")
    if arguments.window_start is not None and arguments.window_end is not None:
        if parse_moment_to_epoch_seconds(arguments.window_end) <= parse_moment_to_epoch_seconds(arguments.window_start):
            parser.error("--to must be after --from")
    if arguments.ceiling is not None:
        try:
            parse_duration_ns(arguments.ceiling)
        except ValueError as error:
            parser.error(str(error))
    if arguments.list and not arguments.application:
        parser.error("--application is required for --list, which asks Prometheus what exists")
    if arguments.list:
        return arguments
    if not arguments.graphic and not arguments.output and not arguments.save_figure:
        parser.error("at least one of --graphic, --save-figure or --output is required")
    fetching_live = not arguments.input and not arguments.demo
    if fetching_live and not arguments.component:
        parser.error("--component is required when fetching from Prometheus")
    if fetching_live and not arguments.application:
        parser.error("--application is required when fetching from Prometheus")

    return arguments


def resolve_metrics(text):
    """Turn a --metrics string into a validated set of series kinds."""
    requested = {token.strip().lower() for token in text.split(",")}
    valid = {"histogram", "bands", "counter", "gauge", "all"}
    invalid = requested - valid
    if invalid:
        raise ValueError(f"invalid --metrics value(s): {sorted(invalid)}")
    if "all" in requested:
        return {"histogram", "bands", "counter", "gauge"}
    return requested


DURATION_UNITS_NS = {"ns": 1, "us": 1_000, "ms": 1_000_000, "s": 1_000_000_000}


def parse_duration_ns(text):
    """Parse '2.5ms', '500us', '1s' or a bare nanosecond count into nanoseconds.

    A unit is accepted because the ceiling is a figure someone quotes in milliseconds and
    then has to convert; a bare number is accepted because the configured bucket bounds are
    written in nanoseconds and it must be possible to paste one in unaltered.
    """
    cleaned = text.strip().lower()
    number, multiplier = cleaned, 1
    # Longest unit first, so 'ns'/'us'/'ms' are matched before the 's' they all end with.
    for unit, unit_multiplier in sorted(DURATION_UNITS_NS.items(), key=lambda pair: -len(pair[0])):
        if cleaned.endswith(unit) and len(cleaned) > len(unit):
            number, multiplier = cleaned[: -len(unit)].strip(), unit_multiplier
            break
    # One conversion at the end, covering both the unit and bare forms. Converting inside
    # the loop let a bad number in front of a real unit ('2.5years' -> '2.5year') raise a
    # bare ValueError past this message, and argparse reported it as a float conversion
    # failure naming a string the user never typed.
    try:
        return float(number) * multiplier
    except ValueError:
        raise ValueError(
            f"cannot read '{text}' as a duration: give a bare nanosecond count, "
            f"or a number with one of {', '.join(sorted(DURATION_UNITS_NS))}") from None


def main(argv=None):
    """Acquire, optionally persist, and optionally render; return the process exit status.

    0 for a run that did what was asked, 2 for a named component this application does not
    expose. Returned rather than raised because an unknown component is a usage mistake with
    a list of the right answers attached, not a failure worth a traceback.
    """
    arguments = parse_arguments(argv)
    metrics_requested = resolve_metrics(arguments.metrics)

    # What is available to plot. Prometheus is asked whenever it will be consulted at
    # all -- for --list and for a live fetch -- so the component names come from the
    # venue rather than from this file. Replaying a snapshot needs no such lookup.
    consult_prometheus = arguments.list or not (arguments.input or arguments.demo)
    if consult_prometheus:
        # Deferred: fetching needs requests, which a machine that only replays a snapshot or draws one may not have.
        import metrics_prometheus  # pylint: disable=import-outside-toplevel
        config, source = metrics_prometheus.resolve_component_config(arguments.prom_url, True, arguments.application)
    else:
        config, source = build_demo_component_config(arguments.application or UNSET_APPLICATION), "demo table"

    if arguments.list:
        print_discovered(config, source)
        return 0

    if arguments.component is not None and arguments.component not in config and not arguments.input:
        available = ", ".join(sorted(config)) or "(none)"
        print(f"error: unknown component '{arguments.component}'.\n"
              f"Available ({source}): {available}", file=sys.stderr)
        return 2

    # ACQUISITION: one of three sources.
    if arguments.input:
        data = read_dataset(arguments.input)
    elif arguments.demo:
        data = build_demo_dataset(arguments.component, metrics_requested, arguments.hist, config,
                                  ceiling_ns=(None if arguments.ceiling is None
                                              else parse_duration_ns(arguments.ceiling)))
    else:
        data = metrics_prometheus.fetch_from_prometheus(
            arguments.component, arguments.sample, arguments.prom_url,
            metrics_requested, arguments.hist, window=arguments.window, config=config,
            band_options={
                "since_minutes": arguments.since,
                "window_start": (None if arguments.window_start is None
                                 else parse_moment_to_epoch_seconds(arguments.window_start)),
                "window_end": (None if arguments.window_end is None
                               else parse_moment_to_epoch_seconds(arguments.window_end)),
                "step_seconds": arguments.step,
                "ceiling_ns": (None if arguments.ceiling is None
                               else parse_duration_ns(arguments.ceiling)),
            },
        )

    # An explicit --component overrides the label carried by file/demo data.
    if arguments.component is not None:
        data.component = arguments.component

    # SERIALIZATION: optionally persist it.
    if arguments.output:
        write_dataset(data, arguments.output)
        print(f"wrote {arguments.output}")

    # RENDERING: to a file, to a window, or both.
    if arguments.save_figure or arguments.graphic:
        # Deferred: drawing needs matplotlib, which the machine that only fetches and saves a snapshot may not have.
        import metrics_drawing  # pylint: disable=import-outside-toplevel
        if arguments.save_figure:
            metrics_drawing.save_dashboard(data, arguments.save_figure, overlay=arguments.overlay)
        if arguments.graphic:
            metrics_drawing.show_dashboard(data, overlay=arguments.overlay)

    return 0


if __name__ == "__main__":
    sys.exit(main())

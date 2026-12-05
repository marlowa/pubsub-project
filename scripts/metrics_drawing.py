# Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
# SPDX-License-Identifier: Apache-2.0
"""Drawing a DashboardData: the tables, histograms and latency bands, saved to a file or shown in a window. Needs
matplotlib, and tkinter for the window; only the machine that draws must have them."""

import math
import signal
import time

from metrics_dashboard_data import format_latency_ns


# Vertical space one line of the monospace summary tables occupies, in inches. Ten-point
# text on a ~13-point line is about 0.18in; the margin above covers the descender of the
# last line so it cannot touch the plot beneath it.
TABLE_LINE_HEIGHT_INCHES = 0.20


def format_value(value):
    """Format numbers with thousands separators; floats to one decimal."""
    if isinstance(value, float):
        return f"{value:,.1f}"
    return f"{value:,}"


def ascii_table(title, headers, rows):
    """Return a monospaced ASCII table. First column left-, rest right-aligned."""
    columns = len(headers)
    widths = [
        max([len(headers[column])] + [len(str(row[column])) for row in rows])
        for column in range(columns)
    ]

    def format_row(cells):
        parts = [
            str(cell).ljust(widths[column]) if column == 0 else str(cell).rjust(widths[column])
            for column, cell in enumerate(cells)
        ]
        return "| " + " | ".join(parts) + " |"

    horizontal = "+" + "+".join("-" * (width + 2) for width in widths) + "+"
    lines = [title, horizontal, format_row(headers), horizontal]
    for row in rows:
        lines.append(format_row(row))
    lines.append(horizontal)
    return "\n".join(lines)


def draw_histogram(axis, histogram):
    """Draw one latency histogram on ``axis`` with bars, count line, p99 line."""
    import matplotlib.ticker as mticker  # pylint: disable=import-outside-toplevel

    bounds = histogram["bounds"]
    counts = histogram["counts"]
    name = histogram["name"]

    axis.set_xscale("log")

    # An empty histogram is normal (no traffic in window), not a failure.
    #
    # It is drawn on the SAME x range as a populated one rather than left to matplotlib's
    # default 1..10. On a comparison figure the empty panels are the point of half the
    # exercise -- an idle gateway should read as "this gateway, nothing in it", against the
    # same scale as its neighbour, not as an unrelated chart with a nonsense axis.
    if not any(counts):
        axis.set_ylim(0, 1)
        if bounds:
            axis.set_xlim(bounds[0] / 2.0, bounds[-1] * 1.5)
            axis.set_xlabel("latency (log scale)")
            # Same tick formatting as a populated panel. Two panels side by side, one
            # reading "10us" and the other "10^4", are not being compared -- they are
            # being read as different charts.
            axis.xaxis.set_major_formatter(
                mticker.FuncFormatter(lambda value, _: format_latency_ns(value)))
            axis.xaxis.set_minor_formatter(mticker.NullFormatter())
        axis.set_title(f"{name} (no observations)", fontsize=10, fontweight="bold")
        axis.text(0.5, 0.5, "no observations recorded", transform=axis.transAxes,
                  ha="center", va="center", color="0.45", fontsize=9)
        return

    # Bar widths that look sensible on a log X axis: each bar spans from the
    # previous bound to its own upper bound.
    left_edges = [bounds[0] / 2.0] + bounds[:-1]
    widths = [bound - left for left, bound in zip(left_edges, bounds)]
    centres = [left + width / 2.0 for left, width in zip(left_edges, widths)]

    axis.bar(
        centres, counts, width=widths, align="center",
        color="#4C72B0", edgecolor="#2A2A2A", linewidth=0.5, alpha=0.85,
        label="bucket count",
    )

    axis.set_xlim(bounds[0] / 2.0, bounds[-1] * 1.2)
    axis.set_xlabel("latency (log scale)")
    axis.set_ylabel("bucket count", color="#4C72B0")
    axis.tick_params(axis="y", labelcolor="#4C72B0")
    axis.set_title(name, fontsize=10, fontweight="bold")
    axis.grid(True, which="both", axis="x", linestyle=":", alpha=0.3)

    # Tick labels are nanosecond bounds rendered in ns/us/ms as magnitude suits.
    axis.xaxis.set_major_formatter(mticker.FuncFormatter(lambda value, _: format_latency_ns(value)))
    axis.xaxis.set_minor_formatter(mticker.NullFormatter())

    # Superimposed cumulative-count line on a second Y axis.
    cumulative = []
    running = 0
    for count in counts:
        running += count
        cumulative.append(running)

    right_axis = axis.twinx()
    right_axis.plot(
        bounds, cumulative, color="#DD8452", marker="o", markersize=3,
        linewidth=1.5, label="cumulative count",
    )
    right_axis.set_ylabel("cumulative count", color="#DD8452")
    right_axis.tick_params(axis="y", labelcolor="#DD8452")

    # Legend combining both Y axes, otherwise the twin-axis labels never show.
    bar_handles, bar_labels = axis.get_legend_handles_labels()
    line_handles, line_labels = right_axis.get_legend_handles_labels()
    axis.legend(bar_handles + line_handles, bar_labels + line_labels, fontsize=8, loc="upper left")

    # Red dotted 99th-percentile line -- only when the percentile is known.
    p99 = percentile_bound(histogram, 0.99)
    if p99 is not None:
        axis.axvline(p99, color="red", linestyle=":", linewidth=1.8)
        axis.annotate(
            f"p99 ~ {format_latency_ns(p99)}",
            xy=(p99, max(counts)), xytext=(4, -2), textcoords="offset points",
            color="red", fontsize=8, rotation=90, va="top",
        )


def format_clock_time(epoch_seconds, with_seconds=False):
    """Render an epoch second as local wall-clock HH:MM, or HH:MM:SS for a window of a few minutes.

    Wall clock rather than time elapsed, because the question this chart gets asked is
    "what was happening at 13:00" -- and an axis counting minutes from an arbitrary window
    start cannot be lined up against a market event, an alarm, or anyone's recollection.
    """

    return time.strftime("%H:%M:%S" if with_seconds else "%H:%M", time.localtime(epoch_seconds))


# Lowest percentile palest: the tracks are then read as one distribution widening and
# narrowing rather than as three unrelated lines that happen to share an axis.
BAND_TRACK_COLOURS = ["#8FBCE6", "#4C72B0", "#1F3D63", "#7B2D8E"]
BAND_CEILING_COLOUR = "#C0392B"


BAND_GAP_COLOUR = "#000000"

# Several pixels: thicker than the 1.4 the percentile tracks use, so it reads as a rule
# drawn across the chart rather than as one more line on it.
BAND_GAP_LINEWIDTH = 3.0


def find_measurement_gaps(times, tracks):
    """Return [(start_index, end_index_exclusive)] for stretches where nothing was measured.

    A moment counts as unmeasured only when EVERY track is None there. One percentile
    missing while its siblings have values is not a gap in the data -- it is a percentile
    that could not be derived from a distribution that was recorded -- and marking it as
    one would put a discontinuity on the chart at a moment the venue was being observed
    perfectly well.
    """
    if not times or not tracks:
        return []
    gaps, run_start = [], None
    for index in range(len(times)):
        unmeasured = all(values[index] is None for _, values in tracks if index < len(values))
        if unmeasured and run_start is None:
            run_start = index
        elif not unmeasured and run_start is not None:
            gaps.append((run_start, index))
            run_start = None
    if run_start is not None:
        gaps.append((run_start, len(times)))
    return gaps


def draw_measurement_gaps(axis, times, gaps, step_seconds=None):
    """Mark stretches with no data so the reader cannot read across them as continuous.

    The x axis is time and time did not stop, so a gap is a discontinuity in the DATA, not
    in the axis -- nothing here compresses or breaks the scale. What it must not do is let
    a reader join up either side by eye. Breaking the line, which the tracks already do, is
    not enough on its own: one missing sample in a long window is a few pixels of white
    that reads as ink that happens to be thin.

    Two marks rather than one. The verticals say exactly WHERE observation stopped and
    resumed, which is what matters when correlating against something that happened at a
    known moment. The shading between them says HOW LONG for, which a pair of lines cannot
    -- and without it a ten-minute outage and a one-sample blip draw identically.

    A single-interval gap gets its verticals but no shading: there is no width to fill, and
    a hairline of grey at that scale reads as a rendering artefact rather than as a claim.
    """
    if not gaps:
        return False
    if step_seconds is None:
        step_seconds = (times[1] - times[0]) if len(times) > 1 else 0

    for start_index, end_index in gaps:
        gap_start = times[start_index]
        # The interval described by the last unmeasured sample ends one step later, so the
        # gap reaches the next measured point rather than stopping short of it.
        gap_end = times[end_index] if end_index < len(times) else times[-1] + step_seconds
        if gap_end > gap_start + step_seconds:
            axis.axvspan(gap_start, gap_end, color=BAND_GAP_COLOUR, alpha=0.06, linewidth=0, zorder=0)
        for boundary in (gap_start, gap_end):
            # Deliberately heavier than any data line on the chart. This is not another
            # series competing for attention -- it is a statement that the series stop
            # meaning anything here, and it has to survive being looked at quickly and
            # being scaled down into a report.
            axis.axvline(boundary, color=BAND_GAP_COLOUR, linestyle="-",
                         linewidth=BAND_GAP_LINEWIDTH, alpha=0.85, zorder=5)
    return True


def draw_latency_bands(axis, breach_axis, band):
    """Draw percentiles over time, the ceiling, and the count of orders that exceeded it.

    The two axes answer two different questions and are stacked rather than overlaid
    because their units have nothing to do with each other. The upper one is diagnostic --
    how did the distribution move, and when. The lower one is the compliance answer, and
    it is a COUNT, not a percentile: a p99 sitting under the ceiling still permits one
    order in a hundred above it, which over a session is a large number of late orders. A
    chart that showed only the percentile tracks would let a reader conclude "we were
    inside the limit all day" from a picture that cannot support it.
    """
    from matplotlib.lines import Line2D  # pylint: disable=import-outside-toplevel
    import matplotlib.ticker as mticker  # pylint: disable=import-outside-toplevel

    times = band["times"]
    tracks = band["tracks"]
    ceiling_ns = band["ceiling_ns"]
    breaches = band["breaches"]

    axis.set_yscale("log")
    # Padded off the frame: the title sits directly above the plot area, and with no gap it
    # reads as part of the chart's border rather than as a label for it.
    axis.set_title(band["name"], fontsize=10, fontweight="bold", pad=10)

    if not times or not any(any(value is not None for value in values) for _, values in tracks):
        axis.text(0.5, 0.5, "no observations recorded", transform=axis.transAxes,
                  ha="center", va="center", color="0.45", fontsize=9)
        axis.set_title(f"{band['name']} (no observations)", fontsize=10, fontweight="bold")
        return

    # Shade between the outermost tracks first, so the lines sit on top of it. Gaps are
    # segmented rather than bridged: an interval with no traffic must not be spanned by a
    # band implying the venue was measured throughout.
    if len(tracks) >= 2:
        low_values, high_values = tracks[0][1], tracks[-1][1]
        segment_x, segment_low, segment_high = [], [], []
        for index, moment in enumerate(times):
            low, high = low_values[index], high_values[index]
            if low is None or high is None:
                if segment_x:
                    axis.fill_between(segment_x, segment_low, segment_high,
                                      color=BAND_TRACK_COLOURS[1], alpha=0.18, linewidth=0)
                segment_x, segment_low, segment_high = [], [], []
                continue
            segment_x.append(moment)
            segment_low.append(low)
            segment_high.append(high)
        if segment_x:
            axis.fill_between(segment_x, segment_low, segment_high,
                              color=BAND_TRACK_COLOURS[1], alpha=0.18, linewidth=0)

    # 'post', not the default: a percentile derived from the interval beginning at times[i]
    # describes that interval, so it must be held forward across it rather than sloped
    # towards the next point as though the venue had been sampled continuously.
    for index, (label, values) in enumerate(tracks):
        colour = BAND_TRACK_COLOURS[min(index, len(BAND_TRACK_COLOURS) - 1)]
        axis.step(times, [float("nan") if value is None else value for value in values],
                  where="post", color=colour, linewidth=1.4, label=label)

    if ceiling_ns is not None:
        axis.axhline(ceiling_ns, color=BAND_CEILING_COLOUR, linestyle="--", linewidth=1.6)
        # Anchored to the right-hand end of the line and given a background. Sitting at the
        # left end it overprinted whatever the percentiles were doing at the start of the
        # window, and a chart that opens with its p99 near the ceiling -- which is the case
        # worth looking at -- is exactly the one where the label became unreadable.
        axis.annotate(f"ceiling {format_latency_ns(ceiling_ns)}",
                      xy=(times[-1], ceiling_ns), xytext=(-4, 4), textcoords="offset points",
                      ha="right", va="bottom",
                      color=BAND_CEILING_COLOUR, fontsize=8, fontweight="bold",
                      bbox={"facecolor": "white", "edgecolor": "none",
                            "boxstyle": "round,pad=0.2", "alpha": 0.75})

    gaps = find_measurement_gaps(times, tracks)
    step_seconds = (times[1] - times[0]) if len(times) > 1 else None
    marked = draw_measurement_gaps(axis, times, gaps, step_seconds)

    axis.set_xlim(times[0], times[-1])
    axis.set_ylabel("latency (log scale)")
    axis.grid(True, which="major", axis="both", linestyle=":", alpha=0.3)
    axis.yaxis.set_major_formatter(
        mticker.FuncFormatter(lambda value, _: format_latency_ns(value)))
    axis.yaxis.set_minor_formatter(mticker.NullFormatter())
    # A log axis is labelled only at powers of ten. When the values span fewer than three of them, as a run whose round
    # trips all fall between 100us and 1ms does, few labels or none fall where the tracks are, and the lowest tracks are
    # read against nothing; so the steps in between are labelled too, more of them the narrower the range.
    measured = [value for _, values in tracks for value in values if value is not None and value > 0]
    if measured:
        lowest_power, highest_power = math.ceil(math.log10(min(measured))), math.floor(math.log10(max(measured)))
        powers_inside = max(0, highest_power - lowest_power + 1)
        if powers_inside < 3:
            steps = (2.0, 3.0, 5.0) if powers_inside == 0 else (2.0, 5.0)
            axis.yaxis.set_minor_locator(mticker.LogLocator(base=10, subs=steps))
            axis.yaxis.set_minor_formatter(mticker.FuncFormatter(lambda value, _: format_latency_ns(value)))
    # A chart of a load that lasted only an interval or two has no shape to show, and says so rather than leaving a
    # reader to wonder why it is nearly all grey.
    intervals_measured = sum(1 for index in range(len(times)) if any(values[index] is not None for _, values in tracks))
    if intervals_measured < 5:
        axis.text(0.5, 0.5, f"the load filled only {intervals_measured} interval(s) of the chart: too short to show how latency moved",
                  transform=axis.transAxes, ha="center", va="center", color="0.35", fontsize=8,
                  bbox={"facecolor": "white", "edgecolor": "none", "alpha": 0.8})

    # The gap marker goes in the legend with the tracks. An unexplained black rule across
    # someone else's chart invites a guess, and the likeliest guess -- an annotation of some
    # event -- is the opposite of what it means.
    handles, labels = axis.get_legend_handles_labels()
    if marked:
        handles.append(Line2D([], [], color=BAND_GAP_COLOUR, linewidth=BAND_GAP_LINEWIDTH, alpha=0.85))
        labels.append("no data")
    axis.legend(handles, labels, fontsize=8, loc="upper left", framealpha=0.9,
                ncol=len(tracks) + (1 if marked else 0))

    draw_breach_counts(breach_axis, times, breaches, ceiling_ns, band["observations"],
                       gaps=gaps, step_seconds=step_seconds)


BAND_VOLUME_COLOUR = "#6B7280"


def draw_breach_counts(axis, times, breaches, ceiling_ns, observations, *, gaps=None, step_seconds=None):
    """Draw orders over the ceiling, and how many orders there were, beneath the percentiles.

    The two share this axis because they are both counts per interval, and because they are
    only useful together. Breaches alone cannot distinguish "nothing was late" from "almost
    nothing was sent", and those call for opposite responses.
    """
    import matplotlib.ticker as mticker  # pylint: disable=import-outside-toplevel

    # Same marks on this panel. It shares the x axis with the percentiles above and has the
    # same blind spot: a bar chart with nothing drawn at a moment looks exactly like a bar
    # chart with a zero there, and "no order breached the ceiling" is a different claim from
    # "nothing was measured".
    if gaps:
        draw_measurement_gaps(axis, times, gaps, step_seconds)

    axis.set_xlim(times[0], times[-1])
    axis.set_xlabel("time")
    # Seconds on the clock for a window of a few minutes, or every label reads the same minute.
    with_seconds = len(times) > 1 and times[-1] - times[0] < 600
    axis.xaxis.set_major_formatter(
        mticker.FuncFormatter(lambda value, _: format_clock_time(value, with_seconds)))
    axis.tick_params(axis="y", labelsize=8)

    if ceiling_ns is not None and breaches:
        width = (times[1] - times[0]) if len(times) > 1 else 1.0
        heights = [0.0 if value is None else value for value in breaches]
        axis.bar(times, heights, width=width, align="edge",
                 color=BAND_CEILING_COLOUR, alpha=0.85, linewidth=0, label="over ceiling")
        axis.set_ylabel("over ceiling", fontsize=8, color=BAND_CEILING_COLOUR)
        axis.tick_params(axis="y", labelcolor=BAND_CEILING_COLOUR)
        axis.grid(True, axis="y", linestyle=":", alpha=0.3)
        # Backed by an opaque box. The bars it describes are drawn in the same axes, and a
        # breach spike tall enough to reach this line hid the leading digits -- turning
        # 720,354 into a legible and entirely wrong 20,354. A count that misreports itself
        # by an order of magnitude to a glancing reader is worse than no count.
        axis.annotate(
            f"{sum(heights):,.0f} orders over {format_latency_ns(ceiling_ns)} in this window",
            xy=(0.995, 0.92), xycoords="axes fraction", ha="right", va="top",
            fontsize=8, color=BAND_CEILING_COLOUR, fontweight="bold", zorder=5,
            bbox={"facecolor": "white", "edgecolor": "0.85",
                  "boxstyle": "round,pad=0.25", "alpha": 0.95})
    else:
        # No ceiling means no breach question was asked; say so rather than showing an
        # empty axis that reads as a measured zero.
        axis.set_yticks([])
        axis.text(0.5, 0.72,
                  "no ceiling given -- pass --ceiling to count orders over the limit",
                  transform=axis.transAxes, ha="center", va="center", color="0.45", fontsize=8)

    if not observations:
        return
    volume_axis = axis.twinx()
    volume_axis.step(times, [0.0 if value is None else value for value in observations],
                     where="post", color=BAND_VOLUME_COLOUR, linewidth=1.0, alpha=0.9)
    volume_axis.set_ylabel("orders", fontsize=8, color=BAND_VOLUME_COLOUR)
    volume_axis.tick_params(axis="y", labelsize=8, labelcolor=BAND_VOLUME_COLOUR)
    # From zero, always. On a volume axis an autoscaled floor turns a 10% dip into a
    # cliff, which is the misreading this line was added to prevent.
    volume_axis.set_ylim(0, max(value for value in observations if value is not None) * 1.15)


def percentile_bound(histogram, fraction):
    """Return the bucket bound at cumulative ``fraction``, or None if unknown."""
    counts = histogram["counts"]
    total = sum(counts)
    if total == 0:
        return None
    target = total * fraction
    running = 0
    for bound, count in zip(histogram["bounds"], counts):
        running += count
        if running >= target:
            return bound
    return None


def summary_title(data):
    """Title describing what the figure actually shows.

    A component with no histogram is not a latency distribution, and saying it is invites
    the reader to look for one. The matching engine exposes counters only.
    """
    if data.histograms or data.bands:
        return f"Latency Distribution: {data.component}"
    return f"Metrics: {data.component}"


def draw_overlay(axis, histograms):
    """Draw every histogram on one axes, as step outlines rather than bars.

    Filled bars cannot be overlaid -- whichever is drawn last hides the others -- so each
    series becomes an outline of its bucket counts. That is the shape comparison actually
    needs: where each distribution sits and how wide it is, on one x scale.

    Only the counts axis is drawn. The per-series cumulative line that the panel view
    superimposes on a second y axis would be four more curves on an axis whose scale
    means something different, which is how a comparison figure becomes unreadable.

    Series with no observations are named beneath the legend rather than plotted. Drawing a
    flat zero line for them would suggest a measured zero, which is a different claim from
    having measured nothing.
    """
    from matplotlib.lines import Line2D  # pylint: disable=import-outside-toplevel
    import matplotlib.ticker as mticker  # pylint: disable=import-outside-toplevel

    axis.set_xscale("log")

    populated = [h for h in histograms if any(h["counts"])]
    empty = [h["name"] for h in histograms if not any(h["counts"])]

    bounds_seen = []
    for histogram in populated:
        bounds = histogram["bounds"]
        counts = histogram["counts"]
        bounds_seen.extend(bounds)
        # 'pre', not 'post': a bucket count belongs to the interval ENDING at its bound,
        # so the value must be held from the previous bound up to this one. With 'post' the
        # whole distribution is drawn one bucket to the right of where it happened, which
        # looks entirely plausible and is wrong by a factor of the bucket ratio.
        line, = axis.step(bounds, counts, where="pre", linewidth=1.8, label=histogram["name"])
        percentile = percentile_bound(histogram, 0.99)
        if percentile is not None:
            axis.axvline(percentile, color=line.get_color(), linestyle=":", linewidth=1.2, alpha=0.8)

    if not bounds_seen:
        # Every series empty: keep the axis meaningful using whatever bounds were fetched.
        for histogram in histograms:
            bounds_seen.extend(histogram["bounds"])

    if bounds_seen:
        axis.set_xlim(min(bounds_seen) / 2.0, max(bounds_seen) * 1.5)

    axis.set_xlabel("latency (log scale)")
    axis.set_ylabel("bucket count")
    axis.grid(True, which="both", axis="x", linestyle=":", alpha=0.3)
    axis.xaxis.set_major_formatter(mticker.FuncFormatter(lambda value, _: format_latency_ns(value)))
    axis.xaxis.set_minor_formatter(mticker.NullFormatter())

    # Empty series go in the LEGEND, as greyed entries, rather than as a caption laid over
    # the plot -- a caption lands on whatever happens to be drawn there. Naming them at all
    # matters: "this gateway recorded nothing" is a result, and a legend that simply omitted
    # them would leave the reader to notice an absence.
    handles, labels = axis.get_legend_handles_labels()
    for name in empty:
        handles.append(Line2D([], [], color="0.6", linestyle=":", linewidth=1.2))
        labels.append(f"{name} (none)")
    if handles:
        axis.legend(handles, labels, fontsize=9, loc="upper left", framealpha=0.9)
    if populated:
        axis.set_title("dotted verticals mark each series' p99", fontsize=9, color="0.35")


def assemble_figure_bands(table_height, chart_height, histogram_height):
    """Lay out the figure's horizontal bands, skipping the kinds this figure has none of.

    Each argument is that band's height in inches, or None if it is not wanted. Returns
    the heights actually used plus each band's row index, so a figure showing only some of
    the four kinds reserves no blank paper where the others would have gone.
    """
    heights, indices = [], []
    for height in (table_height, chart_height, histogram_height):
        if height is None:
            indices.append(None)
            continue
        indices.append(len(heights))
        heights.append(height)
    # A figure with nothing on it still needs one row to hang its title from.
    if not heights:
        heights.append(1.2)
    return heights, indices[0], indices[1], indices[2]


def build_figure(data, overlay=False):
    """Build and return the matplotlib Figure for the whole dashboard.

    Layout: the counter and gauge tables sit across the top, then the histograms fill a
    two-column grid beneath them.

    The tables come first because they are the summary -- how many orders, at what rate --
    and a reader wants that before the distributions. They are also short, so putting them
    in a column beside the histograms left most of that column empty and pushed the
    histograms into a single narrow strip.

    Two columns rather than one because these histograms are meant to be compared: four
    gateways stacked vertically cannot be seen at once on any normal screen, which defeats
    the point of drawing them together.

    Band charts get a band of their own between the tables and the histograms, one per row
    at full width, each split into a tall percentile axis and a short breach-count axis
    sharing its X. They are not gridded two-up like the histograms: their X axis is a
    trading session, and half a figure width leaves each interval a couple of pixels --
    at which point a five-minute excursion and a single glitch look identical.
    """
    # Deferred: pyplot takes its backend when first imported, and save_dashboard chooses Agg before it is.
    import matplotlib.pyplot as plt  # pylint: disable=import-outside-toplevel

    histograms = data.histograms
    bands = data.bands
    # Overlaying is one axes however many series there are.
    if overlay and histograms:
        columns, rows = 1, 1
    else:
        columns = 1 if len(histograms) <= 1 else 2
        rows = (len(histograms) + columns - 1) // columns

    # The table block is sized to its content rather than given a fixed share, so a
    # component with no counters or gauges does not reserve a band of blank paper.
    counter_rows = [(name, f"{total:,.0f}", f"{rate:,.1f}") for name, total, rate in data.counters]
    gauge_rows = [(name, format_value(value)) for name, value in data.gauges]
    table_text = (
        ascii_table("COUNTERS", ["NAME", "TOTAL", "RATE/s"], counter_rows)
        + "\n\n"
        + ascii_table("GAUGES", ["NAME", "VALUE"], gauge_rows)
    )
    # Measured from the text that will actually be drawn, not estimated from the row
    # counts: the tables carry headings, borders and a separator whose number is a
    # property of ascii_table, and guessing it too low ran the last line of the gauges
    # table into the first histogram's title.
    table_line_count = table_text.count("\n") + 1
    # Neither counters nor gauges means no table band at all. Two header-only frames
    # announcing columns with nothing under them read as a fetch that failed, which is a
    # different claim from not having asked for them (--metrics bands, say).
    show_tables = bool(counter_rows or gauge_rows)
    table_height_inches = (
        max(1.2, TABLE_LINE_HEIGHT_INCHES * table_line_count + 0.3) if show_tables else 0.0)
    # No histograms at all is a normal shape -- the matching engine exposes counters only --
    # and it must not reserve a band of blank paper below the tables.
    histogram_height_inches = (4.6 if overlay else 3.6) * rows
    band_height_inches = 4.4 * len(bands)

    # A band chart needs width for its time axis, so its presence sets a floor on the
    # figure width even when there is only one histogram column beside it.
    figure_width_inches = 7.5 * columns
    if bands:
        figure_width_inches = max(figure_width_inches, 13.0)

    band_heights, table_band, chart_band, histogram_band = assemble_figure_bands(
        table_height_inches if show_tables else None,
        band_height_inches if bands else None,
        histogram_height_inches if rows else None,
    )

    figure = plt.figure(figsize=(figure_width_inches, sum(band_heights)))
    if len(band_heights) == 1:
        outer = figure.add_gridspec(1, 1)
    else:
        outer = figure.add_gridspec(
            len(band_heights), 1, height_ratios=band_heights, hspace=0.35 / max(rows, 1),
        )
    # Room for the suptitle reserved in INCHES, not as a fraction of the figure. A fraction
    # that suits a four-panel figure leaves a bands-only one with its title sitting on top
    # of the first panel's, because the two differ in height by a factor of four.
    #
    # A band chart needs more of it than the others. Its own axes title sits beneath the
    # suptitle, so that strip has to hold two lines of bold text rather than one, and 0.45in
    # left the second printing on the top of the plot frame.
    title_reserve_inches = 0.8 if bands else 0.45
    outer.update(top=1.0 - title_reserve_inches / sum(band_heights))

    # --- summary tables, across the full width ---
    if table_band is not None:
        text_axis = figure.add_subplot(outer[table_band])
        text_axis.axis("off")
        text_axis.text(
            0.0, 1.0, table_text, family="monospace", fontsize=10,
            va="top", ha="left", transform=text_axis.transAxes,
        )

    # --- band charts, full width, percentiles above their breach counts ---
    # The percentile axes are kept on the figure so an interactive session can attach a
    # cursor readout to them. A saved figure ignores this; it is a list of axes, not a
    # behaviour, so nothing about the static render changes.
    figure.band_percentile_axes = []
    if chart_band is not None:
        chart_grid = outer[chart_band].subgridspec(len(bands), 1, hspace=0.45)
        for index, band in enumerate(bands):
            pair = chart_grid[index, 0].subgridspec(2, 1, height_ratios=[3.0, 1.0], hspace=0.08)
            percentile_axis = figure.add_subplot(pair[0, 0])
            breach_axis = figure.add_subplot(pair[1, 0], sharex=percentile_axis)
            percentile_axis.tick_params(axis="x", labelbottom=False)
            draw_latency_bands(percentile_axis, breach_axis, band)
            figure.band_percentile_axes.append((percentile_axis, band))

    # --- histograms, in a grid beneath ---
    if histogram_band is None:
        figure.suptitle(summary_title(data), fontsize=14, fontweight="bold")
        return figure

    inner = outer[histogram_band].subgridspec(rows, columns, wspace=0.32, hspace=0.55)
    if overlay:
        draw_overlay(figure.add_subplot(inner[0, 0]), histograms)
    else:
        for index, histogram in enumerate(histograms):
            axis = figure.add_subplot(inner[index // columns, index % columns])
            draw_histogram(axis, histogram)

    # A trailing odd panel would otherwise be drawn as an empty framed box that reads as a
    # histogram with nothing in it -- which is a meaningful state here, so it must not be
    # counterfeited by a layout artefact.
    for index in range(len(histograms), rows * columns):
        blank = figure.add_subplot(inner[index // columns, index % columns])
        blank.axis("off")

    figure.suptitle(summary_title(data), fontsize=14, fontweight="bold")
    return figure


def save_dashboard(data, path, overlay=False):
    """Render ``data`` to an image file, with no display required.

    Selecting the Agg backend before pyplot is imported is what makes this work on a
    headless box: the venue's host may well have no X display, and the figure is often
    wanted for a report rather than for looking at once.
    """
    # Deferred, as the backend must be chosen before pyplot is first imported.
    import matplotlib  # pylint: disable=import-outside-toplevel
    matplotlib.use("Agg")
    figure = build_figure(data, overlay=overlay)
    figure.savefig(path, dpi=110, bbox_inches="tight", facecolor="white")
    print(f"wrote {path}")


def band_step_has_data(band, moment):
    """Whether the band chart has any observation at the step nearest ``moment``.

    The series are evaluated onto the full step grid with None where Prometheus returned
    nothing, so an interval in which the venue was not running is present on the x axis as
    a gap rather than absent from it. A pointer over that gap has a perfectly good x and y,
    and reporting the y as a latency would state a value for a period that was never
    measured -- the same fault as drawing a line across it.
    """
    times = band["times"]
    if not times:
        return False
    nearest = min(range(len(times)), key=lambda index: abs(times[index] - moment))
    return any(values[nearest] is not None for _, values in band["tracks"])


def attach_band_cursor_readout(figure):
    """Track the pointer over each band chart and report what is under it.

    A strip along the top of each band chart, above the legend, showing the time of day and
    the latency at the cursor. It answers the question the chart otherwise cannot: a log
    axis labels decades, so a peak between two gridlines has no value a reader can name --
    which is how a p99 of 5s was read as 1s off this very chart.

    Interactive only. A saved figure has no pointer, so nothing calls this and the static
    render is unchanged. That matters because the venue host may have no display at all,
    which is why --save-figure exists.

    Only the percentile axes are live. The breach axis beneath shares their x, so a reading
    taken there would be a latency the pointer is not over.
    """
    if not getattr(figure, "band_percentile_axes", None):
        return

    idle_text = "move the pointer over the chart to read a value"
    readouts = {}
    for axis, band in figure.band_percentile_axes:
        # Inside the axes, at the very top, with the legend moved down to sit beneath it.
        # Putting the strip in the margin above the axes instead requires padding the axes
        # title out of its way, and that pushes the title into the figure's suptitle -- two
        # bold lines overprinting each other.
        legend = axis.get_legend()
        if legend is not None:
            legend.set_bbox_to_anchor((0.0, 0.88), transform=axis.transAxes)

        # A background box, because the strip sits over the plot area and the tallest
        # spikes reach the top of it. Without one the text and a peak overprint each other
        # at the moment the reader is trying to identify that peak.
        label = axis.text(
            0.008, 0.985, idle_text, transform=axis.transAxes, ha="left", va="top",
            fontsize=9, color="0.35", family="monospace",
            bbox={"facecolor": "white", "edgecolor": "0.8", "boxstyle": "round,pad=0.3",
                  "alpha": 0.9},
        )
        readouts[axis] = (label, band)

    def on_move(event):
        changed = False
        for axis, (label, band) in readouts.items():
            if event.inaxes is not axis or event.xdata is None or event.ydata is None:
                text, colour = idle_text, "0.35"
            elif not band_step_has_data(band, event.xdata):
                # Says which instant, and that nothing was observed there. Silence would be
                # read as the readout having failed rather than as an absence of data.
                text = f"{format_clock_time(event.xdata)}    no data at this time"
                colour = "0.45"
            else:
                text = (f"{format_clock_time(event.xdata)}    "
                        f"{format_latency_ns(event.ydata)}")
                colour = "0.15"
            if label.get_text() != text:
                label.set_text(text)
                label.set_color(colour)
                changed = True
        # Redrawn only when the text actually differs. The pointer generates events far
        # faster than the figure can be redrawn, and repainting on every one of them makes
        # the window lag behind the mouse.
        if changed:
            figure.canvas.draw_idle()

    figure.canvas.mpl_connect("motion_notify_event", on_move)


def show_dashboard(data, overlay=False):
    """Render ``data`` in a scrollable tkinter window."""
    # Deferred: only the window needs tkinter, and a machine that only saves charts may not have it.
    import tkinter as tk  # pylint: disable=import-outside-toplevel
    # Deferred: pyplot takes its backend when first imported, and save_dashboard chooses Agg before it is.
    import matplotlib.pyplot as plt  # pylint: disable=import-outside-toplevel
    # Deferred with tkinter, which it needs.
    from matplotlib.backends.backend_tkagg import FigureCanvasTkAgg  # pylint: disable=import-outside-toplevel

    figure = build_figure(data, overlay=overlay)

    root = tk.Tk()
    root.title(summary_title(data))

    # The figure's full pixel extent -- the scroll region covers all of it so
    # nothing is ever clipped regardless of window size.
    width_px = int(figure.get_figwidth() * figure.dpi)
    height_px = int(figure.get_figheight() * figure.dpi)

    # Open wide enough to show the whole figure width (table included) but never
    # larger than the screen.
    scrollbar_allowance = 24
    window_width = min(width_px + scrollbar_allowance, root.winfo_screenwidth() - 80)
    window_height = min(height_px + scrollbar_allowance, root.winfo_screenheight() - 120)
    root.geometry(f"{window_width}x{window_height}")

    scroll_canvas = tk.Canvas(root, background="white")
    h_scroll = tk.Scrollbar(root, orient=tk.HORIZONTAL, command=scroll_canvas.xview)
    v_scroll = tk.Scrollbar(root, orient=tk.VERTICAL, command=scroll_canvas.yview)
    scroll_canvas.configure(xscrollcommand=h_scroll.set, yscrollcommand=v_scroll.set)

    h_scroll.pack(side=tk.BOTTOM, fill=tk.X)
    v_scroll.pack(side=tk.RIGHT, fill=tk.Y)
    scroll_canvas.pack(side=tk.LEFT, fill=tk.BOTH, expand=True)

    figure_canvas = FigureCanvasTkAgg(figure, master=scroll_canvas)
    # After the canvas exists -- the readout connects to it -- and before the first draw,
    # so the strip is present in the initial paint rather than appearing on first movement.
    attach_band_cursor_readout(figure)
    figure_canvas.draw()
    figure_widget = figure_canvas.get_tk_widget()
    figure_widget.configure(width=width_px, height=height_px)

    scroll_canvas.create_window((0, 0), window=figure_widget, anchor="nw")

    # A right-hand margin beyond the figure keeps the horizontal thumb partial,
    # so the scrollbar is visibly active and draggable on launch even when the
    # whole figure already fits. The margin is plain white canvas.
    horizontal_scroll_margin = int(width_px * 0.20)
    scroll_canvas.configure(scrollregion=(0, 0, width_px + horizontal_scroll_margin, height_px))

    def on_vertical_scroll(event):
        scroll_canvas.yview_scroll(int(-event.delta / 120) or (-1 if event.num == 4 else 1), "units")

    def on_horizontal_scroll(event):
        scroll_canvas.xview_scroll(int(-event.delta / 120) or (-1 if event.num == 4 else 1), "units")

    scroll_canvas.bind_all("<MouseWheel>", on_vertical_scroll)
    scroll_canvas.bind_all("<Shift-MouseWheel>", on_horizontal_scroll)
    scroll_canvas.bind_all("<Button-4>", on_vertical_scroll)
    scroll_canvas.bind_all("<Button-5>", on_vertical_scroll)

    # Ctrl-C handling: a SIGINT handler tears the window down, and a periodic
    # timer keeps the interpreter regaining control so the signal is delivered.
    def shutdown(*_):
        root.quit()

    signal.signal(signal.SIGINT, shutdown)
    root.protocol("WM_DELETE_WINDOW", shutdown)

    def keep_alive():
        root.after(200, keep_alive)

    root.after(200, keep_alive)

    try:
        root.mainloop()
    except KeyboardInterrupt:
        shutdown()
    finally:
        root.destroy()
        plt.close(figure)

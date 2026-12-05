# Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
# SPDX-License-Identifier: Apache-2.0
"""Writing a DashboardData to a snapshot file and reading it back, so that it can be fetched on one machine and drawn on
another. Only the standard library."""

import shlex

from metrics_dashboard_data import DashboardData, add_counter, add_gauge, add_histogram, add_latency_bands, set_component


# =========================================================================== #
# SERIALIZATION  (DashboardData <-> replayable snapshot file; pure stdlib)
# =========================================================================== #
#
# Each non-comment line is one builder call: the first field is a function name, the rest are its arguments. Fields
# are separated by spaces and quoted as a POSIX shell would quote them (shlex.quote), so that a name with spaces in it,
# such as the histogram "order round trip", stays one field; a field that needs no quoting, which is every number and
# every name without spaces, is written as it stands, and a file written before names were quoted reads the same.
# Numeric lists are comma-joined; an empty (no-data) histogram uses "-" so that every line of a kind has the same
# number of fields.

def _number_to_text(value):
    """Serialise an int or float losslessly (int stays int, float stays float)."""
    return repr(value)


def _text_to_number(text):
    """Parse a token to int where possible, otherwise float."""
    try:
        return int(text)
    except ValueError:
        return float(text)


def _numbers_to_text(values):
    return ",".join(_number_to_text(value) for value in values) if values else "-"


def _text_to_numbers(text):
    return [] if text == "-" else [_text_to_number(token) for token in text.split(",")]


# A percentile track carries None where an interval had no traffic to take a percentile
# of, which is a different fact from a zero and has to survive the round trip.
_ABSENT = "~"


def _optional_numbers_to_text(values):
    if not values:
        return "-"
    return ",".join(_ABSENT if value is None else _number_to_text(value) for value in values)


def _text_to_optional_numbers(text):
    if text == "-":
        return []
    return [None if token == _ABSENT else _text_to_number(token) for token in text.split(",")]


# The labelled tracks need a separator the comma-joined values do not already use, and a
# second one between a label and its values. Semicolon and colon, not tab: a tab delimiter
# is invisible in every editor and survives exactly until something reformats the file.
def _tracks_to_text(tracks):
    if not tracks:
        return "-"
    return ";".join(f"{label}:{_optional_numbers_to_text(values)}" for label, values in tracks)


def _text_to_tracks(text):
    if text == "-":
        return []
    tracks = []
    for part in text.split(";"):
        label, _, values = part.partition(":")
        tracks.append((label, _text_to_optional_numbers(values)))
    return tracks


def write_dataset(data, path):
    """Write ``data`` to ``path`` as a sequence of replayable builder calls."""
    calls = []
    calls.append(["set_component", data.component])
    for histogram in data.histograms:
        calls.append([
            "add_histogram",
            histogram["name"],
            _numbers_to_text(histogram["bounds"]),
            _numbers_to_text(histogram["counts"]),
        ])
    for band in data.bands:
        calls.append([
            "add_latency_bands",
            band["name"],
            _numbers_to_text(band["times"]),
            _tracks_to_text(band["tracks"]),
            _ABSENT if band["ceiling_ns"] is None else _number_to_text(band["ceiling_ns"]),
            _optional_numbers_to_text(band["breaches"]),
            _optional_numbers_to_text(band["observations"]),
        ])
    for name, total, rate in data.counters:
        calls.append(["add_counter", name, _number_to_text(total), _number_to_text(rate)])
    for name, value in data.gauges:
        calls.append(["add_gauge", name, _number_to_text(value)])
    lines = ["# prometheus metrics snapshot -- replayable call transcript"]
    lines += [" ".join(shlex.quote(field) for field in call) for call in calls]

    with open(path, "w", encoding="utf-8") as handle:
        handle.write("\n".join(lines) + "\n")


# Each replay function takes the DashboardData being rebuilt and the list of text fields that follow the function's
# name on one line of the transcript, and unpacks the fields itself; a line with the wrong number of fields raises
# ValueError, which read_dataset reports with the file and line.

def _replay_set_component(data, fields):
    (name,) = fields
    set_component(data, name)


def _replay_add_histogram(data, fields):
    name, bounds, counts = fields
    add_histogram(data, name, _text_to_numbers(bounds), _text_to_numbers(counts))


def _replay_add_latency_bands(data, fields):
    name, times, tracks, ceiling, breaches, observations = fields
    add_latency_bands(
        data, name, _text_to_numbers(times), _text_to_tracks(tracks),
        None if ceiling == _ABSENT else _text_to_number(ceiling),
        breaches=_text_to_optional_numbers(breaches),
        observations=_text_to_optional_numbers(observations),
    )


def _replay_add_counter(data, fields):
    name, total, rate = fields
    add_counter(data, name, _text_to_number(total), _text_to_number(rate))


def _replay_add_gauge(data, fields):
    name, value = fields
    add_gauge(data, name, _text_to_number(value))


REPLAY_DISPATCH = {
    "set_component": _replay_set_component,
    "add_histogram": _replay_add_histogram,
    "add_latency_bands": _replay_add_latency_bands,
    "add_counter": _replay_add_counter,
    "add_gauge": _replay_add_gauge,
}


def read_dataset(path):
    """Rebuild a DashboardData by replaying the calls recorded in ``path``."""
    data = DashboardData()
    with open(path, "r", encoding="utf-8") as handle:
        for line_number, raw_line in enumerate(handle, start=1):
            line = raw_line.rstrip("\n")
            if not line or line.startswith("#"):
                continue
            function_name, *arguments = shlex.split(line)
            handler = REPLAY_DISPATCH.get(function_name)
            if handler is None:
                raise ValueError(f"{path}:{line_number}: unknown function {function_name!r}")
            try:
                handler(data, arguments)
            except (TypeError, ValueError) as error:
                raise ValueError(f"{path}:{line_number}: bad arguments for {function_name!r}: {error}") from error
    return data

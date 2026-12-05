# Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
# SPDX-License-Identifier: Apache-2.0
"""A DashboardData written to a snapshot file by metrics_snapshot.py reads back as the same DashboardData. Needs only
the standard library, so it runs on every machine, the build hosts included."""


import pytest

import metrics_dashboard_data as data_model
import metrics_snapshot


def a_dashboard():
    """A DashboardData with one of everything a snapshot holds: a histogram whose name has spaces, an empty
    histogram, a set of latency bands with a gap in a track, a counter and a gauge."""
    data = data_model.DashboardData()
    data_model.set_component(data, "fix_order_gateway_a")
    data_model.add_histogram(data, "order round trip", [1000, 10000, 100000], [5, 0, 2])
    data_model.add_histogram(data, "nothing yet", [], [])
    data_model.add_latency_bands(data, "order round trip", [1_800_000_000, 1_800_000_030], [("p50", [12000.0, None]), ("p99", [90000.5, 81000.0])],
                                 ceiling_ns=2_500_000, breaches=[0, 3], observations=[100, 120])
    data_model.add_counter(data, "orders received", 220, 7.5)
    data_model.add_gauge(data, "sessions", 3)
    return data


def test_a_snapshot_reads_back_as_the_dashboard_it_was_written_from(tmp_path):
    """Everything written is read back, each name, number and absent value as it was."""
    written = a_dashboard()
    path = tmp_path / "snapshot.dash"
    metrics_snapshot.write_dataset(written, path)
    read = metrics_snapshot.read_dataset(path)
    assert read.component == written.component
    assert read.histograms == written.histograms
    assert read.bands == written.bands
    assert read.counters == written.counters
    assert read.gauges == written.gauges


def test_a_name_with_spaces_is_quoted_so_that_it_stays_one_field(tmp_path):
    """A name with spaces in it is written quoted, which the reader sees as one field; every other field is written as
    it stands."""
    path = tmp_path / "snapshot.dash"
    metrics_snapshot.write_dataset(a_dashboard(), path)
    histogram_line = next(line for line in path.read_text(encoding="utf-8").splitlines() if line.startswith("add_histogram"))
    assert histogram_line == "add_histogram 'order round trip' 1000,10000,100000 5,0,2"


def test_a_snapshot_written_before_names_were_quoted_still_reads(tmp_path):
    """A file whose names have no spaces, written before fields were quoted, reads as it always did."""
    path = tmp_path / "old.dash"
    path.write_text("# prometheus metrics snapshot -- replayable call transcript\nset_component matching_engine_primary\n"
                    "add_histogram apply 1000,2000 4,1\nadd_counter orders 9 0.5\n", encoding="utf-8")
    read = metrics_snapshot.read_dataset(path)
    assert read.component == "matching_engine_primary"
    assert read.histograms == [{"name": "apply", "bounds": [1000, 2000], "counts": [4, 1]}]
    assert read.counters == [("orders", 9, 0.5)]


def test_a_line_with_the_wrong_number_of_fields_is_refused_naming_the_file_and_line(tmp_path):
    """A line of a snapshot whose function is given too few fields is refused, and the error gives the file, the line
    number and the function."""
    path = tmp_path / "short.txt"
    path.write_text("# prometheus metrics snapshot -- replayable call transcript\nadd_gauge sessions\n", encoding="utf-8")
    with pytest.raises(ValueError, match=r"short\.txt:2: bad arguments for 'add_gauge'"):
        metrics_snapshot.read_dataset(path)

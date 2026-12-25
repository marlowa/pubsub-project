# Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
# SPDX-License-Identifier: Apache-2.0
"""Tests for the clang-tidy summary difference script."""

import pytest

import sca_diff
from sca_common import ScaError


def test_read_summary_file_reports_filename_for_malformed_line(tmp_path):
    """A malformed summary reports the input filename and line instead of a traceback."""
    summary_file = tmp_path / "malformed-summary.txt"
    summary_file.write_text("not a by-file summary line\n", encoding="utf-8")

    with pytest.raises(ScaError) as error:
        sca_diff.read_summary_file(str(summary_file))

    assert str(summary_file) in str(error.value)
    assert "line 1" in str(error.value)


def test_report_file_differences_compares_counts_as_numbers(tmp_path, capsys):
    """An increase from seven to fourteen violations is reported as worse."""
    previous_file = tmp_path / "previous-summary.txt"
    current_file = tmp_path / "current-summary.txt"
    previous_file.write_text("example.cpp|[example-check]:7\n", encoding="utf-8")
    current_file.write_text("example.cpp|[example-check]:14\n", encoding="utf-8")

    previous_summary = sca_diff.read_summary_file(str(previous_file))["example.cpp"]
    current_summary = sca_diff.read_summary_file(str(current_file))["example.cpp"]
    sca_diff.report_file_differences("example.cpp", previous_summary, current_summary)

    assert capsys.readouterr().out == "Error: example.cpp [example-check] is worse, was 7, is now 14\n"


def test_read_summary_file_reports_non_numeric_count(tmp_path):
    """A non-numeric violation count produces a useful error."""
    summary_file = tmp_path / "invalid-count-summary.txt"
    summary_file.write_text("example.cpp|[example-check]:many\n", encoding="utf-8")

    with pytest.raises(ScaError, match="invalid count"):
        sca_diff.read_summary_file(str(summary_file))

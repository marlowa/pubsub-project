# Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
# SPDX-License-Identifier: Apache-2.0
"""Tests for the order in which ha_test.py runs its scenarios, and for the times it keeps from one run to the next."""

from pathlib import Path

import pytest

from scenario_order import ScenarioTimes


def test_with_nothing_recorded_the_order_is_unchanged_and_no_time_is_given(tmp_path: Path) -> None:
    """The first run on a machine has nothing to go by, so it keeps the order it is given and estimates nothing."""
    times = ScenarioTimes(tmp_path / "times.json")
    assert times.in_order([3, 1, 2]) == [3, 1, 2]
    assert times.seconds_for([1, 2]) is None


def test_the_named_then_the_failed_then_the_new_then_the_longest(tmp_path: Path) -> None:
    """Each of the four groups comes before the next, and what an earlier run recorded is read back from the file."""
    path = tmp_path / "var" / "times.json"
    earlier = ScenarioTimes(path)
    for number, seconds, passed in ((1, 10.0, True), (2, 500.0, True), (3, 60.0, False), (4, 90.0, True), (5, 20.0, True)):
        earlier.record(number, seconds, passed)
    times = ScenarioTimes(path)
    assert times.in_order([1, 2, 3, 4, 5, 6]) == [3, 6, 2, 4, 5, 1]
    assert times.in_order([1, 2, 3, 4, 5, 6], first=[5, 1]) == [5, 1, 3, 6, 2, 4]


def test_a_failure_does_not_shorten_the_time_recorded(tmp_path: Path) -> None:
    """A scenario that stops early because it failed keeps its earlier, longer time, and one that passes takes its new one."""
    times = ScenarioTimes(tmp_path / "times.json")
    times.record(7, 120.0, True)
    times.record(7, 5.0, False)
    assert times.seconds_for([7]) == 120.0
    times.record(7, 30.0, True)
    assert times.seconds_for([7]) == 30.0


def test_a_scenario_never_run_is_taken_to_need_the_median(tmp_path: Path) -> None:
    """The estimate counts every scenario still to run, including one of which nothing is known."""
    times = ScenarioTimes(tmp_path / "times.json")
    for number, seconds in ((1, 10.0), (2, 40.0), (3, 500.0)):
        times.record(number, seconds, True)
    assert times.seconds_for([1, 9]) == 50.0


@pytest.mark.parametrize("contents", ["", "[1, 2]", '{"1": 5}', '{"one": {"seconds": 1, "passed": true}}', '{"1": {"seconds": 1}}'])
def test_a_file_that_cannot_be_read_counts_as_empty(tmp_path: Path, contents: str) -> None:
    """A damaged file costs the order and the estimate, not the run, and the next result replaces it."""
    path = tmp_path / "times.json"
    path.write_text(contents, encoding="utf-8")
    times = ScenarioTimes(path)
    assert times.seconds_for([1]) is None
    times.record(1, 12.0, True)
    assert ScenarioTimes(path).seconds_for([1]) == 12.0

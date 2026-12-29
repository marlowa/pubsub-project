# Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
# SPDX-License-Identifier: Apache-2.0
"""
scenario_order.py -- the order in which ha_test.py runs its scenarios, and how long the ones still to run will take.

A run of every scenario takes hours, so the scenarios most likely to fail are run first. How long each scenario took, and
whether it passed, is kept in a file from one run to the next, and the order is:

1. the scenarios named on the command line with --first, which is for those that test what has just been changed;
2. those that failed when they were last run;
3. those never run before, or of which nothing is recorded;
4. the rest, the longest first.

Scenarios run one at a time, so the order does not change how long a whole run takes.
"""

from __future__ import annotations

import json
import statistics
from collections.abc import Sequence
from dataclasses import asdict, dataclass
from pathlib import Path


@dataclass
class LastRun:
    """How a scenario went when it was last run: how many seconds it took and whether it passed."""
    seconds: float
    passed: bool


class ScenarioTimes:
    """How long each scenario took and whether it passed when it was last run, kept in a JSON file.

    A file that is missing, or cannot be read as one of these, counts as holding nothing: what is lost is a good order and
    an estimate, which the next run makes again, so it is no reason to refuse to run the scenarios.
    """

    def __init__(self, path: Path) -> None:
        self._path = path
        self._last_runs: dict[int, LastRun] = {}
        try:
            stored = json.loads(path.read_text(encoding="utf-8"))
            self._last_runs = {int(number): LastRun(float(run["seconds"]), bool(run["passed"])) for number, run in stored.items()}
        except (OSError, ValueError, KeyError, TypeError, AttributeError):
            pass

    def record(self, number: int, seconds: float, passed: bool) -> None:
        """Records that scenario @p number has just been run, and writes the file.

        A scenario that fails can stop long before its end, so the time of an earlier run is kept if it was longer.
        """
        earlier = self._last_runs.get(number)
        if not passed and earlier is not None:
            seconds = max(seconds, earlier.seconds)
        self._last_runs[number] = LastRun(round(seconds, 1), passed)
        self._path.parent.mkdir(parents=True, exist_ok=True)
        # Written whole under another name and then renamed, so that a run stopped part-way never leaves half a file.
        being_written = self._path.with_suffix(".being_written")
        being_written.write_text(json.dumps({str(key): asdict(run) for key, run in sorted(self._last_runs.items())}, indent=1) + "\n", encoding="utf-8")
        being_written.replace(self._path)

    def in_order(self, numbers: Sequence[int], first: Sequence[int] = ()) -> list[int]:
        """The scenarios @p numbers in the order they are to be run, those in @p first before all others and in the order
        given there. Scenarios with nothing to choose between them stay in the order of @p numbers."""
        def place(number: int) -> tuple[int, float]:
            if number in first:
                return 0, first.index(number)
            last_run = self._last_runs.get(number)
            if last_run is None:
                return 2, 0.0
            return (3, -last_run.seconds) if last_run.passed else (1, 0.0)
        return sorted(numbers, key=place)

    def seconds_for(self, numbers: Sequence[int]) -> float | None:
        """How many seconds the scenarios @p numbers are expected to take, one after another, or None when no time is
        recorded for any scenario. One never run before is taken to need the median of the times recorded."""
        if not self._last_runs:
            return None
        median = statistics.median(run.seconds for run in self._last_runs.values())
        return sum(self._last_runs[number].seconds if number in self._last_runs else median for number in numbers)

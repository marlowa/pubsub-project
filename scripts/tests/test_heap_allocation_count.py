# Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
# SPDX-License-Identifier: Apache-2.0
"""What scripts/heap_allocation_count.py makes of the threads' counts when it compares them with the expectations."""
from pathlib import Path

import heap_allocation_count

EXPECTATIONS = """
[[thread]]
program    = "sequencer"
thread     = "seqReactor"
most_calls = 0
why        = "it carries every order"
"""


def failures_for(calls_by_thread: dict[tuple[str, str], int], directory: Path) -> list[str]:
    """What compare() says of @p calls_by_thread against EXPECTATIONS."""
    path = directory / "expectations.toml"
    path.write_text(EXPECTATIONS, encoding="utf-8")
    return heap_allocation_count.compare(calls_by_thread, path)


def test_a_thread_that_made_no_calls_passes(tmp_path: Path) -> None:
    """The thread is in the report, with no calls."""
    assert not failures_for({("sequencer", "seqReactor"): 0}, tmp_path)


def test_a_thread_that_made_a_call_fails(tmp_path: Path) -> None:
    """One call is one more than is allowed."""
    assert "1 calls, more than the 0 allowed" in failures_for({("sequencer", "seqReactor"): 1}, tmp_path)[0]


def test_a_thread_in_no_report_fails(tmp_path: Path) -> None:
    """A thread that was renamed, or a program that wrote no report, is not taken for a thread that made no calls."""
    assert "no thread seqReactor" in failures_for({("sequencer", "SequencerThread"): 0}, tmp_path)[0]

# Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
# SPDX-License-Identifier: Apache-2.0
"""Tests for release_check.py's record of a full release check: it is written only when every stage ran and passed on
one commit, because release_notes_for_github.py will not write a release's text without it."""

import json

import pytest

import release_check

COMMIT = "0123456789abcdef0123456789abcdef01234567"


@pytest.fixture(name="records")
def fixture_records(tmp_path, monkeypatch):
    """Records are written under @p tmp_path, and the commit checked out is COMMIT throughout."""
    monkeypatch.setattr(release_check, "RECORD_DIRECTORY", tmp_path)
    monkeypatch.setattr(release_check, "head_commit", lambda: COMMIT)
    return tmp_path


def results(passed: bool = True, leave_out: str | None = None) -> list[release_check.StageResult]:
    """A result for every stage of the release check except @p leave_out, each passed if @p passed."""
    return [release_check.StageResult(name, passed, "", 1.0) for name, _, _ in release_check.STAGES if name != leave_out]


def test_the_thread_sanitizer_stage_is_one_of_the_release_checks_stages():
    """The race check is a stage of every release check."""
    assert "tsan" in [name for name, _, _ in release_check.STAGES]


def test_a_full_passed_release_check_writes_a_record_of_its_commit_and_every_stage(records):
    """When every stage ran and passed, the record names the commit and lists every stage."""
    assert release_check.report(results(), COMMIT) == 0
    written = json.loads((records / f"{COMMIT}.json").read_text(encoding="utf-8"))
    assert written["commit"] == COMMIT
    assert [stage["name"] for stage in written["stages"]] == [name for name, _, _ in release_check.STAGES]


def test_a_release_check_that_left_out_a_stage_writes_no_record(records):
    """A run without the ThreadSanitizer stage, as with --quick or --skip tsan, passes but writes no record."""
    assert release_check.report(results(leave_out="tsan"), COMMIT) == 0
    assert not list(records.iterdir())


def test_a_failed_release_check_writes_no_record(records):
    """A run in which a stage failed writes no record."""
    assert release_check.report(results(passed=False), COMMIT) == 1
    assert not list(records.iterdir())


def test_a_release_check_during_which_the_commit_changed_writes_no_record(records, monkeypatch):
    """If the commit checked out at the end is not the one at the start, it is not known what was checked."""
    monkeypatch.setattr(release_check, "head_commit", lambda: "f" * 40)
    assert release_check.report(results(), COMMIT) == 0
    assert not list(records.iterdir())

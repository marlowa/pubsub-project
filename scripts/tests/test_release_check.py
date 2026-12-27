# Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
# SPDX-License-Identifier: Apache-2.0
"""Tests for release_check.py's record of a full release check: it is written only when every stage has passed on one
commit, in one run or several, because release_notes_for_github.py will not write a release's text without it."""

import json
import os
import subprocess
import sys
import time
from pathlib import Path

import pytest

import release_check

COMMIT = "0123456789abcdef0123456789abcdef01234567"


@pytest.fixture(name="records")
def fixture_records(tmp_path, monkeypatch):
    """Records are written under @p tmp_path, and the commit checked out is COMMIT throughout."""
    monkeypatch.setattr(release_check, "RECORD_DIRECTORY", tmp_path)
    monkeypatch.setattr(release_check, "PASSES_DIRECTORY", tmp_path / "passes")
    monkeypatch.setattr(release_check, "head_commit", lambda: COMMIT)
    return tmp_path


def results(passed: bool = True, leave_out: str | None = None) -> list[release_check.StageResult]:
    """A result for every stage of the release check except @p leave_out, each passed if @p passed."""
    return [release_check.StageResult(name, passed, "", 1.0) for name, _, _ in release_check.STAGES if name != leave_out]


def test_the_thread_sanitizer_stage_is_one_of_the_release_checks_stages():
    """The race check is a stage of every release check."""
    assert "tsan" in [name for name, _, _ in release_check.STAGES]


def check(stage_results: list[release_check.StageResult], commit: str = COMMIT) -> int:
    """Notes each of @p stage_results on @p commit, as run_stage does, then reports, as a run of those stages does."""
    for result in stage_results:
        release_check.note_result(commit, result)
    return release_check.report(stage_results, commit)


def record_of(records: Path, commit: str = COMMIT) -> Path:
    """Where the record of @p commit is written."""
    return records / f"{commit}.json"


def test_a_full_passed_release_check_writes_a_record_of_its_commit_and_every_stage(records):
    """When every stage ran and passed, the record names the commit and lists every stage."""
    assert check(results()) == 0
    written = json.loads(record_of(records).read_text(encoding="utf-8"))
    assert written["commit"] == COMMIT
    assert [stage["name"] for stage in written["stages"]] == [name for name, _, _ in release_check.STAGES]


def test_a_release_check_that_left_out_a_stage_writes_no_record(records):
    """A run without the ThreadSanitizer stage, as with --quick or --skip tsan, passes but writes no record."""
    assert check(results(leave_out="tsan")) == 0
    assert not record_of(records).exists()


def test_a_failed_release_check_writes_no_record(records):
    """A run in which a stage failed writes no record."""
    assert check(results(passed=False)) == 1
    assert not record_of(records).exists()


def test_a_release_check_during_which_the_commit_changed_writes_no_record(records, monkeypatch):
    """If the commit checked out at the end is not the one at the start, it is not known what was checked."""
    for result in results():
        release_check.note_result(COMMIT, result)
    monkeypatch.setattr(release_check, "head_commit", lambda: "f" * 40)
    assert release_check.report(results(), COMMIT) == 0
    assert not record_of(records).exists()


def test_stages_that_passed_in_two_runs_on_one_commit_write_its_record(records):
    """A run that passed every stage but the ha stage writes no record; a later run of only the ha stage, on the same
    commit, then completes it."""
    assert check(results(leave_out="ha")) == 0
    assert not record_of(records).exists()
    assert check([release_check.StageResult("ha", True, "", 1.0)]) == 0
    written = json.loads(record_of(records).read_text(encoding="utf-8"))
    assert [stage["name"] for stage in written["stages"]] == [name for name, _, _ in release_check.STAGES]


def test_a_stage_passed_on_another_commit_does_not_count(records):
    """Passes are kept for each commit: the ha stage passing on another commit leaves this one incomplete."""
    assert check(results(leave_out="ha")) == 0
    release_check.note_result("e" * 40, release_check.StageResult("ha", True, "", 1.0))
    assert check([]) == 0
    assert not record_of(records).exists()


def test_a_stage_that_fails_after_passing_on_a_commit_no_longer_counts_as_passed(records):
    """A stage that passes and later fails on the same commit fails only some of the time; its pass is removed."""
    assert check(results(leave_out="ha")) == 0
    release_check.note_result(COMMIT, release_check.StageResult("tsan", False, "", 1.0))
    assert check([release_check.StageResult("ha", True, "", 1.0)]) == 0
    assert not record_of(records).exists()
    assert "tsan" in release_check.stages_not_passed(COMMIT)


def test_a_stage_run_while_tracked_files_differ_from_the_commit_is_not_noted(records, monkeypatch):
    """A pass with tracked files edited is a pass of something that is not the commit, so it is not noted for it."""
    monkeypatch.setattr(release_check, "OUTPUT_DIRECTORY", records / "output")
    monkeypatch.setattr(release_check, "PROJECT_ROOT", records.parent)
    monkeypatch.setattr(release_check, "tracked_files_unchanged", lambda: False)
    result = release_check.run_stage("ha", lambda _args: (True, ""), "passes", None, COMMIT)
    assert result.ok
    assert "ha" in release_check.stages_not_passed(COMMIT)


def test_the_clang_tidy_stage_is_one_of_the_release_checks_stages():
    """The comparison with the clang-tidy baseline is a stage of every release check."""
    assert "clang-tidy" in [name for name, _, _ in release_check.STAGES]


def sca_diff_report(tmp_path, previous: str, current: str) -> str:
    """What scripts/sca_diff.py prints comparing a by-file summary holding @p previous with one holding @p current."""
    previous_file = tmp_path / "previous.txt"
    current_file = tmp_path / "current.txt"
    previous_file.write_text(previous, encoding="utf-8")
    current_file.write_text(current, encoding="utf-8")
    script = Path(__file__).resolve().parent.parent / "sca_diff.py"
    completed = subprocess.run([sys.executable, str(script), f"--previous={previous_file}", f"--current={current_file}"],
                               capture_output=True, text=True, check=True)
    return completed.stdout


BASELINE = "a.cpp|[readability-x]:2:2\nb.cpp|[readability-y]:1:1\n"


@pytest.mark.parametrize("current", [
    "a.cpp|[readability-x]:3:3\nb.cpp|[readability-y]:1:1\n",
    "a.cpp|[readability-x]:2;[readability-z]:1:3\nb.cpp|[readability-y]:1:1\n",
    "a.cpp|[readability-x]:2:2\nb.cpp|[readability-y]:1:1\nc.cpp|[readability-x]:1:1\n",
], ids=["a count went up", "a check is new in a file", "a file is new"])
def test_a_clang_tidy_warning_the_baseline_does_not_have_is_a_regression(tmp_path, current):
    """Each kind of worsening sca_diff.py reports is found by the stage."""
    assert release_check.clang_tidy_regressions(sca_diff_report(tmp_path, BASELINE, current))


@pytest.mark.parametrize("current", [
    BASELINE,
    "a.cpp|[readability-x]:1:1\nb.cpp|[readability-y]:1:1\n",
    "a.cpp|[readability-x]:2:2\n",
], ids=["unchanged", "a count went down", "a file is clean"])
def test_the_same_or_fewer_clang_tidy_warnings_are_no_regression(tmp_path, current):
    """The baseline or better passes."""
    assert not release_check.clang_tidy_regressions(sca_diff_report(tmp_path, BASELINE, current))


@pytest.mark.parametrize("text", [
    "the list holds 388 entries. 72 bugs are open, 4 of them high severity.",
    "the list holds 388 entries, of which 72\nbugs are open, 4 of them high\nseverity.",
], ids=["on one line", "broken across lines"])
def test_the_open_bugs_sentence_is_found_wherever_its_lines_break(text):
    """Prose is wrapped, so the sentence giving the open bugs is found and read however its lines are broken."""
    match = release_check.OPEN_BUGS_SENTENCE.search(text)
    assert match is not None
    assert match.groups() == ("72", "4")


def test_a_stage_keeps_the_full_output_of_its_commands(tmp_path, monkeypatch):
    """Each command a stage runs has all it printed kept in the stage's own file, not only the last lines reported."""
    monkeypatch.setattr(release_check, "OUTPUT_DIRECTORY", tmp_path)
    monkeypatch.setattr(release_check, "PROJECT_ROOT", tmp_path.parent)
    many_lines = "\n".join(f"line {number}" for number in range(100))

    def stage(_args):
        code, out = release_check.run([sys.executable, "-c", f"print({many_lines!r})"])
        return code == 0, release_check.tail(out, 3)

    result = release_check.run_stage("example", stage, "prints a hundred lines", None, "")
    assert result.ok
    assert "line 0" not in result.detail
    kept = (tmp_path / "example.log").read_text(encoding="utf-8")
    assert "line 0\n" in kept and "line 99\n" in kept
    assert release_check.STAGE_OUTPUT["file"] is None


def test_a_stage_writes_its_commands_output_to_its_file_while_they_run(tmp_path, monkeypatch):
    """The command finds what it has already printed in the stage's file before it ends, so a long stage can be
    followed as it runs. It looks for a line that is exactly what it printed, because the file also holds the command,
    whose text contains the same words."""
    monkeypatch.setattr(release_check, "OUTPUT_DIRECTORY", tmp_path)
    monkeypatch.setattr(release_check, "PROJECT_ROOT", tmp_path.parent)
    kept_in = tmp_path / "example.log"
    reads_itself = ("import pathlib, sys\n"
                    "print('printed early', flush=True)\n"
                    f"sys.exit(0 if 'printed early' in pathlib.Path({str(kept_in)!r}).read_text().splitlines() else 3)\n")

    def stage(_args):
        code, out = release_check.run([sys.executable, "-c", reads_itself])
        return code == 0, out

    assert release_check.run_stage("example", stage, "finds its own output", None, "").ok


def test_a_command_cut_off_by_its_time_limit_has_everything_it_started_stopped(tmp_path):
    """A command that runs too long is stopped with every process it started, as ha_test.py's venue components are."""
    child_pid_file = tmp_path / "child.pid"
    starts_a_child = ("import subprocess, sys, time, pathlib\n"
                      "child = subprocess.Popen([sys.executable, '-c', 'import time; time.sleep(300)'])\n"
                      f"pathlib.Path({str(child_pid_file)!r}).write_text(str(child.pid))\n"
                      "time.sleep(300)\n")
    code, out = release_check.run([sys.executable, "-c", starts_a_child], timeout=2)
    assert code == 124
    assert "timed out" in out
    child_pid = int(child_pid_file.read_text())
    for _ in range(50):
        try:
            os.kill(child_pid, 0)
        except ProcessLookupError:
            return
        time.sleep(0.1)
    os.kill(child_pid, 9)
    pytest.fail(f"process {child_pid}, started by the command that was cut off, was still running")

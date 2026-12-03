# Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
# SPDX-License-Identifier: Apache-2.0
"""
scenario_scripts.py -- what the scripts that run numbered test scenarios, ha_test.py and auth_service_test.py, share:
their progress lines, their command-line arguments for choosing scenarios and the install, and the lines that report
each scenario's result and the result of the whole run.

ha_test.py's suite is read by people and by the watches that follow a run, which look for the line "RESULT  : PASS" or
"RESULT  : FAIL", so the form of those lines is fixed.
"""

from __future__ import annotations

import argparse
from datetime import datetime

_RULE = "=" * 60


def log(message: str) -> None:
    """Prints @p message with the time of day before it, flushed, so that output sent to a file or a pipe can be read as
    the run goes."""
    print(f"[{datetime.now().strftime('%H:%M:%S')}] {message}", flush=True)


def scenario_number_or_all(value: str):
    """The --scenario argument @p value: "all", or a scenario number. Raises argparse.ArgumentTypeError for anything
    else, so that argparse reports it."""
    if value == "all":
        return "all"
    try:
        return int(value)
    except ValueError as error:
        raise argparse.ArgumentTypeError(f"'{value}' is not a valid scenario number or 'all'") from error


def add_install_prefix_argument(parser: argparse.ArgumentParser) -> None:
    """Adds to @p parser the optional positional argument naming the install to test, "installed" by default."""
    parser.add_argument("prefix", nargs="?", default="installed", metavar="install_prefix",
                        help="Path to the cmake install prefix (default: installed)")


def log_scenario_result(passed: bool, number: int, description: str, details: list[str] | None = None) -> None:
    """Logs, between two rules, whether scenario @p number, described by @p description, passed, and then each line of
    @p details."""
    log("")
    log(_RULE)
    log(f"  RESULT  : {'PASS' if passed else 'FAIL'}")
    log(f"  scenario: {number} — {description}")
    for line in details or []:
        log(line)
    log(_RULE)


def log_summary(results: list[tuple[int, str, bool]], expected_to_fail: set[int] | None = None) -> None:
    """Logs, when more than one scenario ran, how many of @p results passed, how many failed as they were expected to,
    and how many failed, and then each scenario's outcome. Each result is the scenario's number, its short name, and
    whether it passed; a scenario whose number is in @p expected_to_fail, and which is reported as passed, failed as
    expected."""
    if len(results) < 2:
        return
    expected = expected_to_fail or set()
    passed_count = sum(1 for number, _, passed in results if passed and number not in expected)
    expected_count = sum(1 for number, _, passed in results if passed and number in expected)
    failed_count = len(results) - passed_count - expected_count
    log("")
    log(_RULE)
    log(f"SUMMARY: of {len(results)} scenarios, {passed_count} passed, {expected_count} failed as expected, {failed_count} failed")
    for number, name, passed in results:
        status = ("EXPECTED FAILURE" if number in expected else "PASS") if passed else "FAIL"
        log(f"  Scenario {number:2d} ({name}): {status}")
    if failed_count:
        log(f"{failed_count} scenario(s) FAILED")
    log(_RULE)

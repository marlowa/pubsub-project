#!/usr/bin/env python3
# Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
# SPDX-License-Identifier: Apache-2.0
"""
check_order_events.py -- read what the order activity recorder has published to Kafka, and check it.

It runs the Java program java/order-event-checker, which reads the events as any consumer outside the venue would, and reports every
event that is missing, out of order or different from an earlier copy of itself (docs/pubsub/oar_external_stream.md, section 11). It
starts where its last run stopped, and stops when no event has come for a while.

An event is only known to be missing if the checker is told which execution reports have to have one, because the sequence numbers
have gaps. --expected names a file of their ExecIDs (tag 17), one to a line, and --trading-day says which day they belong to.

The exit status is 0 if nothing was wrong, 1 if something was, and 2 if the events could not be checked.

Usage:
    ./scripts/check_order_events.py --env environments/dev.toml
    ./scripts/check_order_events.py --env environments/dev.toml --expected exec_ids.txt --trading-day 20261216
"""

from __future__ import annotations

import argparse
import os
import subprocess
import sys
from pathlib import Path

import devenv
import kafka_administration

SECTION = "order_event_checker"
COULD_NOT_CHECK = 2


def checker_command(env: dict, install_dir: Path, idle_seconds: int, expected: tuple[int, Path] | None) -> list[str]:
    """The command that runs the checker. expected is a trading day and a file of ExecIDs."""
    settings = env[SECTION]
    command = ["java", "-Dlogback.configurationFile=logback_command_line.xml", "-jar", str(install_dir / settings["jar"]),
               str(install_dir / settings["config"]), str(install_dir / "schemas" / "declared" / "OrderEvent.avsc"), str(idle_seconds)]
    if expected is not None:
        command += [str(expected[0]), str(expected[1].resolve())]
    return command


def checker_environment(env: dict) -> dict[str, str]:
    """This process's environment variables, with the checker's passwords."""
    return {**os.environ, **{variable: kafka_administration.required_password(env, variable) for variable in env[SECTION]["passwords"]}}


def run_checker(env: dict, install_dir: Path, idle_seconds: int, expected: tuple[int, Path] | None = None) -> subprocess.CompletedProcess:
    """Runs the checker until no event has come for idle_seconds. What it says, on either output, is in the result's stdout."""
    return subprocess.run(checker_command(env, install_dir, idle_seconds, expected), env=checker_environment(env), text=True,
                          stdout=subprocess.PIPE, stderr=subprocess.STDOUT, check=False)


def main() -> int:
    """Reads the command line and runs the checker."""
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--env", type=Path, required=True, help="the environment file")
    parser.add_argument("--install-dir", type=Path, help="the install directory, if it is not the one the environment file names")
    parser.add_argument("--idle-seconds", type=int, default=5, help="how long no event has to come before the checker stops (default: 5)")
    parser.add_argument("--expected", type=Path, help="a file of the ExecIDs that have to have an event, one to a line")
    parser.add_argument("--trading-day", type=int, help="the trading day of those ExecIDs, as yyyymmdd")
    args = parser.parse_args()
    if (args.expected is None) != (args.trading_day is None):
        parser.error("--expected and --trading-day are given together, or neither is")
    env = devenv.load_env(args.env)
    if SECTION not in env:
        print(f"error: {args.env} has no section [{SECTION}]", file=sys.stderr)
        return COULD_NOT_CHECK
    install_dir = args.install_dir.resolve() if args.install_dir else devenv.resolve_paths(env)[0]
    try:
        result = run_checker(env, install_dir, args.idle_seconds, None if args.expected is None else (args.trading_day, args.expected))
    except kafka_administration.KafkaError as error:
        print(f"error: {error}", file=sys.stderr)
        return COULD_NOT_CHECK
    print(result.stdout, end="")
    return result.returncode


if __name__ == "__main__":
    sys.exit(main())

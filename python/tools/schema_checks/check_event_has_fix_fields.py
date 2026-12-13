#!/usr/bin/env python3
# Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
# SPDX-License-Identifier: Apache-2.0

"""Checks that OrderEvent, which the venue publishes outside itself, has every field of the FIX messages it is made from, the
new order and the execution report, except those left out on purpose. The rules are in section 5.3 of
docs/pubsub/oar_external_stream.md. Every build runs it before compiling anything."""

import argparse
import sys
from pathlib import Path

import tomllib

# The build runs this script with the python directory on PYTHONPATH, where the dsl and fix_dictionary packages are.
from dsl.fix_coverage import problems_with_fix_fields
from dsl.loader import load
from dsl.validator import Validator
from fix_dictionary.parser import parse_dictionaries

PROJECT_ROOT = Path(__file__).resolve().parents[3]
EVENT = "OrderEvent"
# The execution report is what the recorder receives. The order is checked too, so that a field added to it is not forgotten
# in the report.
FIX_MESSAGES = ["NewOrderSingle", "ExecutionReport"]


def main() -> int:
    """Makes the check."""
    parser = argparse.ArgumentParser(description="Check that OrderEvent has every field of the venue's FIX new order and execution report, except "
                                                 "those listed as left out on purpose.")
    recorder = PROJECT_ROOT / "applications" / "order_activity_recorder"
    parser.add_argument("--event-dsl", type=Path, default=recorder / "order_events.dsl", help="the DSL file that declares OrderEvent")
    parser.add_argument("--left-out", type=Path, default=recorder / "fix_fields_left_out.toml", help="the list of fields left out, with the reasons")
    parser.add_argument("--data-dictionary", type=Path, default=PROJECT_ROOT / "applications" / "fix_orders.dd.xml", help="the FIX data dictionary")
    args = parser.parse_args()

    tree = load(args.event_dsl)
    Validator(tree).validate()
    left_out = tomllib.loads(args.left_out.read_text(encoding="utf-8"))["left_out"]
    problems = problems_with_fix_fields(tree, EVENT, parse_dictionaries([args.data_dictionary]), FIX_MESSAGES, left_out)
    for problem in problems:
        print(f"error: {problem}", file=sys.stderr)
    if problems:
        return 1
    print(f"{EVENT}: has every field of {' and '.join(FIX_MESSAGES)}, except {len(left_out)} left out on purpose")
    return 0


if __name__ == "__main__":
    sys.exit(main())

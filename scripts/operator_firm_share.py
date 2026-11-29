#!/usr/bin/env python3
# Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
# SPDX-License-Identifier: Apache-2.0
"""
operator_firm_share.py -- change one firm's share of new orders for the current trading day, as an operator.

A firm's share is the most new orders its comp ids together may place in one trading day; the leading sequencer
refuses the firm's further new orders once it has placed its share, while every other firm trades on. The shares are
read from the database at the start of each day, and an edit made in the database takes effect from the next trading
day. This tool changes a share for the current day: to correct a share set wrongly, or to give a firm with good reason
more or less. The design is docs/availability/the_record_of_commands_never_stops_trading.md, section 5.1.

The tool sends a FirmShareChangeRequest to both sequencers, over each one's listener for operators, and prints each
answer. Only the sequencer that leads acts. It refuses the change, saying why, if the firm is not one the day's shares
name, if no reason is given, or if the firms' shares would then add up to more than the record of command identifiers
allows. Otherwise it writes the change into its WAL, with who asked and why, and the new share applies from there on,
in both sequencers and after any restart or change of leader. A share lowered below what the firm has already placed
is accepted, and the firm's further new orders are refused.

Make the same change in the database too if it should apply on later days as well.

The listener accepts only TLS, and only a client presenting a certificate signed by the operator's certificate
authority; operator_requests.py says where everything is found.

Exit status: 0 when the leading sequencer changed the share; 1 when it declined, saying why; 2 when no sequencer that
leads answered.
"""

from __future__ import annotations

import argparse
import datetime
import sys
from pathlib import Path

import operator_requests

_SCRIPT_DIR = Path(__file__).resolve().parent


def main() -> int:
    """Asks both sequencers to change one firm's share for the trading day, prints each answer, and returns the exit status
    the module's docstring describes."""
    install_default = operator_requests.default_install_dir(_SCRIPT_DIR)
    today = int(datetime.date.today().strftime("%Y%m%d"))
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--firm", required=True, help="the firm whose share changes, as the database names it, such as CAM")
    parser.add_argument("--share", type=int, required=True, help="the most new orders its comp ids together may place today")
    parser.add_argument("--reason", required=True, help="why the share changes, which the WAL records with the change")
    parser.add_argument("--operator", required=True, help="your name, which the WAL records with the change")
    parser.add_argument("--trading-day", type=int, default=today, metavar="YYYYMMDD",
                        help=f"the trading day the change is for, which must be the one the WAL holds (default: today, {today})")
    operator_requests.add_connection_options(parser, install_default)
    args = parser.parse_args()

    return operator_requests.ask_each_sequencer(
        args, lambda leader_follower: leader_follower.FirmShareChangeRequest(trading_day=args.trading_day, firm_id=args.firm, new_share=args.share,
                                                                            reason=args.reason, operator_name=args.operator),
        "FirmShareChangeAnswer", lambda leader_follower: {leader_follower.FirmShareChangeOutcome.Changed},
        lambda name, answer: f"{name}: {answer.outcome.name} -- {answer.explanation}")


if __name__ == "__main__":
    sys.exit(main())

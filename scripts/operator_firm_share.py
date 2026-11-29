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
import target_platform

_SCRIPT_DIR = Path(__file__).resolve().parent


def _default_install_dir() -> Path:
    """The install directory: this script's own directory when a release shipped it there with lib/python beside it;
    otherwise the project's installed/ directory, for a script run from the source tree."""
    if (_SCRIPT_DIR / "lib" / "python").is_dir():
        return _SCRIPT_DIR
    return target_platform.environment_path(_SCRIPT_DIR.parent, "installed")


def parse_sequencer(text: str) -> tuple[str, str, int]:
    """A --sequencer argument, HOST:PORT, as (name, host, port)."""
    host, _, port = text.rpartition(":")
    if not host or not port.isdigit():
        raise argparse.ArgumentTypeError(f"expected HOST:PORT, not {text!r}")
    return text, host, int(port)


def main() -> int:
    """Asks both sequencers to change one firm's share for the trading day, prints each answer, and returns the exit status
    the module's docstring describes."""
    install_default = _default_install_dir()
    today = int(datetime.date.today().strftime("%Y%m%d"))
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--firm", required=True, help="the firm whose share changes, as the database names it, such as CAM")
    parser.add_argument("--share", type=int, required=True, help="the most new orders its comp ids together may place today")
    parser.add_argument("--reason", required=True, help="why the share changes, which the WAL records with the change")
    parser.add_argument("--operator", required=True, help="your name, which the WAL records with the change")
    parser.add_argument("--trading-day", type=int, default=today, metavar="YYYYMMDD",
                        help=f"the trading day the change is for, which must be the one the WAL holds (default: today, {today})")
    parser.add_argument("--install-dir", type=Path, default=install_default, metavar="PATH",
                        help=f"the install directory, where the deployed configurations, certificates and lib/python are (default: {install_default})")
    parser.add_argument("--sequencer", action="append", type=parse_sequencer, metavar="HOST:PORT",
                        help="a sequencer's listener for operators; give it once for each sequencer. Default: both, from their deployed configurations")
    parser.add_argument("--certificate", type=Path, metavar="PATH",
                        help="the operator's certificate (default: etc/operator/operator.crt in the install directory)")
    parser.add_argument("--key", type=Path, metavar="PATH", help="its private key (default: etc/operator/operator.key in the install directory)")
    parser.add_argument("--ca", type=Path, metavar="PATH",
                        help=("the certificate authority that signed the sequencers' certificates "
                              "(default: etc/operator/operator_ca.crt in the install directory)"))
    parser.add_argument("--timeout", type=float, default=5.0, metavar="SECONDS", help="how long to wait for each sequencer (default: 5)")
    args = parser.parse_args()

    install_dir = args.install_dir.resolve()
    leader_follower, pdu_framing = operator_requests.load_messages(install_dir)
    context = operator_requests.tls_context(install_dir, args.certificate, args.key, args.ca)
    listeners = args.sequencer or operator_requests.deployed_listeners(install_dir)
    if not listeners:
        print(f"no sequencer to ask: none is deployed in {install_dir}, and none was named with --sequencer", file=sys.stderr)
        return 2
    request = leader_follower.FirmShareChangeRequest(trading_day=args.trading_day, firm_id=args.firm, new_share=args.share,
                                                     reason=args.reason, operator_name=args.operator)
    outcome = leader_follower.FirmShareChangeOutcome
    status = 2
    for listener in listeners:
        answer = operator_requests.ask(listener, context, request, leader_follower.FirmShareChangeAnswer, pdu_framing, args.timeout)
        if isinstance(answer, str):
            print(answer)
            continue
        print(f"{listener[0]}: {answer.outcome.name} -- {answer.explanation}")
        if answer.outcome == outcome.Changed:
            status = 0
        elif answer.outcome != outcome.NotLeader and status == 2:
            status = 1
    return status


if __name__ == "__main__":
    sys.exit(main())

#!/usr/bin/env python3
# Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
# SPDX-License-Identifier: Apache-2.0
"""
operator_halt.py — halt trading, or lift a halt, as an operator.

The tool sends an OperatorHaltRequest to both sequencers, over each one's listener for operators, and prints each
answer. Only the sequencer that leads acts; the other answers that it does not lead. The design is
docs/availability/voided_commands.md, section 6.2.

  * To halt, the leading sequencer writes a TechnicalEvent that halts trading. New orders are refused, cancels are
    carried out, and no order is cancelled: an operator's halt keeps the book.
  * To lift, it writes a TechnicalEvent that lifts the halt, but only if a matching engine leads and the WAL holds a
    report answering every order and cancel written before the halt. Otherwise it declines and says why, and the
    operator asks again later. This is how a halt for a recovery that took too long (R-0117) is ended, once a matching
    engine leads again.

The listener accepts only TLS, and only a client presenting a certificate signed by the operator's certificate
authority. The tool checks that each sequencer's certificate was signed by the same authority, and names the host it
connected to; operator_requests.py says where everything is found. A sequencer listening on every interface (0.0.0.0)
is reached at this machine's name; --sequencer names one elsewhere.

Exit status: 0 when the leading sequencer wrote what was asked; 1 when it declined, saying why; 2 when no sequencer
that leads answered.

Usage:
    ./operator_halt.py halt --operator alice
    ./operator_halt.py lift --operator alice
    ./operator_halt.py lift --operator alice --sequencer host-a:11050 --sequencer host-b:11051
"""

from __future__ import annotations

import argparse
import sys
from pathlib import Path

import operator_requests

_SCRIPT_DIR = Path(__file__).resolve().parent


def main() -> int:
    """Asks both sequencers to halt trading or lift the halt, prints each answer, and returns 0 when the leading sequencer
    wrote the change, 1 when it declined, or 2 when no sequencer that leads answered."""
    install_default = operator_requests.default_install_dir(_SCRIPT_DIR)
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("action", choices=("halt", "lift"), help="halt trading, or lift the halt")
    parser.add_argument("--operator", required=True, help="your name, which each sequencer writes in its Quill log with the request")
    operator_requests.add_connection_options(parser, install_default)
    args = parser.parse_args()

    return operator_requests.ask_each_sequencer(
        args, lambda leader_follower: leader_follower.OperatorHaltRequest(halt=args.action == "halt", operator_name=args.operator),
        "OperatorHaltAnswer", lambda leader_follower: {leader_follower.OperatorHaltOutcome.Halted, leader_follower.OperatorHaltOutcome.Lifted},
        lambda name, answer: (f"{name}: {answer.outcome.name} -- {answer.explanation} "
                              f"(trading is {'halted' if answer.halted else 'not halted'})"))


if __name__ == "__main__":
    sys.exit(main())

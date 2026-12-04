# Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
# SPDX-License-Identifier: Apache-2.0
"""Command-line parsing and grouped configuration for the FIX file client."""

from __future__ import annotations

import argparse
import logging
import sys
from dataclasses import dataclass
from pathlib import Path

from fix_file_protocol import FixFileClientError, NAME_PATTERN


ANSI_RED = "\033[31m"
ANSI_GREEN = "\033[32m"
ANSI_YELLOW = "\033[33m"
ANSI_RESET = "\033[0m"
COLOUR_CODES = {"red": ANSI_RED, "green": ANSI_GREEN, "yellow": ANSI_YELLOW}


class ColourFormatter(logging.Formatter):
    """Apply semantic ANSI colours to complete console log records."""

    def __init__(self, colour_enabled: bool) -> None:
        super().__init__("%(asctime)s %(levelname)s %(message)s")
        self._colour_enabled = colour_enabled

    def format(self, record: logging.LogRecord) -> str:
        """Format one record, applying an explicit colour or its severity colour."""
        formatted = super().format(record)
        if not self._colour_enabled:
            return formatted
        colour = getattr(record, "colour", None)
        if colour is None:
            if record.levelno >= logging.ERROR:
                colour = "red"
            elif record.levelno == logging.WARNING:
                colour = "yellow"
        code = COLOUR_CODES.get(colour)
        return f"{code}{formatted}{ANSI_RESET}" if code is not None else formatted


@dataclass(frozen=True)
class ConnectionConfiguration:
    """Configure the gateway TCP connection."""

    host: str
    port: int
    timeout_seconds: float
    send_timeout_seconds: float


@dataclass(frozen=True)
class SessionConfiguration:
    """Configure sequence numbers and session waits."""

    outbound_sequence_number: int
    inbound_sequence_number: int
    logon_timeout_seconds: float
    logout_timeout_seconds: float
    retry_logon_sequence: bool
    logon_sequence_retries: int


@dataclass(frozen=True)
class DrainConfiguration:
    """Configure response draining before logout."""

    quiet_period_seconds: float
    timeout_seconds: float


@dataclass(frozen=True)
class OutputConfiguration:
    """Configure optional protocol output."""

    echo_sent_fix: bool
    report_heartbeats: bool
    report_execution_reports: bool
    progress_interval: int


@dataclass(frozen=True)
class ClientConfiguration:
    """Contain grouped configuration for one invocation."""

    connection: ConnectionConfiguration
    session: SessionConfiguration
    drain: DrainConfiguration
    output: OutputConfiguration
    file_name: Path
    definitions: dict[str, str]


def parse_definition(text: str) -> tuple[str, str]:
    """Parse and validate one command-line name=value definition."""
    if "=" not in text:
        raise argparse.ArgumentTypeError("definition must have the form name=value")
    name, value = text.split("=", 1)
    if NAME_PATTERN.fullmatch(name) is None:
        raise argparse.ArgumentTypeError(f"invalid definition name: '{name}'")
    if not value:
        raise argparse.ArgumentTypeError(f"definition '{name}' has an empty value")
    if any(character in value for character in ("\x01", "|", "\r", "\n", "=")):
        raise argparse.ArgumentTypeError(
            f"definition '{name}' contains a FIX structural character"
        )
    try:
        value.encode("ascii")
    except UnicodeEncodeError as exception:
        raise argparse.ArgumentTypeError(
            f"definition '{name}' must be ASCII"
        ) from exception
    return name, value


def definitions_to_dict(definitions: list[tuple[str, str]]) -> dict[str, str]:
    """Convert command-line definitions to a map while rejecting duplicates."""
    result: dict[str, str] = {}
    for name, value in definitions:
        if name in result:
            raise FixFileClientError(
                f"command-line value '{name}' is defined more than once"
            )
        result[name] = value
    return result


def positive_integer(text: str) -> int:
    """Parse a positive integer for argparse."""
    try:
        value = int(text)
    except ValueError as exception:
        raise argparse.ArgumentTypeError("value must be an integer") from exception
    if value <= 0:
        raise argparse.ArgumentTypeError("value must be greater than zero")
    return value


def non_negative_float(text: str) -> float:
    """Parse a non-negative floating-point value for argparse."""
    try:
        value = float(text)
    except ValueError as exception:
        raise argparse.ArgumentTypeError("value must be numeric") from exception
    if value < 0:
        raise argparse.ArgumentTypeError("value must not be negative")
    return value


def create_argument_parser() -> argparse.ArgumentParser:
    """Create the command-line parser."""
    parser = argparse.ArgumentParser(
        description="Send FIX messages from one text file to a FIX gateway.",
        formatter_class=argparse.ArgumentDefaultsHelpFormatter,
    )
    parser.add_argument(
        "file_name",
        type=Path,
        help="input file containing one FIX message per non-comment line",
    )
    parser.add_argument("--host", required=True, help="FIX gateway host name or IP address")
    parser.add_argument(
        "--port", required=True, type=positive_integer, help="FIX gateway TCP port"
    )
    parser.add_argument(
        "-D",
        "--define",
        action="append",
        default=[],
        type=parse_definition,
        metavar="NAME=VALUE",
        help="define a value used by ${value(name)}; may be repeated",
    )
    parser.add_argument("--outbound-sequence-number", type=positive_integer, default=1)
    parser.add_argument("--inbound-sequence-number", type=positive_integer, default=1)
    parser.add_argument(
        "--retry-logon-sequence",
        action="store_true",
        help="retry recognised FIX Logon sequence rejections",
    )
    parser.add_argument(
        "--logon-sequence-retries",
        type=positive_integer,
        default=None,
        help="maximum retries; valid only with --retry-logon-sequence",
    )
    parser.add_argument(
        "--connect-timeout-seconds", type=non_negative_float, default=5.0
    )
    parser.add_argument(
        "--send-timeout-seconds",
        type=non_negative_float,
        default=5.0,
        help="maximum elapsed time for one complete FIX message send",
    )
    parser.add_argument("--logon-timeout-seconds", type=non_negative_float, default=5.0)
    parser.add_argument("--logout-timeout-seconds", type=non_negative_float, default=5.0)
    parser.add_argument(
        "--response-quiet-period-ms", type=non_negative_float, default=250.0
    )
    parser.add_argument(
        "--response-drain-timeout-seconds", type=non_negative_float, default=5.0
    )
    parser.add_argument(
        "--echo-sent-fix",
        action="store_true",
        help="echo every complete outbound FIX message using visible separators",
    )
    parser.add_argument(
        "--report-heartbeats",
        action="store_true",
        help="report inbound Heartbeats",
    )
    parser.add_argument(
        "--report-execution-reports",
        action="store_true",
        help="report every complete inbound Execution Report",
    )
    parser.add_argument(
        "--progress-interval",
        type=positive_integer,
        default=10_000,
        help="report application outcome progress after this many matched current-run outcomes",
    )
    parser.add_argument(
        "--colour",
        choices=("auto", "always", "never"),
        default="auto",
        help="colour console output; use 'always' when piping through tee",
    )
    parser.add_argument("--verbose", action="store_true", help="enable debug logging")
    return parser


def configuration_from_arguments(
    arguments: argparse.Namespace,
) -> ClientConfiguration:
    """Build grouped client configuration from command-line arguments."""
    connection = ConnectionConfiguration(
        arguments.host,
        arguments.port,
        arguments.connect_timeout_seconds,
        arguments.send_timeout_seconds,
    )
    if arguments.logon_sequence_retries is not None and not arguments.retry_logon_sequence:
        raise FixFileClientError(
            "--logon-sequence-retries requires --retry-logon-sequence"
        )
    logon_sequence_retries = (
        arguments.logon_sequence_retries
        if arguments.logon_sequence_retries is not None
        else 3
    )
    session = SessionConfiguration(
        arguments.outbound_sequence_number,
        arguments.inbound_sequence_number,
        arguments.logon_timeout_seconds,
        arguments.logout_timeout_seconds,
        arguments.retry_logon_sequence,
        logon_sequence_retries,
    )
    drain = DrainConfiguration(
        arguments.response_quiet_period_ms / 1000.0,
        arguments.response_drain_timeout_seconds,
    )
    output = OutputConfiguration(
        arguments.echo_sent_fix,
        arguments.report_heartbeats,
        arguments.report_execution_reports,
        arguments.progress_interval,
    )
    return ClientConfiguration(
        connection,
        session,
        drain,
        output,
        arguments.file_name,
        definitions_to_dict(arguments.define),
    )


def configure_logging(verbose: bool, colour: str = "auto") -> logging.Logger:
    """Configure application logging to standard error with optional ANSI colour."""
    colour_enabled = colour == "always" or (colour == "auto" and sys.stderr.isatty())
    handler = logging.StreamHandler(sys.stderr)
    handler.setFormatter(ColourFormatter(colour_enabled))
    logger = logging.getLogger("fix_file_client")
    logger.handlers.clear()
    logger.addHandler(handler)
    logger.setLevel(logging.DEBUG if verbose else logging.INFO)
    logger.propagate = False
    return logger

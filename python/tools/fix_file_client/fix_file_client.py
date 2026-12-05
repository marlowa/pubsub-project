#!/usr/bin/env python3
# Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
# SPDX-License-Identifier: Apache-2.0
"""Send FIX messages read from a text file to a FIX gateway."""

from __future__ import annotations

import logging
import re
import sys
import time
from dataclasses import dataclass
from typing import Callable, Iterator

from fix_file_config import ClientConfiguration, configure_logging, configuration_from_arguments, create_argument_parser
from fix_file_protocol import FixFileClientError, FixFromFileMessageProcessor, FixFromFileProcessingError
from fix_file_protocol import FixProtocolError, FixValueStore, MessageProcessingContext, SourceLocation, VISIBLE_SEPARATOR, display_fix
from fix_file_session import FixSocketClient, LogonSequenceRetryRequired

EXIT_SUCCESS = 0
EXIT_PARTIAL_FAILURE = 1
EXIT_FILE_ERROR = 2
EXIT_CONNECTION_ERROR = 3
EXIT_LOGON_ERROR = 4
EXIT_SESSION_ERROR = 5
LINE_DIRECTIVE_PATTERN = re.compile(r"^([A-Za-z][A-Za-z0-9_]*)=(\S*)(\s+(.+))$")
REPEAT_BLOCK_PATTERN = re.compile(r"^repeat=([^\s]+)$")
ASSIGNMENT_PATTERN = re.compile(r"^([A-Za-z][A-Za-z0-9_]*)=(\$\{.*\})$")
REPEATABLE_MESSAGE_TYPES = {"D", "F", "G"}


@dataclass(frozen=True)
class SourceLine:
    """Retain one executable repeat-block line and its physical location."""

    text: str
    location: SourceLocation


@dataclass(frozen=True)
class RepeatBlock:
    """Contain the small parsed body needed for lazy repeat execution."""

    count: int
    start_location: SourceLocation
    end_location: SourceLocation
    lines: tuple[SourceLine, ...]


class FixFileClient:
    """Coordinate file reading, message processing, and the FIX socket session."""

    def __init__(self, configuration: ClientConfiguration, logger: logging.Logger) -> None:
        self._configuration = configuration
        self._logger = logger
        self._processor = FixFromFileMessageProcessor(FixValueStore(configuration.definitions))
        self._socket_client = FixSocketClient(configuration, self._processor, logger)
        self._partial_failure = False
        self._explicit_logout_seen = False

    def run(self) -> int:
        """Process the configured file through one complete FIX session."""
        start_time = time.perf_counter()
        result = EXIT_SUCCESS
        try:
            self._socket_client.connect()
            self._process_file()
            if not self._explicit_logout_seen:
                if not self._socket_client.wait_for_pending_application_responses():
                    self._partial_failure = True
                self._socket_client.send_generated_logout()
                self._socket_client.wait_for_logout()
            result = EXIT_PARTIAL_FAILURE if self._partial_failure else EXIT_SUCCESS
        except OSError as exception:
            self._logger.error("%s: %s", self._configuration.file_name, exception)
            result = EXIT_FILE_ERROR
        except FixFromFileProcessingError as exception:
            self._logger.error("%s", exception)
            result = EXIT_LOGON_ERROR
        except FixProtocolError as exception:
            self._logger.error("FIX session failed: %s", exception)
            result = EXIT_SESSION_ERROR
        except FixFileClientError as exception:
            self._logger.error("%s", exception)
            result = EXIT_CONNECTION_ERROR
        finally:
            self._socket_client.close()
            self._report_summary(time.perf_counter() - start_time, result)
        return result

    def _process_file(self) -> None:
        first_message_seen = False
        with self._configuration.file_name.open("r", encoding="utf-8") as input_file:
            line_iterator = enumerate(input_file, 1)
            for line_number, line in line_iterator:
                stripped_line = line.strip()
                if not stripped_line or stripped_line.startswith("#"):
                    continue
                location = SourceLocation(str(self._configuration.file_name), line_number)
                if stripped_line == "endrepeat":
                    self._report_or_raise(first_message_seen, location, "unmatched endrepeat")
                    continue
                block_match = REPEAT_BLOCK_PATTERN.fullmatch(stripped_line)
                if block_match is not None:
                    if not first_message_seen:
                        raise FixFromFileProcessingError(
                            f"{location.prefix()}: repeat is not permitted before the Logon"
                        )
                    block = self._read_repeat_block(line_iterator, location, block_match.group(1))
                    self._process_repeat_block(block)
                    continue
                if self._explicit_logout_seen:
                    self._report_line_error(
                        location, "message appears after explicit Logout and was not sent"
                    )
                    continue
                try:
                    repeat_count, fix_line = parse_source_line(stripped_line, self._processor.expand_repeat_count)
                except FixFromFileProcessingError as exception:
                    self._report_or_raise(first_message_seen, location, str(exception))
                    continue
                first_message_seen = self._process_source_line(
                    fix_line, repeat_count, location, first_message_seen
                )
        if not first_message_seen:
            raise FixFromFileProcessingError(
                f"{self._configuration.file_name}: file contains no executable FIX messages"
            )

    def _read_repeat_block(
        self,
        line_iterator: Iterator[tuple[int, str]],
        start_location: SourceLocation,
        count_text: str,
    ) -> RepeatBlock:
        repeat_count = parse_repeat_count(self._processor.expand_repeat_count(count_text))
        lines: list[SourceLine] = []
        for line_number, line in line_iterator:
            stripped_line = line.strip()
            location = SourceLocation(str(self._configuration.file_name), line_number)
            if stripped_line == "endrepeat":
                return RepeatBlock(repeat_count, start_location, location, tuple(lines))
            if REPEAT_BLOCK_PATTERN.fullmatch(stripped_line) is not None:
                raise FixFromFileProcessingError(
                    f"{location.prefix()}: nested repeat blocks are not permitted"
                )
            if not stripped_line or stripped_line.startswith("#"):
                continue
            lines.append(SourceLine(stripped_line, location))
        raise FixFromFileProcessingError(
            f"{start_location.prefix()}: repeat block has no matching endrepeat"
        )

    def _process_repeat_block(self, block: RepeatBlock) -> None:
        for repetition_number in range(1, block.count + 1):
            self._processor.begin_repeat_iteration()
            iteration_succeeded = True
            try:
                for source_line in block.lines:
                    try:
                        if self._process_block_line(source_line, repetition_number, block.count):
                            continue
                    except FixFromFileProcessingError as exception:
                        self._report_line_error(
                            source_line.location,
                            f"repetition {repetition_number} of {block.count}: {exception}",
                        )
                        iteration_succeeded = False
                        break
            finally:
                self._processor.end_repeat_iteration()
            if not iteration_succeeded:
                return
            if repetition_number % self._configuration.output.progress_interval == 0:
                counters = self._socket_client.state.counters
                self._logger.info(
                    "Send progress: source=%s:%d-%d iterationsCompleted=%d repeatTotal=%d newOrdersSent=%d cancelRequestsSent=%d",
                    block.start_location.file_name,
                    block.start_location.line_number,
                    block.end_location.line_number,
                    repetition_number,
                    block.count,
                    counters.new_orders_sent,
                    counters.cancel_requests_sent,
                )

    def _process_block_line(
        self, source_line: SourceLine, repetition_number: int, repeat_count: int
    ) -> bool:
        assignment = ASSIGNMENT_PATTERN.fullmatch(source_line.text)
        if assignment is not None:
            self._processor.assign_block_value(assignment.group(1), assignment.group(2))
            return True
        if "=" in source_line.text and not source_line.text.startswith("8=FIXT.1.1|"):
            raise FixFromFileProcessingError("unknown or malformed assignment")
        state = self._socket_client.state
        with state.lock:
            outbound_sequence_number = state.sequences.next_outbound
        context = MessageProcessingContext(
            outbound_sequence_number,
            source_location=source_line.location,
            repetition_number=repetition_number,
        )
        message = self._processor.process(source_line.text, context)
        if message.msg_type in {"A", "5"}:
            raise FixFromFileProcessingError(
                f"MsgType(35)={message.msg_type} is not permitted inside a repeat block"
            )
        if message.msg_type not in REPEATABLE_MESSAGE_TYPES:
            raise FixFromFileProcessingError(
                f"repeat is not permitted for MsgType(35)={message.msg_type}"
            )
        self._socket_client.send_processed_message(message)
        # The check comes first because the arguments are evaluated before debug() looks at the level, and turning every
        # message into readable text costs as much as building it.
        if not self._configuration.output.echo_sent_fix and self._logger.isEnabledFor(logging.DEBUG):
            self._logger.debug(
                "Sent FIX message from %s repetition %d of %d: %s",
                source_line.location.prefix(),
                repetition_number,
                repeat_count,
                display_fix(message.wire_bytes),
            )
        return True

    def _process_source_line(
        self,
        line: str,
        repeat_count: int,
        location: SourceLocation,
        first_message_seen: bool,
    ) -> bool:
        """Process a physical source line lazily for its requested repeat count."""
        if repeat_count > 1 and not first_message_seen:
            raise FixFromFileProcessingError(
                f"{location.prefix()}: repeat is not permitted on the Logon line"
            )
        for repetition_number in range(1, repeat_count + 1):
            skipped_lines = self._socket_client.state.counters.skipped_lines
            first_message_seen = self._process_line(
                line, location, first_message_seen, repetition_number, repeat_count=repeat_count
            )
            if self._socket_client.state.counters.skipped_lines != skipped_lines:
                break
        return first_message_seen

    def _process_line(
        self,
        line: str,
        location: SourceLocation,
        first_message_seen: bool,
        repetition_number: int = 1,
        *, repeat_count: int = 1,
    ) -> bool:
        if not first_message_seen:
            self._send_logon_with_retries(line, location)
            return True
        state = self._socket_client.state
        with state.lock:
            outbound_sequence_number = state.sequences.next_outbound
        try:
            context = MessageProcessingContext(
                outbound_sequence_number,
                source_location=location,
                repetition_number=repetition_number if repeat_count > 1 else None,
            )
            message = self._processor.process(line, context)
        except FixFromFileProcessingError as exception:
            if repeat_count > 1:
                exception = FixFromFileProcessingError(
                    f"repetition {repetition_number} of {repeat_count}: {exception}"
                )
            return self._handle_processing_error(line, location, first_message_seen, exception)
        if message.msg_type == "A":
            self._report_line_error(location, "duplicate Logon was not sent")
            return True
        if repeat_count > 1 and message.msg_type not in REPEATABLE_MESSAGE_TYPES:
            self._report_line_error(
                location, f"repeat is not permitted for MsgType(35)={message.msg_type}"
            )
            return True
        if message.msg_type == "5":
            if not self._socket_client.wait_for_pending_application_responses():
                self._partial_failure = True
            self._socket_client.send_processed_message(message)
            self._explicit_logout_seen = True
            self._logger.info("Sent explicit Logout from %s", location.prefix())
        else:
            self._socket_client.send_processed_message(message)
            if not self._configuration.output.echo_sent_fix:
                self._logger.debug(
                    "Sent FIX message from %s: %s",
                    location.prefix(),
                    display_fix(message.wire_bytes),
                )
        return True

    def _send_logon_with_retries(self, line: str, location: SourceLocation) -> None:
        maximum_retries = self._configuration.session.logon_sequence_retries
        for attempt in range(maximum_retries + 1):
            state = self._socket_client.state
            with state.lock:
                context = MessageProcessingContext(
                    state.sequences.next_outbound,
                    state.sequences.next_inbound,
                    location,
                )
            message = self._processor.process(line, context)
            if message.msg_type != "A":
                raise FixFromFileProcessingError(
                    f"{location.prefix()}: first executable line must be Logon MsgType(35)=A"
                )
            self._socket_client.send_processed_message(message)
            self._logger.info("Sent Logon from %s", location.prefix())
            try:
                self._socket_client.wait_for_logon()
                if attempt:
                    self._logger.info(
                        "Logon sequence recovery succeeded after %d %s",
                        attempt,
                        "retry" if attempt == 1 else "retries",
                    )
                return
            except LogonSequenceRetryRequired as exception:
                if attempt >= maximum_retries:
                    raise FixProtocolError(
                        f"Logon sequence recovery failed after {maximum_retries} retries"
                    ) from exception
                retry = exception.retry
                self._logger.warning(
                    "Retrying Logon on a new connection with outbound sequence %d and inbound sequence %d; attempt %d of %d",
                    retry.outbound_sequence_number,
                    retry.inbound_sequence_number,
                    attempt + 1,
                    maximum_retries,
                )
                self._socket_client.reconnect_for_logon_retry(retry)
        raise FixProtocolError("Logon sequence retry loop ended unexpectedly")

    def _handle_processing_error(
        self,
        line: str,
        location: SourceLocation,
        first_message_seen: bool,
        exception: FixFromFileProcessingError,
    ) -> bool:
        if not first_message_seen:
            raise FixFromFileProcessingError(f"{location.prefix()}: {exception}") from exception
        if self._source_line_is_logout(line):
            self._report_line_error(
                location, f"invalid explicit Logout: {exception}; generating Logout"
            )
            self._socket_client.wait_for_response_quiet_period()
            self._socket_client.send_generated_logout()
            self._explicit_logout_seen = True
        else:
            self._report_line_error(location, str(exception))
        return first_message_seen

    def _report_or_raise(
        self, first_message_seen: bool, location: SourceLocation, reason: str
    ) -> None:
        if not first_message_seen:
            raise FixFromFileProcessingError(f"{location.prefix()}: {reason}")
        self._report_line_error(location, reason)

    def _report_line_error(self, location: SourceLocation, reason: str) -> None:
        self._partial_failure = True
        with self._socket_client.state.lock:
            self._socket_client.state.counters.skipped_lines += 1
        self._logger.error("%s: %s", location.prefix(), reason)

    @staticmethod
    def _source_line_is_logout(line: str) -> bool:
        return "35=5" in line.split(VISIBLE_SEPARATOR)

    def _rates(self) -> tuple[float, float]:
        """The offered rate, application requests sent a second from the gateway's Logon to the last request sent, and
        the answered rate, requests answered a second from the Logon to the last answer; 0 for one that cannot be
        measured. The two are equal when the gateway keeps up, and the answered rate is the lower when it does not."""
        state = self._socket_client.state
        sending, counters = state.timing.sending, state.counters
        if sending.logon_accepted is None:
            return 0.0, 0.0
        answered = (counters.matched_execution_reports + counters.matched_business_message_rejects
                    + counters.matched_order_cancel_rejects + counters.matched_session_rejects)
        offered_seconds = (sending.last_application_sent or sending.logon_accepted) - sending.logon_accepted
        answered_seconds = state.timing.last_application_response - sending.logon_accepted
        return (counters.application_messages_sent / offered_seconds if offered_seconds > 0 else 0.0,
                answered / answered_seconds if answered and answered_seconds > 0 else 0.0)

    def _report_summary(self, elapsed_seconds: float, result: int) -> None:
        state = self._socket_client.state
        counters = state.counters
        unresolved_messages = len(state.pending_application_messages)
        clean_run = (
            result == EXIT_SUCCESS
            and not self._partial_failure
            and not state.pending_application_messages
            and counters.rejects == 0
            and counters.skipped_lines == 0
            and state.status.fatal_error is None
        )
        self._logger.info(
            "Summary: sent=%d received=%d newOrdersSent=%d cancelRequestsSent=%d replaceRequestsSent=%d "
            "applicationMessagesSent=%d executionReports=%d businessMessageRejects=%d orderCancelRejects=%d "
            "sessionRejects=%d matchedSessionRejects=%d unmatchedSessionRejects=%d "
            "unresolvedApplicationMessages=%d heartbeats=%d rejects=%d skippedLines=%d elapsedSeconds=%.6f "
            "offeredPerSecond=%.0f answeredPerSecond=%.0f socketSendSeconds=%.3f sendsThatWaited=%d",
            counters.sent_messages,
            counters.received_messages,
            counters.new_orders_sent,
            counters.cancel_requests_sent,
            counters.replace_requests_sent,
            counters.application_messages_sent,
            counters.execution_reports,
            counters.business_message_rejects,
            counters.order_cancel_rejects,
            counters.session_rejects,
            counters.matched_session_rejects,
            counters.unmatched_session_rejects,
            unresolved_messages,
            counters.heartbeats,
            counters.rejects,
            counters.skipped_lines,
            elapsed_seconds,
            *self._rates(),
            state.timing.sending.socket_send_seconds,
            state.timing.sending.sends_that_waited,
            extra={"colour": "green" if clean_run else "red"},
        )


def parse_repeat_count(value: str) -> int:
    """Parse one positive repeat count."""
    try:
        repeat_count = int(value)
    except ValueError as exception:
        raise FixFromFileProcessingError(
            f"repeat value must be a positive integer: '{value}'"
        ) from exception
    if repeat_count <= 0:
        raise FixFromFileProcessingError(
            f"repeat value must be a positive integer: '{value}'"
        )
    return repeat_count


def parse_source_line(line: str, expand_repeat_count: Callable[[str], str]) -> tuple[int, str]:
    """Parse the optional legacy single-line repeat directive.

    @p expand_repeat_count replaces a ${value(name)} count with its value, so the one-line form
    accepts the same counts as a repeat block.
    """
    if line.startswith("repeat=") and LINE_DIRECTIVE_PATTERN.fullmatch(line) is None:
        raise FixFromFileProcessingError("repeat directive is not followed by a FIX message")
    match = LINE_DIRECTIVE_PATTERN.fullmatch(line)
    if match is None:
        return 1, line
    name, value, _, fix_line = match.groups()
    if name != "repeat":
        raise FixFromFileProcessingError(f"unknown line directive '{name}'")
    repeat_count = parse_repeat_count(expand_repeat_count(value))
    if not fix_line.startswith("8=FIXT.1.1|"):
        raise FixFromFileProcessingError("repeat directive is not followed by a FIXT.1.1 message")
    return repeat_count, fix_line


def main(argv: list[str] | None = None) -> int:
    """Run the standalone FIX file client."""
    parser = create_argument_parser()
    arguments = parser.parse_args(argv)
    logger = configure_logging(arguments.verbose, arguments.colour)
    try:
        configuration = configuration_from_arguments(arguments)
    except FixFileClientError as exception:
        parser.error(str(exception))
    return FixFileClient(configuration, logger).run()


if __name__ == "__main__":
    sys.exit(main())

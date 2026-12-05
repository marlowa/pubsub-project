# Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
# SPDX-License-Identifier: Apache-2.0
"""TCP FIX session management for the standalone FIX file client."""

from __future__ import annotations

import logging
import re
import secrets
import socket
import threading
import time
from dataclasses import dataclass, field

from fix_file_config import ClientConfiguration
from fix_file_protocol import (FixFileClientError, FixFromFileMessageProcessor,
                               FixMessageBuffer, FixProtocolError,
                               ProcessedFixMessage, SessionMessageRequest,
                               SourceLocation, display_fix, fields_to_map, first_field_value, parse_wire_fields)

MSG_SEQ_NUM_TOO_LOW = re.compile(r"MsgSeqNum too low, expecting (\d+) but received (\d+)")
NEXT_EXPECTED_TOO_HIGH = re.compile(r"Next Expected MSN too high, MSN to be sent is (\d+) but received (\d+)")
BUSINESS_REJECT_REASONS = {
    0: "Other",
    2: "Unknown Security",
    3: "Unsupported Message Type",
    5: "Conditionally required field missing",
    8: "Throttle limit exceeded",
    9: "Throttle limit exceeded, session will be disconnected",
}
APPLICATION_MESSAGE_TYPES = {"D", "F", "G"}


@dataclass(frozen=True)
class LogonSequenceRetry:
    """Describe sequence values for another Logon connection."""

    outbound_sequence_number: int
    inbound_sequence_number: int
    reason: str


class FixSendError(FixProtocolError):
    """Report a terminal socket-send failure and the known transmitted prefix."""

    def __init__(self, message: str, bytes_sent: int, total_bytes: int) -> None:
        super().__init__(message)
        self.bytes_sent = bytes_sent
        self.total_bytes = total_bytes


class LogonSequenceRetryRequired(FixProtocolError):
    """Signal a recognised Logon sequence rejection."""

    def __init__(self, retry: LogonSequenceRetry) -> None:
        super().__init__(retry.reason)
        self.retry = retry


@dataclass
class SequenceState:
    """Track independent client and gateway sequence streams."""

    next_outbound: int
    next_inbound: int


@dataclass
class SessionIdentity:
    """Hold FIX CompIDs established by the file Logon."""

    sender_comp_id: str = ""
    target_comp_id: str = ""


@dataclass
class SendTiming:
    """When the session began and finished sending application requests, and how long the socket held those sends back.

    A gateway that cannot keep up stops reading, its socket fills, and the client's sends then wait until it reads again.
    The time spent in sends, and how many waited longer than SEND_WAIT_SECONDS, say whether, and for how long, that
    happened.
    """

    # When the gateway's Logon arrived, and when the last application request was sent; None until each happens.
    logon_accepted: float | None = None
    last_application_sent: float | None = None
    socket_send_seconds: float = 0.0
    sends_that_waited: int = 0


@dataclass
class SessionTiming:
    """Track session activity and heartbeat state."""

    heartbeat_interval_seconds: int = 60
    last_sent: float = field(default_factory=time.monotonic)
    last_received: float = field(default_factory=time.monotonic)
    last_application_response: float = field(default_factory=time.monotonic)
    test_request_sent: float | None = None
    sending: SendTiming = field(default_factory=SendTiming)


@dataclass
class SessionStatus:
    """Track session lifecycle and failure state."""

    logged_on: bool = False
    logout_sent: bool = False
    logout_received: bool = False
    logout_text: str | None = None
    fatal_error: str | None = None
    logon_retry: LogonSequenceRetry | None = None


@dataclass(frozen=True)
class PendingApplicationMessage:
    """Identify an application request awaiting a gateway outcome."""

    sequence_number: int
    msg_type: str
    client_order_id: str
    original_client_order_id: str | None
    source_location: SourceLocation | None
    repetition_number: int | None


@dataclass
class SessionCounters:
    """Accumulate useful session statistics."""

    sent_messages: int = 0
    received_messages: int = 0
    new_orders_sent: int = 0
    cancel_requests_sent: int = 0
    replace_requests_sent: int = 0
    application_messages_sent: int = 0
    execution_reports: int = 0
    matched_execution_reports: int = 0
    unmatched_execution_reports: int = 0
    business_message_rejects: int = 0
    matched_business_message_rejects: int = 0
    unmatched_business_message_rejects: int = 0
    order_cancel_rejects: int = 0
    matched_order_cancel_rejects: int = 0
    unmatched_order_cancel_rejects: int = 0
    session_rejects: int = 0
    matched_session_rejects: int = 0
    unmatched_session_rejects: int = 0
    heartbeats: int = 0
    rejects: int = 0
    skipped_lines: int = 0


# A send that takes longer than this has waited for the socket to make room; one that has not takes microseconds.
SEND_WAIT_SECONDS = 0.001
# How long the receiving thread waits, after a read that returned data, before it reads again. A gateway answers each
# order soon after it arrives, so without the wait each read returns one report, and the receiving thread wakes once
# for every order and takes the interpreter from the sending thread to handle it: two thread switches an order, which
# cost a fifth of the client's time. With it, one read returns the reports of a millisecond together. A read that
# returns nothing is not followed by a wait, so a reply after a quiet spell is handled as soon as it arrives.
RECEIVE_PAUSE_SECONDS = 0.001


class SessionState:
    """Own grouped session state and its synchronization objects."""

    def __init__(self, outbound_sequence_number: int,
                 inbound_sequence_number: int, counters: SessionCounters | None = None) -> None:
        self.sequences = SequenceState(outbound_sequence_number, inbound_sequence_number)
        self.identity = SessionIdentity()
        self.timing = SessionTiming()
        self.status = SessionStatus()
        self.counters = counters or SessionCounters()
        self.pending_application_messages: dict[str, PendingApplicationMessage] = {}
        self.pending_application_messages_by_sequence: dict[int, str] = {}
        self.lock = threading.Lock()
        self.condition = threading.Condition(self.lock)


class FixSocketClient:
    """Manage a TCP FIX session to the FIX gateway."""

    def __init__(self, configuration: ClientConfiguration,
                 processor: FixFromFileMessageProcessor,
                 logger: logging.Logger) -> None:
        self._configuration = configuration
        self._processor = processor
        self._logger = logger
        self._state = SessionState(configuration.session.outbound_sequence_number,
                                   configuration.session.inbound_sequence_number)
        self._socket: socket.socket | None = None
        self._receiver_thread: threading.Thread | None = None
        self._stop_event = threading.Event()
        self._send_lock = threading.Lock()
        # Handlers return a TestReqID string (only _handle_test_request does) or None.
        # A non-None return triggers a Heartbeat response after the inbound message is processed.
        self._handlers = {"A": self._handle_logon,
                          "0": self._handle_heartbeat,
                          "1": self._handle_test_request,
                          "5": self._handle_logout,
                          "8": self._handle_execution_report,
                          "9": self._handle_order_cancel_reject,
                          "3": self._handle_reject,
                          "j": self._handle_business_message_reject}

    @property
    def state(self) -> SessionState:
        """Return session state used by the file orchestrator."""
        return self._state

    def connect(self) -> None:
        """Connect to the configured gateway and start receiving."""
        connection = self._configuration.connection
        try:
            self._socket = socket.create_connection((connection.host, connection.port),
                                                    timeout=connection.timeout_seconds)
            self._socket.settimeout(0.5)
            # Each message is sent as soon as it is written, as f8test sends them, rather than held to be combined with
            # the next.
            self._socket.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
        except OSError as exception:
            raise FixFileClientError(
                f"failed to connect to {connection.host}:{connection.port}: {exception}") from exception
        self._stop_event.clear()
        self._receiver_thread = threading.Thread(target=self._receive_loop, name="fix-receiver", daemon=True)
        self._receiver_thread.start()

    def reconnect_for_logon_retry(self, retry: LogonSequenceRetry) -> None:
        """Reconnect using sequence values derived from a FIX rejection."""
        counters = self._state.counters
        self.close()
        self._state = SessionState(retry.outbound_sequence_number, retry.inbound_sequence_number, counters)
        self._stop_event = threading.Event()
        self.connect()

    def close(self) -> None:
        """Stop receiving and close the socket."""
        self._stop_event.set()
        if self._socket is not None:
            try:
                self._socket.shutdown(socket.SHUT_RDWR)
            except OSError:
                pass
            self._socket.close()
            self._socket = None
        if self._receiver_thread is not None and self._receiver_thread is not threading.current_thread():
            self._receiver_thread.join(timeout=2.0)
        self._receiver_thread = None

    def send_processed_message(self, message: ProcessedFixMessage) -> None:
        """Register, send, and account for one complete FIX message."""
        pending_message = self._pending_application_message(message)
        with self._state.condition:
            expected = self._state.sequences.next_outbound
            if message.sequence_number != expected:
                raise FixProtocolError(f"outbound sequence mismatch: expected {expected}, message contains {message.sequence_number}")
            self._register_pending_application_message(pending_message)
        try:
            send_seconds = self._send_bytes(message.wire_bytes)
        except FixSendError as exception:
            with self._state.condition:
                if exception.bytes_sent == 0:
                    self._rollback_pending_application_message(pending_message)
                self._state.condition.notify_all()
            raise
        with self._state.condition:
            self._state.sequences.next_outbound += 1
            self._state.timing.last_sent = time.monotonic()
            self._state.counters.sent_messages += 1
            if pending_message is not None:
                self._state.counters.application_messages_sent += 1
                sending = self._state.timing.sending
                sending.socket_send_seconds += send_seconds
                if send_seconds > SEND_WAIT_SECONDS:
                    sending.sends_that_waited += 1
                sending.last_application_sent = self._state.timing.last_sent
                if message.msg_type == "D":
                    self._state.counters.new_orders_sent += 1
                elif message.msg_type == "F":
                    self._state.counters.cancel_requests_sent += 1
                elif message.msg_type == "G":
                    self._state.counters.replace_requests_sent += 1
            if message.msg_type == "A":
                self._state.identity = SessionIdentity(message.sender_comp_id, message.target_comp_id)
                self._state.timing.heartbeat_interval_seconds = message.heart_bt_int or 60
            if message.msg_type == "5":
                self._state.status.logout_sent = True
            self._state.condition.notify_all()
        if self._configuration.output.echo_sent_fix:
            self._logger.info("Sent FIX: %s", display_fix(message.wire_bytes))

    def wait_for_logon(self) -> None:
        """Wait for successful Logon, retry request, or failure."""
        deadline = time.monotonic() + self._configuration.session.logon_timeout_seconds
        with self._state.condition:
            while not self._state.status.logged_on:
                if self._state.status.logon_retry is not None:
                    raise LogonSequenceRetryRequired(self._state.status.logon_retry)
                self._raise_fatal_error_if_present()
                if self._state.status.logout_received:
                    reason = self._state.status.logout_text
                    detail = f": {reason}" if reason else ""
                    raise FixProtocolError(f"gateway sent Logout before completing Logon{detail}")
                remaining = deadline - time.monotonic()
                if remaining <= 0:
                    raise FixProtocolError("timed out waiting for the gateway Logon response")
                self._state.condition.wait(timeout=remaining)

    def wait_for_logout(self) -> None:
        """Wait for successful Logout response."""
        self._wait_for_status("logout_received", self._configuration.session.logout_timeout_seconds, "gateway Logout response")

    def send_generated_logout(self) -> None:
        """Generate and send Logout using current session state."""
        with self._state.lock:
            identity, sequence = self._state.identity, self._state.sequences.next_outbound
        if not identity.sender_comp_id or not identity.target_comp_id:
            raise FixProtocolError("cannot generate Logout before session CompIDs are known")
        self.send_processed_message(self._processor.generate_session_message(
            SessionMessageRequest("5", sequence, identity.sender_comp_id, identity.target_comp_id)))

    def wait_for_pending_application_responses(self) -> bool:
        """Wait until all requests resolve or no matched outcome arrives before the inactivity timeout."""
        with self._state.condition:
            matched_outcomes = self._matched_application_outcomes()
            deadline = time.monotonic() + self._configuration.drain.timeout_seconds
            while self._state.pending_application_messages:
                self._raise_fatal_error_if_present()
                remaining = deadline - time.monotonic()
                if remaining <= 0:
                    self._report_pending_application_messages()
                    return False
                self._state.condition.wait(timeout=remaining)
                current_matched_outcomes = self._matched_application_outcomes()
                if current_matched_outcomes != matched_outcomes:
                    matched_outcomes = current_matched_outcomes
                    deadline = time.monotonic() + self._configuration.drain.timeout_seconds
            return True

    def wait_for_response_quiet_period(self) -> None:
        """Drain responses until they are quiet or the maximum wait expires."""
        start_time = time.monotonic()
        maximum_deadline = start_time + self._configuration.drain.timeout_seconds
        with self._state.condition:
            self._state.timing.last_application_response = max(self._state.timing.last_application_response, start_time)
            while True:
                self._raise_fatal_error_if_present()
                now = time.monotonic()
                quiet_deadline = self._state.timing.last_application_response + self._configuration.drain.quiet_period_seconds
                if now >= quiet_deadline or now >= maximum_deadline:
                    return
                self._state.condition.wait(timeout=min(quiet_deadline, maximum_deadline) - now)

    def _wait_for_status(self, attribute: str, timeout: float, description: str) -> None:
        deadline = time.monotonic() + timeout
        with self._state.condition:
            while not getattr(self._state.status, attribute):
                self._raise_fatal_error_if_present()
                remaining = deadline - time.monotonic()
                if remaining <= 0:
                    raise FixProtocolError(f"timed out waiting for the {description}")
                self._state.condition.wait(timeout=remaining)

    def _send_bytes(self, message: bytes) -> float:
        """Send one complete FIX message without interleaving concurrent session writes, and return how long the socket
        took to take it."""
        with self._send_lock:
            started = time.monotonic()
            self._send_message_fragments(message)
            return time.monotonic() - started

    def _send_message_fragments(self, message: bytes) -> None:
        """Retry temporary send blockage while retaining the exact byte offset."""
        if self._socket is None:
            raise FixSendError("socket is not connected", 0, len(message))
        message_view = memoryview(message)
        bytes_sent = 0
        deadline = time.monotonic() + self._configuration.connection.send_timeout_seconds
        while bytes_sent < len(message_view):
            if time.monotonic() >= deadline:
                self._raise_send_error("socket send deadline expired", bytes_sent, len(message_view))
            try:
                sent = self._socket.send(message_view[bytes_sent:])
            except InterruptedError:
                continue
            except (BlockingIOError, socket.timeout):
                continue
            except OSError as exception:
                self._raise_send_error(f"socket send failed: {exception}", bytes_sent, len(message_view), exception)
            if sent == 0:
                self._raise_send_error("socket closed while sending FIX message", bytes_sent, len(message_view))
            bytes_sent += sent

    def _raise_send_error(self, reason: str, bytes_sent: int, total_bytes: int, cause: OSError | None = None) -> None:
        """Raise a send failure that distinguishes unsent from indeterminate messages."""
        if bytes_sent:
            reason = f"{reason}; {bytes_sent} of {total_bytes} bytes were accepted, so message delivery is indeterminate"
        error = FixSendError(reason, bytes_sent, total_bytes)
        if cause is None:
            raise error
        raise error from cause

    def _receive_loop(self) -> None:
        buffer = FixMessageBuffer()
        try:
            while not self._stop_event.is_set():
                self._maintain_session_liveness()
                try:
                    data = self._socket.recv(65_536) if self._socket is not None else b""
                except socket.timeout:
                    continue
                if not data:
                    self._handle_socket_close()
                    return
                for message in buffer.append(data):
                    self._handle_inbound_message(message)
                self._stop_event.wait(RECEIVE_PAUSE_SECONDS)
        except (FixFileClientError, OSError) as exception:
            if not self._stop_event.is_set():
                self._set_fatal_error(str(exception))

    def _handle_socket_close(self) -> None:
        with self._state.lock:
            expected = self._state.status.logout_received or self._state.status.logout_sent or self._state.status.logon_retry is not None
        if not expected and not self._stop_event.is_set():
            self._set_fatal_error("gateway closed the connection unexpectedly")

    def _handle_inbound_message(self, message: bytes) -> None:
        fields = fields_to_map(parse_wire_fields(message))
        msg_type = required_field(fields, "35", "MsgType")
        sequence_number = integer_field(fields, "34", "MsgSeqNum")
        retry = self._derive_logon_sequence_retry(fields, msg_type, sequence_number)
        if retry is not None:
            with self._state.condition:
                self._state.counters.received_messages += 1
                self._state.status.logon_retry = retry
                self._state.condition.notify_all()
            self._logger.warning("FIX rejected Logon sequence: %s", retry.reason)
            return
        self._validate_inbound_header(fields, msg_type, sequence_number, message)
        with self._state.condition:
            self._state.sequences.next_inbound += 1
            self._state.timing.last_received = time.monotonic()
            self._state.timing.test_request_sent = None
            self._state.counters.received_messages += 1
            handler = self._handlers.get(msg_type, self._handle_other)
            test_request_id = handler(fields, message)
            self._state.condition.notify_all()
        if test_request_id is not None:
            self._send_test_request_heartbeat(test_request_id)

    def _derive_logon_sequence_retry(self, fields: dict[str, str], msg_type: str, gateway_sequence: int) -> LogonSequenceRetry | None:
        if not self._configuration.session.retry_logon_sequence:
            return None
        return derive_logon_sequence_retry(fields, msg_type, gateway_sequence,
                                           self._state.sequences.next_outbound)

    def _validate_inbound_header(self, fields: dict[str, str], msg_type: str, sequence_number: int, message: bytes) -> None:
        sender, target = required_field(fields, "49", "SenderCompID"), required_field(fields, "56", "TargetCompID")
        with self._state.lock:
            identity, expected = self._state.identity, self._state.sequences.next_inbound
        if identity.sender_comp_id and sender != identity.target_comp_id:
            raise FixProtocolError(f"unexpected inbound SenderCompID(49): expected '{identity.target_comp_id}', got '{sender}'")
        if identity.target_comp_id and target != identity.sender_comp_id:
            raise FixProtocolError(f"unexpected inbound TargetCompID(56): expected '{identity.sender_comp_id}', got '{target}'")
        if sequence_number != expected:
            if (msg_type == "A" and sequence_number > expected
                    and self._configuration.session.retry_logon_sequence):
                # The venue resumes its outbound counter from persisted session state,
                # which can be ahead of the Logout that prompted this retry. Its
                # successful Logon is the first message on the re-established stream.
                self._logger.warning("Gateway Logon starts at sequence %d; advancing inbound sequence from %d",
                                     sequence_number, expected)
                with self._state.lock:
                    self._state.sequences.next_inbound = sequence_number
                return
            self._logger.error("Received FIX with unexpected sequence: %s", display_fix(message))
            raise FixProtocolError(f"inbound sequence mismatch: configured next gateway sequence is {expected}, but received {sequence_number}; retry with "
                                   f"--inbound-sequence-number {sequence_number} and ensure Logon "
                                   f"tag 789 uses ${{inboundSeqNum()}}")

    def _handle_logon(self, fields: dict[str, str], message: bytes) -> None:
        session_status = fields.get("1409")
        if session_status is not None and session_status != "0":
            raise FixProtocolError(f"gateway returned SessionStatus(1409)={session_status}, expected 0")
        expected_text = fields.get("789")
        if expected_text is not None:
            expected = integer_field(fields, "789", "NextExpectedMsgSeqNum")
            if expected != self._state.sequences.next_outbound:
                raise FixProtocolError(f"gateway expects client outbound sequence {expected}, but the configured client next sequence is "
                                       f"{self._state.sequences.next_outbound}; retry with --outbound-sequence-number {expected}")
        self._state.timing.heartbeat_interval_seconds = integer_field(fields, "108", "HeartBtInt")
        self._state.timing.sending.logon_accepted = time.monotonic()
        self._state.status.logged_on = True
        self._logger.info("Received Logon: %s", display_fix(message))

    def _handle_heartbeat(self, _fields: dict[str, str], message: bytes) -> None:
        self._state.counters.heartbeats += 1
        if self._configuration.output.report_heartbeats:
            self._logger.info("Received Heartbeat: %s", display_fix(message))

    def _handle_test_request(self, fields: dict[str, str], message: bytes) -> str:
        self._logger.info("Received Test Request: %s", display_fix(message))
        return required_field(fields, "112", "TestReqID")

    def _handle_logout(self, fields: dict[str, str], message: bytes) -> None:
        if self._state.status.logout_sent and fields.get("1409") != "4":
            raise FixProtocolError(f"gateway Logout SessionStatus(1409) is '{fields.get('1409')}', expected '4'")
        self._state.status.logout_received = True
        self._state.status.logout_text = fields.get("58")
        self._state.status.logged_on = False
        self._logger.info("Received Logout: %s", display_fix(message))

    def _handle_execution_report(self, fields: dict[str, str], message: bytes) -> None:
        self._state.counters.execution_reports += 1
        self._state.timing.last_application_response = time.monotonic()
        if self._resolve_pending_application_message(fields.get("11")):
            self._state.counters.matched_execution_reports += 1
        else:
            self._state.counters.unmatched_execution_reports += 1
        if self._configuration.output.report_execution_reports:
            self._logger.info("Received Execution Report: %s", display_fix(message))
        self._report_application_progress()

    def _handle_business_message_reject(self, fields: dict[str, str], message: bytes) -> None:
        self._state.counters.business_message_rejects += 1
        self._state.counters.rejects += 1
        self._state.timing.last_application_response = time.monotonic()
        if self._resolve_pending_application_message(fields.get("379")):
            self._state.counters.matched_business_message_rejects += 1
        else:
            self._state.counters.unmatched_business_message_rejects += 1
        reason_code = integer_field(fields, "380", "BusinessRejectReason")
        reason_text = business_reject_reason_text(reason_code)
        self._logger.error("Received Business Message Reject: %s", display_fix(message))
        self._logger.error("Business Message Reject: code=%d, text=%s, RefSeqNum=%s, "
                           "RefMsgType=%s, BusinessRejectRefID=%s%s",
                           reason_code, reason_text, fields.get("45", "not supplied"),
                           fields.get("372", "not supplied"), fields.get("379", "not supplied"),
                           f", Text={fields['58']}" if "58" in fields else "")
        self._report_application_progress()

    def _handle_order_cancel_reject(self, fields: dict[str, str], message: bytes) -> None:
        self._state.counters.rejects += 1
        self._state.counters.order_cancel_rejects += 1
        self._state.timing.last_application_response = time.monotonic()
        if self._resolve_pending_application_message(fields.get("11") or fields.get("41")):
            self._state.counters.matched_order_cancel_rejects += 1
        else:
            self._state.counters.unmatched_order_cancel_rejects += 1
        self._logger.error("Received Order Cancel Reject: %s", display_fix(message))
        self._report_application_progress()

    def _handle_reject(self, fields: dict[str, str], message: bytes) -> None:
        self._state.counters.rejects += 1
        self._state.counters.session_rejects += 1
        self._state.timing.last_application_response = time.monotonic()
        reference_sequence_number = integer_field(fields, "45", "RefSeqNum")
        if self._resolve_pending_application_message_by_sequence(reference_sequence_number):
            self._state.counters.matched_session_rejects += 1
        else:
            self._state.counters.unmatched_session_rejects += 1
        self._logger.error("Received Reject: %s", display_fix(message))
        self._report_application_progress()

    def _handle_other(self, _fields: dict[str, str], message: bytes) -> None:
        self._state.timing.last_application_response = time.monotonic()
        self._logger.info("Received FIX message: %s", display_fix(message))

    def _report_application_progress(self) -> None:
        """Report current-run matched progress without counting session replay traffic."""
        matched_outcomes = self._matched_application_outcomes()
        interval = self._configuration.output.progress_interval
        if matched_outcomes and matched_outcomes % interval == 0:
            counters = self._state.counters
            self._logger.info("Application progress: matchedOutcomes=%d matchedExecutionReports=%d matchedBusinessMessageRejects=%d "
                              "matchedCancelRejects=%d matchedSessionRejects=%d pending=%d unmatchedExecutionReports=%d "
                              "unmatchedBusinessMessageRejects=%d unmatchedCancelRejects=%d unmatchedSessionRejects=%d",
                              matched_outcomes, counters.matched_execution_reports, counters.matched_business_message_rejects,
                              counters.matched_order_cancel_rejects, counters.matched_session_rejects,
                              len(self._state.pending_application_messages), counters.unmatched_execution_reports,
                              counters.unmatched_business_message_rejects, counters.unmatched_order_cancel_rejects,
                              counters.unmatched_session_rejects)

    def _matched_application_outcomes(self) -> int:
        """Return current-run outcomes correlated with pending requests."""
        counters = self._state.counters
        return (counters.matched_execution_reports + counters.matched_business_message_rejects
                + counters.matched_order_cancel_rejects + counters.matched_session_rejects)

    @staticmethod
    def _pending_application_message(message: ProcessedFixMessage) -> PendingApplicationMessage | None:
        """Build pending-request metadata before the message can reach the gateway."""
        if message.msg_type not in APPLICATION_MESSAGE_TYPES:
            return None
        client_order_id = first_field_value(message.wire_bytes, b"11")
        if client_order_id is None:
            return None
        return PendingApplicationMessage(message.sequence_number, message.msg_type, client_order_id,
                                         first_field_value(message.wire_bytes, b"41"), message.source_location,
                                         message.repetition_number)

    def _register_pending_application_message(self, pending_message: PendingApplicationMessage | None) -> None:
        """Make a request visible to the receive thread before sending its bytes."""
        if pending_message is not None:
            existing = self._state.pending_application_messages.get(pending_message.client_order_id)
            if existing is not None:
                raise FixProtocolError(f"ClOrdID {pending_message.client_order_id} is already "
                                       f"awaiting a response for MsgType={existing.msg_type} at MsgSeqNum={existing.sequence_number}")
            self._state.pending_application_messages[pending_message.client_order_id] = pending_message
            self._state.pending_application_messages_by_sequence[pending_message.sequence_number] = pending_message.client_order_id

    def _rollback_pending_application_message(self, pending_message: PendingApplicationMessage | None) -> None:
        """Remove a request whose socket send failed."""
        if pending_message is not None:
            self._state.pending_application_messages.pop(pending_message.client_order_id, None)
            self._state.pending_application_messages_by_sequence.pop(pending_message.sequence_number, None)

    def _resolve_pending_application_message(self, client_order_id: str | None) -> bool:
        """Resolve one current-run request while the session lock is held."""
        if client_order_id is None:
            return False
        pending_message = self._state.pending_application_messages.pop(client_order_id, None)
        if pending_message is None:
            return False
        self._state.pending_application_messages_by_sequence.pop(pending_message.sequence_number, None)
        return True

    def _resolve_pending_application_message_by_sequence(self, sequence_number: int) -> bool:
        """Resolve one current-run request identified by RefSeqNum(45)."""
        client_order_id = self._state.pending_application_messages_by_sequence.pop(sequence_number, None)
        if client_order_id is None:
            return False
        return self._state.pending_application_messages.pop(client_order_id, None) is not None

    def _report_pending_application_messages(self) -> None:
        """Report a bounded sample of requests still missing an outcome."""
        pending_messages = sorted(self._state.pending_application_messages.values(), key=lambda item: item.sequence_number)
        self._logger.error("Timed out after %.3f seconds without a matched current-run outcome; %d application request(s) remain pending",
                           self._configuration.drain.timeout_seconds, len(pending_messages))
        amend_count = sum(pending.msg_type == "G" for pending in pending_messages)
        if amend_count:
            self._logger.error("%d amend request(s) (MsgType=G) received no outcome; this venue does not currently support amendments", amend_count)
        for pending in pending_messages[:20]:
            source = pending.source_location.prefix() if pending.source_location is not None else "generated"
            repetition = f", repetition={pending.repetition_number}" if pending.repetition_number is not None else ""
            original = f", OrigClOrdID={pending.original_client_order_id}" if pending.original_client_order_id is not None else ""
            self._logger.error(
                "Pending application response: MsgType=%s, MsgSeqNum=%d, ClOrdID=%s, original=%s, source=%s%s",
                pending.msg_type, pending.sequence_number, pending.client_order_id, original, source, repetition)
        omitted_count = len(pending_messages) - 20
        if omitted_count > 0:
            self._logger.error("%d additional pending application response(s) not shown", omitted_count)

    def _send_test_request_heartbeat(self, test_request_id: str) -> None:
        self.send_processed_message(self._generate_session_message("0", (("112", test_request_id),)))

    def _generate_session_message(self, msg_type: str, extra_fields: tuple[tuple[str, str], ...] = ()) -> ProcessedFixMessage:
        with self._state.lock:
            identity, sequence = self._state.identity, self._state.sequences.next_outbound
        return self._processor.generate_session_message(SessionMessageRequest(msg_type, sequence, identity.sender_comp_id,
                                                                              identity.target_comp_id, extra_fields))

    def _maintain_session_liveness(self) -> None:
        with self._state.lock:
            if not self._state.status.logged_on or self._state.status.logout_sent:
                return
            now, timing = time.monotonic(), self._state.timing
            if timing.test_request_sent is not None and now - timing.test_request_sent >= timing.heartbeat_interval_seconds:
                raise FixProtocolError("gateway did not answer Test Request within one heartbeat interval")
            send_heartbeat = now - timing.last_sent >= timing.heartbeat_interval_seconds
            send_test_request = timing.test_request_sent is None and now - timing.last_received >= timing.heartbeat_interval_seconds
        if send_heartbeat:
            self.send_processed_message(self._generate_session_message("0"))
        if send_test_request:
            test_request_id = secrets.token_hex(8)
            self.send_processed_message(self._generate_session_message("1", (("112", test_request_id),)))
            with self._state.lock:
                self._state.timing.test_request_sent = time.monotonic()

    def _set_fatal_error(self, message: str) -> None:
        with self._state.condition:
            self._state.status.fatal_error = self._state.status.fatal_error or message
            self._state.condition.notify_all()

    def _raise_fatal_error_if_present(self) -> None:
        if self._state.status.fatal_error is not None:
            raise FixProtocolError(self._state.status.fatal_error)


def business_reject_reason_text(reason_code: int) -> str:
    """Return the FIX meaning of BusinessRejectReason(380)."""
    return BUSINESS_REJECT_REASONS.get(reason_code, "Unknown BusinessRejectReason")


def derive_logon_sequence_retry(fields: dict[str, str], msg_type: str, gateway_sequence: int,
                                next_outbound_sequence: int) -> LogonSequenceRetry | None:
    """Derive retry sequences from a recognised FIX Logon rejection."""
    if msg_type != "5":
        return None
    # The gateway identifies its sequence rejection with the precise Text(58)
    # message below, but does not include SessionStatus(1409). Do not require
    # 1409=101 here: that would make the retry option miss this valid response.
    reason = fields.get("58", "")
    if fields.get("1409") not in (None, "101"):
        return None
    low_match = MSG_SEQ_NUM_TOO_LOW.fullmatch(reason)
    if low_match is not None:
        return LogonSequenceRetry(int(low_match.group(1)), gateway_sequence + 1, reason)
    high_match = NEXT_EXPECTED_TOO_HIGH.fullmatch(reason)
    if high_match is not None:
        return LogonSequenceRetry(next_outbound_sequence, gateway_sequence + 1, reason)
    return None


def required_field(fields: dict[str, str], tag: str, name: str) -> str:
    """Return a required inbound field."""
    try:
        return fields[tag]
    except KeyError as exception:
        raise FixProtocolError(f"inbound message is missing {name}({tag})") from exception


def integer_field(fields: dict[str, str], tag: str, name: str) -> int:
    """Return a required inbound integer field."""
    value = required_field(fields, tag, name)
    try:
        return int(value)
    except ValueError as exception:
        raise FixProtocolError(f"inbound {name}({tag}) is not an integer: '{value}'") from exception

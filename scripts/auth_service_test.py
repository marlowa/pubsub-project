#!/usr/bin/env python3
# Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
# SPDX-License-Identifier: Apache-2.0
"""
auth_service_test.py — Integration tests for the authentication service.

Starts the authentication_service binary with a temporary configuration,
connects as a PDU client (plain TCP) and as a TLS admin client, executes
SCRAM-SHA-256 exchange scenarios and credential management scenarios, and
verifies the outcomes.  Reports PASS/FAIL and observed details.

Run from the project root:
    ./auth_service_test.py [install_prefix] [options]

Scenarios
---------
  1  single_exchange
       One connection. One full SCRAM exchange (Granted).

  2  sequential_exchanges_same_connection
       One connection. Two sequential exchanges with distinct request_ids
       and comp_ids; both complete with Granted.

  3  multiple_clients
       Three independent connections each with one full exchange (Granted).

  4  set_credential_update
       TLS admin channel: update the password for an existing comp_id, then
       authenticate using the new password on the PDU channel (Granted).

  5  set_credential_new_comp_id
       TLS admin channel: create a credential for a brand-new comp_id that is
       not in the initial credentials.toml, then authenticate with it (Granted).

  6  restore_credential_revoke_and_restore
       TLS admin channel: authenticate a comp_id (Granted), remove its credential
       via PDU 512 (authentication now fails with UnknownUser), then restore it
       via PDU 514 using the original pre-derived SCRAM fields (no plaintext
       password needed), then authenticate again (Granted).
       Verifies the full revoke-and-restore credential lifecycle.

  7  heartbeat_keeps_connection_open
       The service runs with a connection inactivity limit of 2 seconds. A
       connection that sends AuthenticationHeartbeat (PDU 504) every half second
       has each one answered with AuthenticationHeartbeatAnswer (PDU 505),
       echoing its number, and is
       still open after 4 seconds. Once the heartbeats stop, the service closes
       it within the limit and one inactivity check.

  8  unknown_comp_id
       An AuthenticationRequest for a comp_id that was never in credentials.toml
       is answered at once with AuthenticationResult UnknownUser, and no
       challenge. The connection stays usable: a known comp_id then
       authenticates on it (Granted).

  9  administrator_without_certificate_refused
       A client that presents no certificate to the TLS admin channel is refused
       and cannot set CLIENT_ONE's password, which still works afterwards.
       Whoever connects there can set any member's password, so the service
       accepts only a client whose certificate its authority signed.

  10 administrator_with_stranger_certificate_refused
       The same for a client whose certificate another authority signed.

The TLS admin client presents the operator's certificate and checks the
service's: it must have been signed by the test's authority and name 127.0.0.1.

Options:
    install_prefix      Path to cmake install prefix (default: installed)
    --tls               Start the service with the TLS admin listener.  Required
                        for scenarios 4 and 5.  Without this flag only scenarios
                        1-3 (plain PDU SCRAM) are available.
    --scenario N|all    Scenario to run, or 'all' (default: all)
    --ready-timeout S   Max seconds for service startup (default: 5)
    --reply-timeout S   Max seconds to wait for each PDU reply (default: 5)
"""

from __future__ import annotations
import argparse
import enum
import hashlib
import hmac as hmac_module
import os
import socket
import ssl
import struct
import subprocess
import sys
import tempfile
import time
from contextlib import contextmanager
from dataclasses import dataclass
from pathlib import Path
from typing import NoReturn

from scenario_scripts import add_install_prefix_argument, log, log_scenario_result, log_summary, scenario_number_or_all
from standalone_component_configuration import (STUB_ITERATIONS, STUB_SALT, STUB_SERVER_KEY, STUB_STORED_KEY, AdministrationCertificates,
                                                generate_administration_certificates, write_authentication_service_toml)

# ── tunables ──────────────────────────────────────────────────────────────────
STARTUP_DELAY     = 0.2    # seconds after launch before polling the log
LOG_POLL_INTERVAL = 0.05   # seconds between log-file polls
SHUTDOWN_TIMEOUT  = 5.0    # seconds for SIGTERM grace period before SIGKILL
LOG_CONFIRM_TIMEOUT = 2.0  # seconds to wait for a log line after a PDU exchange

# ── PDU framing ───────────────────────────────────────────────────────────────
# PduHeader (24 bytes, all fields big-endian):
#   byte_count(I4)  pdu_id(H2)  version(B1)  filler_a(B1)
#   seq_no(q8)      canary(I4)  filler_b(I4)
PDU_HEADER_FORMAT = "!IHBBqII"
PDU_HEADER_SIZE   = struct.calcsize(PDU_HEADER_FORMAT)   # == 24
PDU_CANARY        = 0xC0FFEE00
PDU_VERSION       = 1

PDU_ID_AUTHENTICATION_REQUEST   = 500
PDU_ID_AUTHENTICATION_CHALLENGE = 501
PDU_ID_AUTHENTICATION_PROOF     = 502
PDU_ID_AUTHENTICATION_RESULT    = 503
PDU_ID_AUTHENTICATION_HEARTBEAT = 504
PDU_ID_AUTHENTICATION_HEARTBEAT_ANSWER = 505

PDU_ID_SET_CREDENTIAL_REQUEST     = 510
PDU_ID_SET_CREDENTIAL_RESULT      = 511
PDU_ID_REMOVE_CREDENTIAL_REQUEST  = 512
PDU_ID_REMOVE_CREDENTIAL_RESULT   = 513
PDU_ID_RESTORE_CREDENTIAL_REQUEST = 514
PDU_ID_RESTORE_CREDENTIAL_RESULT  = 515

AUTHENTICATION_OUTCOME_GRANTED       = 0
AUTHENTICATION_OUTCOME_UNKNOWN_USER  = 7
SET_CREDENTIAL_OUTCOME_SUCCESS       = 0
REMOVE_CREDENTIAL_OUTCOME_SUCCESS    = 0
RESTORE_CREDENTIAL_OUTCOME_SUCCESS   = 0

# Stub password shared between the service and this test client.
# Must match stub_password in AuthenticationThread.cpp.
STUB_PASSWORD = "stubpassword"

# Substrings expected in the service log to confirm key events.
_SERVICE_READY_MARKER_PDU      = "AuthenticationService: PDU listener on"
_SERVICE_READY_MARKER_TLS      = "AuthenticationService: TLS admin listener on"
_SERVICE_GRANTED_MARKER        = "AuthenticationThread: AuthenticationResult Granted"
_SERVICE_SET_CRED_OK_MARKER    = "AuthenticationThread: SetCredentialRequest"
_SERVICE_SET_CRED_SUCCESS_MARKER = "-- Success"


# ── SCRAM-SHA-256 client-side computation ─────────────────────────────────────

def _compute_auth_message(comp_id: str, client_nonce: bytes, server_nonce: bytes,
                           salt: bytes, iterations: int) -> bytes:
    """Build the canonical AuthMessage matching compute_auth_message() in ScramCrypto.cpp."""
    def encode_blob(data: bytes) -> bytes:
        return struct.pack("<I", len(data)) + data
    return (encode_blob(comp_id.encode("utf-8")) +
            encode_blob(client_nonce) +
            encode_blob(server_nonce) +
            encode_blob(salt) +
            struct.pack("<I", iterations))


def _scram_compute(password: str, salt: bytes, iterations: int,
                   comp_id: str, client_nonce: bytes,
                   *, server_nonce: bytes) -> tuple[bytes, bytes]:
    """
    Compute (client_proof, expected_server_signature) for a SCRAM-SHA-256 exchange.

    Returns a tuple of:
      client_proof            -- 32 bytes to send in AuthenticationProof
      expected_server_signature -- 32 bytes to compare against the AuthenticationResult
    """
    salted_password = hashlib.pbkdf2_hmac("sha256", password.encode("utf-8"), salt, iterations)

    client_key = hmac_module.new(salted_password, b"Client Key", hashlib.sha256).digest()
    stored_key = hashlib.sha256(client_key).digest()
    server_key = hmac_module.new(salted_password, b"Server Key", hashlib.sha256).digest()

    auth_message = _compute_auth_message(comp_id, client_nonce, server_nonce, salt, iterations)

    client_signature = hmac_module.new(stored_key, auth_message, hashlib.sha256).digest()
    client_proof = bytes(a ^ b for a, b in zip(client_key, client_signature))

    expected_server_signature = hmac_module.new(server_key, auth_message, hashlib.sha256).digest()

    return client_proof, expected_server_signature


# ── utilities ─────────────────────────────────────────────────────────────────

# What a connection to the service, or an exchange over it, can fail with: the socket's own errors and timeouts, the
# service closing the connection part way through a reply, a reply whose canary is wrong, and a reply too short to
# unpack. Anything else is a fault in this script, and is left to stop it with its traceback.
_CONNECTION_ERRORS = (OSError,)
_EXCHANGE_ERRORS = (OSError, EOFError, ValueError, struct.error)


class TestFailure(Exception):
    """Raised by die() to abort the current scenario with RESULT: FAIL."""


def die(message: str) -> NoReturn:
    """Logs @p message as the scenario's failure and ends the scenario."""
    log(f"FAIL: {message}")
    raise TestFailure(message)


# ── PDU payload codec (all payload fields are little-endian) ──────────────────

def _encode_i64(value: int) -> bytes:
    return struct.pack("<q", value)

def _encode_i32(value: int) -> bytes:
    return struct.pack("<i", value)

def _encode_string(value: str) -> bytes:
    encoded = value.encode("utf-8")
    return struct.pack("<I", len(encoded)) + encoded

def _encode_bytes_field(value: bytes) -> bytes:
    return struct.pack("<I", len(value)) + value


def _decode_i64(data: bytes, offset: int) -> tuple[int, int]:
    return struct.unpack_from("<q", data, offset)[0], offset + 8

def _decode_i32(data: bytes, offset: int) -> tuple[int, int]:
    return struct.unpack_from("<i", data, offset)[0], offset + 4

def _decode_bytes_field(data: bytes, offset: int) -> tuple[bytes, int]:
    length = struct.unpack_from("<I", data, offset)[0]
    offset += 4
    return data[offset : offset + length], offset + length

def _decode_string(data: bytes, offset: int) -> tuple[str, int]:
    raw, new_offset = _decode_bytes_field(data, offset)
    return raw.decode("utf-8"), new_offset

def _decode_bool(data: bytes, offset: int) -> tuple[bool, int]:
    return bool(data[offset]), offset + 1


def _encode_authentication_request(request_id: int, comp_id: str, client_nonce: bytes) -> bytes:
    return _encode_i64(request_id) + _encode_string(comp_id) + _encode_bytes_field(client_nonce)

def _encode_authentication_proof(request_id: int, client_proof: bytes) -> bytes:
    return _encode_i64(request_id) + _encode_bytes_field(client_proof)


@dataclass
class SetCredentialResult:
    """The service's answer to a request to set a comp id's credential."""

    request_id: int
    comp_id: str
    outcome: int

@dataclass
class RemoveCredentialResult:
    """The service's answer to a request to remove a comp id's credential."""

    request_id: int
    comp_id: str
    outcome: int

@dataclass
class RestoreCredentialResult:
    """The service's answer to a request to restore a comp id's credential."""

    request_id: int
    comp_id: str
    outcome: int


@dataclass
class AuthenticationChallenge:
    """The service's challenge to a member logging on: the server's nonce, the salt and the iteration count to derive its key with."""

    request_id:   int
    server_nonce: bytes
    salt:         bytes
    iterations:   int

@dataclass
class GrantedSessionSettings:
    """The member's session settings that a grant carries: None for a setting the member has no value of its own for."""

    cancel_on_disconnect_enabled:              bool | None
    cancel_on_disconnect_grace_period_seconds: int | None
    throttle_limits:                           tuple[int, int, int]  # new orders, amends and cancels a second


@dataclass
class AuthenticationResult:
    """The service's verdict on a member's logon, with the server's signature that proves it holds the member's key."""

    request_id:            int
    outcome:               int
    server_signature:      bytes
    force_password_change: bool
    session_settings:      GrantedSessionSettings


def _decode_authentication_challenge(payload: bytes) -> AuthenticationChallenge:
    offset = 0
    request_id,   offset = _decode_i64(payload, offset)
    server_nonce, offset = _decode_bytes_field(payload, offset)
    salt,         offset = _decode_bytes_field(payload, offset)
    iterations,   offset = _decode_i32(payload, offset)
    return AuthenticationChallenge(request_id, server_nonce, salt, iterations)

def _decode_authentication_result(payload: bytes) -> AuthenticationResult:
    offset = 0
    request_id,            offset = _decode_i64(payload, offset)
    outcome,               offset = _decode_i32(payload, offset)
    server_signature,      offset = _decode_bytes_field(payload, offset)
    force_password_change, offset = _decode_bool(payload, offset)
    # An optional field is a byte saying whether it is present, then the value when it is.
    has_enabled, offset = _decode_bool(payload, offset)
    enabled = None
    if has_enabled:
        enabled, offset = _decode_bool(payload, offset)
    has_grace_period, offset = _decode_bool(payload, offset)
    grace_period = None
    if has_grace_period:
        grace_period, offset = _decode_i32(payload, offset)
    max_place, offset = _decode_i32(payload, offset)
    max_amend, offset = _decode_i32(payload, offset)
    max_cancel, offset = _decode_i32(payload, offset)
    return AuthenticationResult(request_id, outcome, server_signature, force_password_change,
                                GrantedSessionSettings(enabled, grace_period, (max_place, max_amend, max_cancel)))


# ── PDU send / receive ─────────────────────────────────────────────────────────

def _recv_exact(connection: socket.socket, size: int) -> bytes:
    data = b""
    while len(data) < size:
        chunk = connection.recv(size - len(data))
        if not chunk:
            raise EOFError("connection closed before all expected bytes arrived")
        data += chunk
    return data


def _send_pdu(connection: socket.socket, pdu_id: int, payload: bytes) -> None:
    header = struct.pack(PDU_HEADER_FORMAT,
                         len(payload), pdu_id, PDU_VERSION, 0, 0, PDU_CANARY, 0)
    connection.sendall(header + payload)


def _recv_pdu(connection: socket.socket, timeout: float) -> tuple[int, bytes]:
    """Receive one complete PDU. Returns (pdu_id, payload)."""
    connection.settimeout(timeout)
    header_bytes = _recv_exact(connection, PDU_HEADER_SIZE)
    byte_count, pdu_id, _version, _filler_a, _seq_no, canary, _filler_b = \
        struct.unpack(PDU_HEADER_FORMAT, header_bytes)
    if canary != PDU_CANARY:
        raise ValueError(f"PDU canary mismatch: expected 0x{PDU_CANARY:08X}, got 0x{canary:08X}")
    payload = _recv_exact(connection, byte_count) if byte_count > 0 else b""
    return pdu_id, payload


# ── TCP client ─────────────────────────────────────────────────────────────────

def _connect_tcp(host: str, port: int) -> socket.socket:
    sock = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    sock.connect((host, port))
    return sock


class ClientIdentity(enum.Enum):
    """Which certificate a client presents to the listener for administration."""
    OPERATOR = "the operator's certificate, which the service's authority signed"
    STRANGER = "a stranger's certificate, which another authority signed"
    NO_CERTIFICATE = "no certificate"


@dataclass(frozen=True)
class AdministrationListener:
    """Where a scenario's authentication service listens for administration, and the certificates of that listener
    and of the clients that connect to it."""
    port: int
    certificates: AdministrationCertificates


def _connect_tls(host: str, administration: AdministrationListener, identity: ClientIdentity) -> ssl.SSLSocket:
    """Connect to the listener for administration as @p identity. The client checks the service as the administration
    service does: its certificate must have been signed by the authority and must name @p host."""
    certificates = administration.certificates
    context = ssl.SSLContext(ssl.PROTOCOL_TLS_CLIENT)
    context.load_verify_locations(cafile=str(certificates.authority))
    if identity is ClientIdentity.OPERATOR:
        context.load_cert_chain(str(certificates.operator_certificate), str(certificates.operator_key))
    elif identity is ClientIdentity.STRANGER:
        context.load_cert_chain(str(certificates.stranger_certificate), str(certificates.stranger_key))
    raw = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    raw.connect((host, administration.port))
    return context.wrap_socket(raw, server_hostname=host)


# ── admin channel encode/decode ───────────────────────────────────────────────

# The session settings every SetCredentialRequest in this test sends: cancel-on-disconnect on, no grace period of the comp
# id's own, throttle limits that differ from one another and from 0 so that a grant carrying them shows they arrived, and
# the order gateways, as the administration service gives a new trading comp id.
SENT_CANCEL_ON_DISCONNECT_ENABLED = True
SENT_THROTTLE_LIMITS = (10, 20, 30)
SENT_GATEWAY_TYPES = ("order",)


def _encode_set_credential_request(request_id: int, comp_id: str,
                                    password: str, iterations: int) -> bytes:
    # A bool is one byte. An optional field is a byte saying whether it is present, then the value when it is: the grace
    # period is sent absent. A list is its number of entries, then each entry.
    return (
        _encode_i64(request_id) +
        _encode_string(comp_id) +
        _encode_string(password) +
        _encode_i32(iterations) +
        struct.pack("<?", SENT_CANCEL_ON_DISCONNECT_ENABLED) +
        struct.pack("<?", False) +
        b"".join(_encode_i32(limit) for limit in SENT_THROTTLE_LIMITS) +
        struct.pack("<I", len(SENT_GATEWAY_TYPES)) + b"".join(_encode_string(name) for name in SENT_GATEWAY_TYPES)
    )


def _decode_set_credential_result(payload: bytes) -> SetCredentialResult:
    offset = 0
    request_id, offset = _decode_i64(payload, offset)
    comp_id, offset = _decode_string(payload, offset)
    outcome, offset = _decode_i32(payload, offset)
    return SetCredentialResult(request_id=request_id, comp_id=comp_id, outcome=outcome)


def _do_set_credential(
    connection: ssl.SSLSocket,
    request_id: int,
    comp_id: str,
    password: str,
    iterations: int,
    *, reply_timeout: float,
) -> SetCredentialResult:
    """Send SetCredentialRequest over the TLS admin channel and return the result."""
    _send_pdu(connection, PDU_ID_SET_CREDENTIAL_REQUEST,
              _encode_set_credential_request(request_id, comp_id, password, iterations))
    pdu_id, payload = _recv_pdu(connection, reply_timeout)
    if pdu_id != PDU_ID_SET_CREDENTIAL_RESULT:
        die(f"expected PDU {PDU_ID_SET_CREDENTIAL_RESULT} (SetCredentialResult), got {pdu_id}")
    result = _decode_set_credential_result(payload)
    if result.request_id != request_id:
        die(f"SetCredentialResult request_id mismatch: expected {request_id}, got {result.request_id}")
    return result


def _encode_remove_credential_request(request_id: int, comp_id: str) -> bytes:
    return _encode_i64(request_id) + _encode_string(comp_id)


def _decode_remove_credential_result(payload: bytes) -> RemoveCredentialResult:
    offset = 0
    request_id, offset = _decode_i64(payload, offset)
    comp_id, offset = _decode_string(payload, offset)
    outcome, offset = _decode_i32(payload, offset)
    return RemoveCredentialResult(request_id=request_id, comp_id=comp_id, outcome=outcome)


def _do_remove_credential(
    connection: ssl.SSLSocket,
    request_id: int,
    comp_id: str,
    reply_timeout: float,
) -> RemoveCredentialResult:
    """Send RemoveCredentialRequest over the TLS admin channel and return the result."""
    _send_pdu(connection, PDU_ID_REMOVE_CREDENTIAL_REQUEST,
              _encode_remove_credential_request(request_id, comp_id))
    pdu_id, payload = _recv_pdu(connection, reply_timeout)
    if pdu_id != PDU_ID_REMOVE_CREDENTIAL_RESULT:
        die(f"expected PDU {PDU_ID_REMOVE_CREDENTIAL_RESULT} (RemoveCredentialResult), got {pdu_id}")
    result = _decode_remove_credential_result(payload)
    if result.request_id != request_id:
        die(f"RemoveCredentialResult request_id mismatch: expected {request_id}, got {result.request_id}")
    return result


def _encode_restore_credential_request(request_id: int, comp_id: str,
                                        stored_key: bytes, server_key: bytes,
                                        salt: bytes, *, iterations: int) -> bytes:
    return (
        _encode_i64(request_id) +
        _encode_string(comp_id) +
        _encode_bytes_field(stored_key) +
        _encode_bytes_field(server_key) +
        _encode_bytes_field(salt) +
        _encode_i32(iterations)
    )


def _decode_restore_credential_result(payload: bytes) -> RestoreCredentialResult:
    offset = 0
    request_id, offset = _decode_i64(payload, offset)
    comp_id, offset = _decode_string(payload, offset)
    outcome, offset = _decode_i32(payload, offset)
    return RestoreCredentialResult(request_id=request_id, comp_id=comp_id, outcome=outcome)


def _do_authentication_request_only(
    connection: socket.socket,
    request_id: int,
    comp_id: str,
    client_nonce: bytes,
    reply_timeout: float,
) -> AuthenticationResult | None:
    """
    Send one AuthenticationRequest and read the immediate response.

    Returns an AuthenticationResult if the service replies directly with PDU 503
    (e.g. UnknownUser when the credential is absent), or None if it replies with
    a challenge (PDU 501), which means the credential exists.
    """
    _send_pdu(connection, PDU_ID_AUTHENTICATION_REQUEST,
              _encode_authentication_request(request_id, comp_id, client_nonce))
    pdu_id, payload = _recv_pdu(connection, reply_timeout)
    if pdu_id == PDU_ID_AUTHENTICATION_RESULT:
        result = _decode_authentication_result(payload)
        if result.request_id != request_id:
            die(f"result request_id mismatch: expected {request_id}, got {result.request_id}")
        return result
    if pdu_id == PDU_ID_AUTHENTICATION_CHALLENGE:
        return None
    die(f"unexpected PDU {pdu_id} in response to AuthenticationRequest")


def _do_restore_credential(
    connection: ssl.SSLSocket,
    request_id: int,
    comp_id: str,
    stored_key: bytes,
    server_key: bytes,
    *, salt: bytes,
    iterations: int,
    reply_timeout: float,
) -> RestoreCredentialResult:
    """Send RestoreCredentialRequest over the TLS admin channel and return the result."""
    _send_pdu(connection, PDU_ID_RESTORE_CREDENTIAL_REQUEST,
              _encode_restore_credential_request(request_id, comp_id,
                                                  stored_key, server_key, salt, iterations=iterations))
    pdu_id, payload = _recv_pdu(connection, reply_timeout)
    if pdu_id != PDU_ID_RESTORE_CREDENTIAL_RESULT:
        die(f"expected PDU {PDU_ID_RESTORE_CREDENTIAL_RESULT} (RestoreCredentialResult), got {pdu_id}")
    result = _decode_restore_credential_result(payload)
    if result.request_id != request_id:
        die(f"RestoreCredentialResult request_id mismatch: expected {request_id}, got {result.request_id}")
    return result


# ── service helpers ────────────────────────────────────────────────────────────

def _find_free_port() -> int:
    with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as sock:
        sock.bind(("127.0.0.1", 0))
        return sock.getsockname()[1]


def _launch_service(binary_path: Path, log_path: Path,
                    config_path: Path) -> subprocess.Popen:
    log_path.parent.mkdir(parents=True, exist_ok=True)
    stdout_path = log_path.parent / "authentication_service.stdout"
    with open(stdout_path, "w", encoding="utf-8") as stdout_file:
        # Not in a with block: it outlives this function. The service under test, which runs until the scenario stops it.
        process = subprocess.Popen(
            [str(binary_path), str(log_path), str(config_path), "--trading-day", time.strftime("%Y%m%d")],
            stdout=stdout_file,
            stderr=subprocess.STDOUT,
        )
    log(f"  authentication_service — PID {process.pid}")
    return process


def _wait_for_service_ready(log_path: Path, timeout: float, marker: str) -> float:
    """
    Poll the service log for marker.
    Returns elapsed seconds. Raises TestFailure on timeout.
    """
    deadline = time.monotonic() + timeout
    t0 = time.monotonic()
    while time.monotonic() < deadline:
        if log_path.is_file():
            with open(log_path, "r", encoding="utf-8", errors="replace") as log_file:
                if marker in log_file.read():
                    return time.monotonic() - t0
        time.sleep(LOG_POLL_INTERVAL)
    die(f"authentication_service did not become ready within {timeout:.0f}s")


def _poll_log_for(log_path: Path, marker: str,
                  timeout: float, from_byte: int = 0) -> tuple[bool, float]:
    """
    Poll log_path for a line containing marker, starting at from_byte.
    Returns (found, elapsed_seconds).
    """
    deadline = time.monotonic() + timeout
    position = from_byte
    t0 = time.monotonic()
    while time.monotonic() < deadline:
        if log_path.is_file():
            with open(log_path, "r", encoding="utf-8", errors="replace") as log_file:
                log_file.seek(position)
                chunk = log_file.read()
                position = log_file.tell()
            if marker in chunk:
                return True, time.monotonic() - t0
        time.sleep(LOG_POLL_INTERVAL)
    return False, time.monotonic() - t0


def _shutdown_service(process: subprocess.Popen) -> None:
    if process.poll() is None:
        process.terminate()
    try:
        process.wait(timeout=SHUTDOWN_TIMEOUT)
    except subprocess.TimeoutExpired:
        log(f"  WARNING: service did not exit within {SHUTDOWN_TIMEOUT:.0f}s — SIGKILL")
        process.kill()
        process.wait()


@contextmanager
def _running_service(binary_path: Path, log_path: Path, config_path: Path, ready_timeout: float, ready_marker: str):
    """Starts the authentication service @p binary_path with the configuration @p config_path, writing its log to
    @p log_path, and waits up to @p ready_timeout seconds for the log to say @p ready_marker; then runs the body of the
    with statement, and stops the service when the body ends, however it ends. Ends the scenario, through die(), if the
    service exits at once or is not ready in time."""
    log("=== Starting authentication_service ===")
    process = _launch_service(binary_path, log_path, config_path)
    try:
        time.sleep(STARTUP_DELAY)
        if process.poll() is not None:
            die(f"authentication_service exited immediately "
                f"(exit code {process.returncode})")

        log(f"  Waiting for service ready "
            f"(timeout {ready_timeout:.0f}s) ...")
        elapsed = _wait_for_service_ready(log_path, ready_timeout, ready_marker)
        log(f"  service ready in {elapsed:.2f}s")
        log("")
        yield
    finally:
        log("")
        log("=== Shutting down authentication_service ===")
        _shutdown_service(process)
        log("  done")


# ── SCRAM exchange helper ──────────────────────────────────────────────────────

def _do_scram_exchange(
    connection: socket.socket,
    request_id: int,
    comp_id: str,
    client_nonce: bytes,
    reply_timeout: float,
    *, password: str = STUB_PASSWORD,
) -> tuple[AuthenticationChallenge, AuthenticationResult]:
    """
    Perform one full SCRAM-SHA-256 exchange on an established connection:
      Send AuthenticationRequest -> Receive AuthenticationChallenge ->
      Send AuthenticationProof  -> Receive AuthenticationResult.

    Computes the real ClientProof from STUB_PASSWORD and verifies the
    ServerSignature returned by the service.  Returns (challenge, result).
    Raises TestFailure if any check fails.
    """
    # Step 1 -- send AuthenticationRequest.
    _send_pdu(connection, PDU_ID_AUTHENTICATION_REQUEST,
              _encode_authentication_request(request_id, comp_id, client_nonce))

    # Step 2 -- receive AuthenticationChallenge.
    received_pdu_id, payload = _recv_pdu(connection, reply_timeout)
    if received_pdu_id != PDU_ID_AUTHENTICATION_CHALLENGE:
        die(f"expected PDU {PDU_ID_AUTHENTICATION_CHALLENGE} (AuthenticationChallenge), "
            f"got {received_pdu_id}")
    challenge = _decode_authentication_challenge(payload)

    if challenge.request_id != request_id:
        die(f"challenge request_id mismatch: expected {request_id}, "
            f"got {challenge.request_id}")
    if not challenge.server_nonce.startswith(client_nonce):
        die("server_nonce does not begin with client_nonce")
    if len(challenge.salt) == 0:
        die("challenge salt is empty")
    if challenge.iterations <= 0:
        die(f"challenge iterations must be positive, got {challenge.iterations}")

    # Step 3 -- compute real ClientProof and send AuthenticationProof.
    client_proof, expected_server_sig = _scram_compute(
        password, challenge.salt, challenge.iterations,
        comp_id, client_nonce, server_nonce=challenge.server_nonce)

    _send_pdu(connection, PDU_ID_AUTHENTICATION_PROOF,
              _encode_authentication_proof(request_id, client_proof))

    # Step 4 -- receive AuthenticationResult.
    received_pdu_id, payload = _recv_pdu(connection, reply_timeout)
    if received_pdu_id != PDU_ID_AUTHENTICATION_RESULT:
        die(f"expected PDU {PDU_ID_AUTHENTICATION_RESULT} (AuthenticationResult), "
            f"got {received_pdu_id}")
    result = _decode_authentication_result(payload)

    if result.request_id != request_id:
        die(f"result request_id mismatch: expected {request_id}, "
            f"got {result.request_id}")

    # Verify ServerSignature -- defeats MITM impersonation of the auth service.
    if result.outcome == AUTHENTICATION_OUTCOME_GRANTED:
        if result.server_signature != expected_server_sig:
            die(f"ServerSignature mismatch for request_id={request_id} comp_id={comp_id} "
                f"-- possible MITM or server crypto error")

    return challenge, result


# ── scenario runners ───────────────────────────────────────────────────────────

def _run_scenario_1(service_log: Path, port: int, args, _administration: AdministrationListener) -> bool:
    """Single full SCRAM exchange on one connection."""
    request_id   = 1
    comp_id      = "TEST_GATEWAY"
    client_nonce = os.urandom(16)
    log_pos      = service_log.stat().st_size if service_log.is_file() else 0

    log("=== Connecting client ===")
    try:
        connection = _connect_tcp("127.0.0.1", port)
    except _CONNECTION_ERRORS as exc:
        die(f"connect failed: {exc}")
    log("  connection established")

    log("=== Executing SCRAM exchange ===")
    try:
        challenge, result = _do_scram_exchange(
            connection, request_id, comp_id, client_nonce,
            args.reply_timeout)
        connection.close()
    except _EXCHANGE_ERRORS as exc:
        die(f"exchange failed: {exc}")

    log("=== Verifying outcome ===")
    if result.outcome != AUTHENTICATION_OUTCOME_GRANTED:
        die(f"expected outcome Granted (0), got {result.outcome}")
    if result.force_password_change:
        die("expected force_password_change=False, got True")

    log(f"  request_id echo       : OK ({request_id})")
    log("  server_nonce prefix   : OK (starts with client_nonce)")
    log(f"  salt length           : {len(challenge.salt)} bytes")
    log(f"  iterations            : {challenge.iterations}")
    log(f"  outcome               : Granted ({result.outcome})")
    log(f"  server_signature      : OK ({len(result.server_signature)} bytes verified)")
    log(f"  force_password_change : {result.force_password_change}")

    granted_marker = (f"{_SERVICE_GRANTED_MARKER} "
                      f"request_id={request_id} comp_id={comp_id}")
    found, elapsed = _poll_log_for(service_log, granted_marker,
                                   LOG_CONFIRM_TIMEOUT, log_pos)
    if not found:
        die(f"service log did not contain '{granted_marker}' within "
            f"{LOG_CONFIRM_TIMEOUT:.0f}s")
    log(f"  service log confirmed : OK ({elapsed:.2f}s)")

    return True


def _run_scenario_2(service_log: Path, port: int, args, _administration: AdministrationListener) -> bool:
    """Two sequential exchanges on a single connection."""
    log_pos = service_log.stat().st_size if service_log.is_file() else 0

    log("=== Connecting client ===")
    try:
        connection = _connect_tcp("127.0.0.1", port)
    except _CONNECTION_ERRORS as exc:
        die(f"connect failed: {exc}")
    log("  connection established")

    exchanges = [
        (1, "GATEWAY_ALPHA", os.urandom(16)),
        (2, "GATEWAY_BETA",  os.urandom(16)),
    ]

    for request_id, comp_id, client_nonce in exchanges:
        log(f"=== Exchange request_id={request_id} comp_id={comp_id} ===")
        try:
            _, result = _do_scram_exchange(
                connection, request_id, comp_id, client_nonce,
                args.reply_timeout)
        except _EXCHANGE_ERRORS as exc:
            die(f"exchange request_id={request_id}: {exc}")

        if result.outcome != AUTHENTICATION_OUTCOME_GRANTED:
            die(f"exchange request_id={request_id}: expected Granted (0), "
                f"got {result.outcome}")
        log("  outcome: Granted — OK")

    connection.close()

    log("=== Verifying service log ===")
    for request_id, comp_id, _ in exchanges:
        marker = (f"{_SERVICE_GRANTED_MARKER} "
                  f"request_id={request_id} comp_id={comp_id}")
        found, _ = _poll_log_for(service_log, marker,
                                  LOG_CONFIRM_TIMEOUT, log_pos)
        if not found:
            die(f"service log missing: '{marker}'")
    log("  service log confirmed: OK (both exchanges logged)")

    return True


def _run_scenario_3(service_log: Path, port: int, args, _administration: AdministrationListener) -> bool:
    """Three independent connections each with one full exchange."""
    log_pos = service_log.stat().st_size if service_log.is_file() else 0

    clients = [
        (10, "CLIENT_ONE",   os.urandom(16)),
        (11, "CLIENT_TWO",   os.urandom(16)),
        (12, "CLIENT_THREE", os.urandom(16)),
    ]

    log("=== Running three independent client exchanges ===")
    for request_id, comp_id, client_nonce in clients:
        log(f"  comp_id={comp_id} request_id={request_id}")
        try:
            connection = _connect_tcp("127.0.0.1", port)
            _, result = _do_scram_exchange(
                connection, request_id, comp_id, client_nonce,
                args.reply_timeout)
            connection.close()
        except _EXCHANGE_ERRORS as exc:
            die(f"client {comp_id}: exchange failed: {exc}")

        if result.outcome != AUTHENTICATION_OUTCOME_GRANTED:
            die(f"client {comp_id}: expected Granted (0), got {result.outcome}")
        log("    outcome: Granted — OK")

    log("=== Verifying service log ===")
    for request_id, comp_id, _ in clients:
        marker = (f"{_SERVICE_GRANTED_MARKER} "
                  f"request_id={request_id} comp_id={comp_id}")
        found, _ = _poll_log_for(service_log, marker,
                                  LOG_CONFIRM_TIMEOUT, log_pos)
        if not found:
            die(f"service log missing: '{marker}'")
    log("  service log confirmed: OK (all three clients logged)")

    return True


def _run_scenario_4(service_log: Path, port: int, args, administration: AdministrationListener) -> bool:
    """Update an existing comp_id's password via TLS admin channel, then authenticate."""
    comp_id      = "CLIENT_ONE"
    new_password = "new_secure_password_4"
    request_id   = 40

    log(f"=== Connecting to TLS admin channel (port {administration.port}) ===")
    admin_conn = _connect_tls("127.0.0.1", administration, ClientIdentity.OPERATOR)

    log(f"  SetCredentialRequest: comp_id={comp_id} new_password=<redacted>")
    result = _do_set_credential(admin_conn, request_id, comp_id, new_password, 0,
                                reply_timeout=args.reply_timeout)
    admin_conn.close()

    if result.outcome != SET_CREDENTIAL_OUTCOME_SUCCESS:
        die(f"SetCredentialResult outcome={result.outcome}, expected Success (0)")
    if result.comp_id != comp_id:
        die(f"SetCredentialResult comp_id='{result.comp_id}', expected '{comp_id}'")
    log("  SetCredentialResult: Success — OK")

    log("=== Verifying service log for credential update ===")
    log_pos = 0
    marker = f"SetCredentialRequest request_id={request_id} comp_id={comp_id}"
    found, _ = _poll_log_for(service_log, marker, args.reply_timeout, log_pos)
    if not found:
        die(f"service log missing: '{marker}'")
    log("  service log confirmed SetCredential: OK")

    log("=== Authenticating with the new password via PDU channel ===")
    client_nonce = os.urandom(16)
    pdu_conn = _connect_tcp("127.0.0.1", port)
    _, auth_result = _do_scram_exchange(pdu_conn, request_id + 1, comp_id,
                                        client_nonce, args.reply_timeout,
                                        password=new_password)
    pdu_conn.close()

    if auth_result.outcome != AUTHENTICATION_OUTCOME_GRANTED:
        die(f"expected Granted after credential update, got outcome={auth_result.outcome}")
    log("  authentication with new password: Granted — OK")

    return True


def _run_scenario_5(_service_log: Path, port: int, args, administration: AdministrationListener) -> bool:
    """Create a brand-new comp_id via TLS admin channel, then authenticate with it."""
    comp_id   = "BRAND_NEW_COMP"
    password  = "brand_new_password_5"
    request_id = 50

    log(f"=== Connecting to TLS admin channel (port {administration.port}) ===")
    admin_conn = _connect_tls("127.0.0.1", administration, ClientIdentity.OPERATOR)

    log(f"  SetCredentialRequest: comp_id={comp_id} (new identity)")
    result = _do_set_credential(admin_conn, request_id, comp_id, password, 4096,
                                reply_timeout=args.reply_timeout)
    admin_conn.close()

    if result.outcome != SET_CREDENTIAL_OUTCOME_SUCCESS:
        die(f"SetCredentialResult outcome={result.outcome}, expected Success (0)")
    log("  SetCredentialResult: Success — OK")

    log("=== Verifying new comp_id cannot authenticate with wrong password ===")
    pdu_conn = _connect_tcp("127.0.0.1", port)
    _, bad_result = _do_scram_exchange(pdu_conn, request_id + 1, comp_id,
                                       os.urandom(16), args.reply_timeout,
                                       password="definitely_wrong_password")
    pdu_conn.close()

    if bad_result.outcome == AUTHENTICATION_OUTCOME_GRANTED:
        die("authentication with wrong password should have failed but returned Granted")
    log(f"  wrong password rejected (outcome={bad_result.outcome}): OK")

    log("=== Authenticating with the correct password ===")
    pdu_conn = _connect_tcp("127.0.0.1", port)
    _, good_result = _do_scram_exchange(pdu_conn, request_id + 2, comp_id,
                                        os.urandom(16), args.reply_timeout,
                                        password=password)
    pdu_conn.close()

    if good_result.outcome != AUTHENTICATION_OUTCOME_GRANTED:
        die(f"expected Granted for new comp_id, got outcome={good_result.outcome}")
    log("  correct password: Granted — OK")

    # The grant carries the session settings sent with the password, so a gateway would apply the new comp id's throttle
    # limits and cancel-on-disconnect from its first logon, not only after the service next starts.
    granted = good_result.session_settings
    if granted.throttle_limits != SENT_THROTTLE_LIMITS:
        die(f"the grant carried throttle limits {granted.throttle_limits}, not the {SENT_THROTTLE_LIMITS} sent with the password")
    if granted.cancel_on_disconnect_enabled != SENT_CANCEL_ON_DISCONNECT_ENABLED:
        die(f"the grant carried cancel_on_disconnect_enabled={granted.cancel_on_disconnect_enabled}, "
            f"not the {SENT_CANCEL_ON_DISCONNECT_ENABLED} sent with the password")
    if granted.cancel_on_disconnect_grace_period_seconds is not None:
        die(f"the grant carried a grace period of {granted.cancel_on_disconnect_grace_period_seconds}s, but none was sent")
    log(f"  the grant carries the settings sent with the password: throttle limits {granted.throttle_limits}, "
        "cancel-on-disconnect on, no grace period of its own — OK")

    return True


def _run_scenario_6(service_log: Path, port: int, args, administration: AdministrationListener) -> bool:
    """Revoke a credential via PDU 512, restore it via PDU 514, verify authentication."""
    comp_id    = "CLIENT_ONE"
    request_id = 60

    stored_key_bytes = bytes.fromhex(STUB_STORED_KEY)
    server_key_bytes = bytes.fromhex(STUB_SERVER_KEY)
    salt_bytes       = bytes.fromhex(STUB_SALT)

    # Step 1: confirm baseline authentication works.
    log("=== Step 1: baseline authentication (Granted expected) ===")
    pdu_conn = _connect_tcp("127.0.0.1", port)
    _, result = _do_scram_exchange(pdu_conn, request_id, comp_id,
                                   os.urandom(16), args.reply_timeout)
    pdu_conn.close()
    if result.outcome != AUTHENTICATION_OUTCOME_GRANTED:
        die(f"baseline auth expected Granted, got outcome={result.outcome}")
    log("  baseline authentication: Granted — OK")

    # Step 2: remove the credential via PDU 512.
    log(f"=== Step 2: RemoveCredentialRequest (PDU 512) for comp_id={comp_id} ===")
    admin_conn = _connect_tls("127.0.0.1", administration, ClientIdentity.OPERATOR)
    remove_result = _do_remove_credential(admin_conn, request_id + 1, comp_id,
                                          args.reply_timeout)
    admin_conn.close()
    if remove_result.outcome != REMOVE_CREDENTIAL_OUTCOME_SUCCESS:
        die(f"RemoveCredentialResult outcome={remove_result.outcome}, expected Success (0)")
    log("  RemoveCredentialResult: Success — OK")

    # Step 3: confirm authentication now fails.
    # The service responds directly with AuthenticationResult (UnknownUser) when
    # the comp_id is absent — no challenge is issued, so we use the single-step helper.
    log("=== Step 3: authentication after removal (UnknownUser expected) ===")
    pdu_conn = _connect_tcp("127.0.0.1", port)
    immediate_result = _do_authentication_request_only(
        pdu_conn, request_id + 2, comp_id, os.urandom(16), args.reply_timeout)
    pdu_conn.close()
    if immediate_result is None:
        die("service issued a challenge for removed comp_id — credential was not removed")
    if immediate_result.outcome == AUTHENTICATION_OUTCOME_GRANTED:
        die("authentication after removal returned Granted — credential was not removed")
    log(f"  authentication after removal: outcome={immediate_result.outcome} (not Granted) — OK")

    # Step 4: restore the credential via PDU 514 using the original SCRAM fields.
    log(f"=== Step 4: RestoreCredentialRequest (PDU 514) for comp_id={comp_id} ===")
    admin_conn = _connect_tls("127.0.0.1", administration, ClientIdentity.OPERATOR)
    restore_result = _do_restore_credential(
        admin_conn, request_id + 3, comp_id,
        stored_key_bytes, server_key_bytes, salt=salt_bytes, iterations=STUB_ITERATIONS,
        reply_timeout=args.reply_timeout,
    )
    admin_conn.close()
    if restore_result.outcome != RESTORE_CREDENTIAL_OUTCOME_SUCCESS:
        die(f"RestoreCredentialResult outcome={restore_result.outcome}, expected Success (0)")
    log("  RestoreCredentialResult: Success — OK")

    # Step 5: confirm authentication works again with the original password.
    log("=== Step 5: authentication after restore (Granted expected) ===")
    pdu_conn = _connect_tcp("127.0.0.1", port)
    _, result = _do_scram_exchange(pdu_conn, request_id + 4, comp_id,
                                   os.urandom(16), args.reply_timeout)
    pdu_conn.close()
    if result.outcome != AUTHENTICATION_OUTCOME_GRANTED:
        die(f"authentication after restore expected Granted, got outcome={result.outcome}")
    log("  authentication after restore: Granted — OK")

    log("=== Verifying service log ===")
    found, _ = _poll_log_for(service_log,
                              f"RestoreCredentialRequest request_id={request_id + 3} "
                              f"comp_id={comp_id}",
                              LOG_CONFIRM_TIMEOUT)
    if not found:
        die("service log did not confirm RestoreCredentialRequest")
    log("  service log confirmed RestoreCredentialRequest: OK")

    return True


# The service's inactivity limit for scenario 7, which must be short enough to wait out. Every other scenario uses the
# deployed value.
_HEARTBEAT_SCENARIO_INACTIVITY_LIMIT_SECONDS = 2


def _run_scenario_7(_service_log: Path, port: int, args, _administration: AdministrationListener) -> bool:
    """Heartbeats are answered and keep a connection open; without them the service closes it."""
    limit = _HEARTBEAT_SCENARIO_INACTIVITY_LIMIT_SECONDS
    pdu_conn = _connect_tcp("127.0.0.1", port)

    log(f"=== Sending a heartbeat every 0.5s for {2 * limit}s, twice the inactivity limit ===")
    answered = 0
    started = time.monotonic()
    while time.monotonic() - started < 2 * limit:
        heartbeat_number = answered + 1
        _send_pdu(pdu_conn, PDU_ID_AUTHENTICATION_HEARTBEAT, _encode_i64(heartbeat_number))
        try:
            pdu_id, payload = _recv_pdu(pdu_conn, args.reply_timeout)
        except EOFError:
            die(f"the service closed a connection that was sending heartbeats, after {time.monotonic() - started:.1f}s")
        except socket.timeout:
            die(f"heartbeat {heartbeat_number} was not answered within {args.reply_timeout:.0f}s")
        if pdu_id != PDU_ID_AUTHENTICATION_HEARTBEAT_ANSWER:
            die(f"expected AuthenticationHeartbeatAnswer (PDU {PDU_ID_AUTHENTICATION_HEARTBEAT_ANSWER}), got PDU {pdu_id}")
        echoed, _ = _decode_i64(payload, 0)
        if echoed != heartbeat_number:
            die(f"AuthenticationHeartbeatAnswer echoed heartbeat {echoed}, expected {heartbeat_number}")
        answered += 1
        time.sleep(0.5)
    log(f"  {answered} heartbeats sent, every one answered, and the connection is still open after {2 * limit}s -- OK")

    log("=== Sending nothing: the service must close the connection ===")
    silent_from = time.monotonic()
    pdu_conn.settimeout(limit + 3.0)
    try:
        data = pdu_conn.recv(1)
    except socket.timeout:
        die(f"the service did not close a silent connection within {limit + 3.0:.0f}s of its last heartbeat")
    closed_after = time.monotonic() - silent_from
    if data:
        die(f"expected the connection to be closed, but {len(data)} byte(s) arrived")
    if closed_after < limit - 0.5:
        die(f"the service closed the connection after {closed_after:.1f}s of silence, sooner than its {limit}s limit")
    log(f"  closed by the service after {closed_after:.1f}s of silence -- OK")
    pdu_conn.close()
    return True


def _run_scenario_8(_service_log: Path, port: int, args, _administration: AdministrationListener) -> bool:
    """An unknown comp_id is answered UnknownUser at once, and the connection stays usable."""
    request_id = 80
    pdu_conn = _connect_tcp("127.0.0.1", port)

    log("=== AuthenticationRequest for a comp_id that is not in credentials.toml ===")
    result = _do_authentication_request_only(pdu_conn, request_id, "NO_SUCH_COMP_ID", os.urandom(16), args.reply_timeout)
    if result is None:
        die("the service challenged an unknown comp_id instead of answering UnknownUser")
    if result.outcome != AUTHENTICATION_OUTCOME_UNKNOWN_USER:
        die(f"expected outcome UnknownUser ({AUTHENTICATION_OUTCOME_UNKNOWN_USER}), got {result.outcome}")
    log("  AuthenticationResult UnknownUser, no challenge -- OK")

    log("=== A known comp_id on the same connection ===")
    _, granted = _do_scram_exchange(pdu_conn, request_id + 1, "CLIENT_ONE", os.urandom(16), args.reply_timeout)
    pdu_conn.close()
    if granted.outcome != AUTHENTICATION_OUTCOME_GRANTED:
        die(f"expected Granted for CLIENT_ONE after the unknown comp_id, got outcome={granted.outcome}")
    log("  CLIENT_ONE: Granted -- OK")
    return True


# ── scenario registry ──────────────────────────────────────────────────────────

def _expect_administrator_refused(port: int, args, administration: AdministrationListener, identity: ClientIdentity, request_id: int) -> bool:
    """Connects to the listener for administration as @p identity and tries to set CLIENT_ONE's password, which the
    service must refuse: whoever connects there can set any member's password (BUG-0343). The refusal may come in the
    handshake or, with TLS 1.3, when the client first reads; either way no SetCredentialResult may arrive. Then
    CLIENT_ONE must still log on with its original password, which shows nothing was changed."""
    comp_id = "CLIENT_ONE"
    log(f"=== Connecting to the TLS admin channel (port {administration.port}) presenting {identity.value} ===")
    try:
        admin_conn = _connect_tls("127.0.0.1", administration, identity)
    except (ssl.SSLError, OSError) as error:
        log(f"  the handshake was refused: {error} -- OK")
    else:
        try:
            _send_pdu(admin_conn, PDU_ID_SET_CREDENTIAL_REQUEST,
                      _encode_set_credential_request(request_id, comp_id, "a password the service must not take", 0))
            pdu_id, _ = _recv_pdu(admin_conn, args.reply_timeout)
            die(f"the service answered PDU {pdu_id} to a client presenting {identity.value}")
        except (ssl.SSLError, OSError, EOFError) as error:
            log(f"  the connection was refused: {error} -- OK")
        finally:
            admin_conn.close()

    log("=== Authenticating with the original password via PDU channel ===")
    pdu_conn = _connect_tcp("127.0.0.1", port)
    _, auth_result = _do_scram_exchange(pdu_conn, request_id + 1, comp_id, os.urandom(16), args.reply_timeout)
    pdu_conn.close()
    if auth_result.outcome != AUTHENTICATION_OUTCOME_GRANTED:
        die(f"CLIENT_ONE no longer logs on with its original password (outcome={auth_result.outcome}): its password was changed")
    log("  authentication with the original password: Granted -- OK")
    return True


def _run_scenario_9(_service_log: Path, port: int, args, administration: AdministrationListener) -> bool:
    """A client presenting no certificate cannot set a password."""
    return _expect_administrator_refused(port, args, administration, ClientIdentity.NO_CERTIFICATE, 90)


def _run_scenario_10(_service_log: Path, port: int, args, administration: AdministrationListener) -> bool:
    """A client whose certificate another authority signed cannot set a password."""
    return _expect_administrator_refused(port, args, administration, ClientIdentity.STRANGER, 100)


_SCENARIOS = [
    (1, "single_exchange",
     "Single full SCRAM exchange (one connection, one request_id)",
     "outcome=Granted; request_id echoed; server_nonce starts with client_nonce",
     _run_scenario_1),
    (2, "sequential_exchanges_same_connection",
     "Two sequential exchanges on one PDU connection",
     "both exchanges complete with Granted; each request_id correctly correlated",
     _run_scenario_2),
    (3, "multiple_clients",
     "Three independent PDU connections each performing one full exchange",
     "all three exchanges complete with Granted; all logged in service log",
     _run_scenario_3),
    (4, "set_credential_update",
     "Update existing comp_id password via TLS admin channel; re-authenticate",
     "SetCredential Success; subsequent SCRAM exchange with new password: Granted",
     _run_scenario_4),
    (5, "set_credential_new_comp_id",
     "Create new comp_id via TLS admin channel; authenticate with it",
     "SetCredential Success; wrong password rejected; correct password: Granted, with the session settings sent",
     _run_scenario_5),
    (6, "restore_credential_revoke_and_restore",
     "Revoke credential via PDU 512, restore via PDU 514, re-authenticate",
     "Remove Success; auth fails (UnknownUser); Restore Success; auth Granted again",
     _run_scenario_6),
    (7, "heartbeat_keeps_connection_open",
     "Heartbeats are answered and keep a connection open past the inactivity limit",
     "every heartbeat answered; open after twice the limit; closed by the service once silent",
     _run_scenario_7),
    (8, "unknown_comp_id",
     "A comp_id never provisioned is refused at once; the connection stays usable",
     "UnknownUser with no challenge; then CLIENT_ONE Granted on the same connection",
     _run_scenario_8),
    (9, "administrator_without_certificate_refused",
     "A client presenting no certificate cannot set a password over the TLS admin channel",
     "the connection is refused with no SetCredentialResult; CLIENT_ONE's password is unchanged",
     _run_scenario_9),
    (10, "administrator_with_stranger_certificate_refused",
     "A client whose certificate another authority signed cannot set a password over the TLS admin channel",
     "the connection is refused with no SetCredentialResult; CLIENT_ONE's password is unchanged",
     _run_scenario_10),
]

_SCENARIO_MAP = {
    number: (short_name, description, expected_outcome, runner)
    for number, short_name, description, expected_outcome, runner in _SCENARIOS
}


# ── per-scenario driver ────────────────────────────────────────────────────────

def run_scenario(
    number: int,
    binary_path: Path,
    temp_dir: Path,
    args,
    certificates: AdministrationCertificates,
) -> bool:
    """Starts the authentication service in its own configuration, runs scenario @p number against it, stops it, and
    returns whether the scenario passed."""
    _, description, expected_outcome, runner = _SCENARIO_MAP[number]
    tls_mode = args.tls

    listen_port = _find_free_port()
    config_path = temp_dir / f"scenario_{number}.toml"
    log_path    = temp_dir / f"scenario_{number}" / "authentication_service.log"

    # An admin port always, because [admin] is required by the loader.
    admin_port = _find_free_port()
    inactivity_limit = f"{_HEARTBEAT_SCENARIO_INACTIVITY_LIMIT_SECONDS}s" if number == 7 else "600s"
    write_authentication_service_toml(config_path, listen_port, admin_port, certificates,
                                      connection_inactivity_limit=inactivity_limit)
    ready_marker = _SERVICE_READY_MARKER_TLS if tls_mode else _SERVICE_READY_MARKER_PDU

    log("=" * 60)
    log(f"  auth_service_test  —  Scenario {number}: {description}")
    log("=" * 60)
    log(f"  port             : {listen_port}")
    if tls_mode:
        log(f"  admin port       : {admin_port}")
    log(f"  expected outcome : {expected_outcome}")
    log("")

    try:
        with _running_service(binary_path, log_path, config_path, args.ready_timeout, ready_marker):
            result_pass = runner(log_path, listen_port, args, AdministrationListener(admin_port, certificates))
    except TestFailure:
        # die() has already logged why.
        result_pass = False
    except KeyboardInterrupt:
        log("Interrupted — the service has been stopped")
        result_pass = False

    log_scenario_result(result_pass, number, description)
    return result_pass


# ── main ──────────────────────────────────────────────────────────────────────

_TLS_ADMIN_SCENARIOS = frozenset({4, 5, 6, 9, 10})


def _run_scenarios(scenarios_to_run: list[int], binary_path: Path, temp_dir: Path, args) -> bool:
    """Runs each scenario in turn, each with a service of its own sharing one set of certificates made in @p temp_dir,
    logs the summary, and returns whether every one passed."""
    certificates = generate_administration_certificates(temp_dir)
    results: list[tuple[int, str, bool]] = []
    for scenario_number in scenarios_to_run:
        short_name = _SCENARIO_MAP[scenario_number][0]
        passed = run_scenario(scenario_number, binary_path, temp_dir, args, certificates)
        results.append((scenario_number, short_name, passed))
        log("")
    log_summary(results)
    return all(passed for _, _, passed in results)


def main() -> None:
    """Runs the scenarios asked for, or every one, and exits 1 if any failed or the service could not be found."""
    all_scenario_numbers = [entry[0] for entry in _SCENARIOS]

    parser = argparse.ArgumentParser(
        description=__doc__,
        formatter_class=argparse.RawDescriptionHelpFormatter,
    )
    parser.add_argument(
        "--tls", action="store_true", default=False,
        help=(
            "Enable TLS admin listener.  Required to run scenarios 4 and 5.  "
            "Without --tls only scenarios 1-3 (plain PDU) are available."
        ),
    )
    parser.add_argument(
        "--scenario", type=scenario_number_or_all, default="all", metavar="N|all",
        help=(
            "Scenario to run, or 'all' to run every available scenario in order. "
            "Valid numbers: "
            + ", ".join(str(n) for n in all_scenario_numbers)
            + ".  (default: all)"
        ),
    )
    add_install_prefix_argument(parser)
    parser.add_argument(
        "--ready-timeout", type=float, default=5.0, metavar="SECS",
        help="Max seconds for service startup (default: 5)",
    )
    parser.add_argument(
        "--reply-timeout", type=float, default=5.0, metavar="SECS",
        help="Max seconds to wait for each PDU reply (default: 5)",
    )
    args = parser.parse_args()

    valid_scenario_numbers = (
        all_scenario_numbers if args.tls
        else [n for n in all_scenario_numbers if n not in _TLS_ADMIN_SCENARIOS]
    )

    project_root  = Path(__file__).resolve().parent.parent
    raw_prefix  = args.prefix
    prefix_path = Path(raw_prefix)
    if not prefix_path.is_absolute():
        prefix_path = (project_root / prefix_path).resolve()

    if not prefix_path.is_dir():
        print(f"error: install prefix '{prefix_path}' does not exist",
              file=sys.stderr)
        sys.exit(1)

    binary_path = prefix_path / "bin" / "authentication_service"
    if not binary_path.is_file() or not os.access(binary_path, os.X_OK):
        print(f"error: binary not found or not executable: {binary_path}",
              file=sys.stderr)
        sys.exit(1)

    lib_dir  = str(prefix_path / "lib")
    existing = os.environ.get("LD_LIBRARY_PATH", "")
    os.environ["LD_LIBRARY_PATH"] = f"{lib_dir}:{existing}" if existing else lib_dir

    if args.scenario == "all":
        scenarios_to_run = valid_scenario_numbers
    else:
        scenario_number = args.scenario
        if scenario_number not in _SCENARIO_MAP:
            print(f"error: unknown scenario {scenario_number}; valid: "
                  + ", ".join(str(n) for n in all_scenario_numbers),
                  file=sys.stderr)
            sys.exit(1)
        if scenario_number in _TLS_ADMIN_SCENARIOS and not args.tls:
            print(f"error: scenario {scenario_number} requires --tls",
                  file=sys.stderr)
            sys.exit(1)
        scenarios_to_run = [scenario_number]

    # In tmp/ under the directory the script is run from, not the shared /tmp: nothing the project
    # runs writes to a machine-wide directory.
    scratch_root = Path.cwd() / "tmp"
    scratch_root.mkdir(exist_ok=True)
    with tempfile.TemporaryDirectory(prefix="auth_service_test_", dir=scratch_root) as tmp_str:
        temp_dir = Path(tmp_str)
        log(f"Temporary directory: {temp_dir}")
        log("")

        overall_pass = _run_scenarios(scenarios_to_run, binary_path, temp_dir, args)

    sys.exit(0 if overall_pass else 1)


if __name__ == "__main__":
    main()

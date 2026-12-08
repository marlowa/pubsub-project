#!/usr/bin/env python3
# Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
# SPDX-License-Identifier: Apache-2.0
"""A FIX member session that a test harness drives: it logs on, sends orders when told to, and records every message
it receives.

scripts/ha_test.py starts one of these for each member session a scenario needs. The session is driven by lines on
standard input:

    orders N    send N New Order Single messages, with ClOrdIDs ord1, ord2, ... numbered on from the last; the first
                is ord1 unless --first-order-number says otherwise
    resend B E  send a ResendRequest for the gateway's messages numbered B to E, E being 0 for all after B; what comes
                back is recorded like everything else, and duplicates of messages already received change nothing
    logout      send a Logout, wait for the gateway's, and exit

At the end of standard input the session carries on until the gateway logs it out or the process is killed, which is
how a scenario drops a member without a Logout. Every message the session receives is written, as it arrives, as one
line of JSON to the file --received names: an object mapping each tag to its value, the first value where a tag repeats
inside a repeating group.

The session keeps to the FIX session rules a member must keep to:

  - It answers heartbeats and test requests, and sends a heartbeat when it has sent nothing for its heartbeat interval.
  - With --keep-sequence-numbers it does not ask the venue to reset the session's numbering at logon, and with
    --sequence-store it keeps both its own next number and the number it next expects from the venue in a file, so that
    a session started again carries on from where the last one stopped.
  - When a message arrives numbered above the number it expects, the Logon included, it sends a ResendRequest from the
    number it expects, and takes the messages sent again (PossDupFlag=Y) and the gap fills (SequenceReset) until the
    gap is closed. --next-expected-inbound starts it expecting a lower number than the venue has reached, which is how
    a test makes such a gap on purpose.
  - When the venue asks it to send messages again, it answers with a gap fill to its next number: a member's orders
    are not sent twice.

Exit status: 0 after a Logout in either direction, 2 when the session could not be established, 3 when it failed after
logon, for example on a message numbered below the expected number without PossDupFlag.
"""

from __future__ import annotations

import argparse
import json
import os
import select
import socket
import sys
import threading
import time
from dataclasses import dataclass, field
from pathlib import Path
from typing import IO

from fix_file_protocol import FixFileClientError, FixMessageBuffer, FixProtocolError, format_current_time, parse_wire_fields

EXIT_LOGGED_OUT = 0
EXIT_NOT_ESTABLISHED = 2
EXIT_SESSION_FAILED = 3

BEGIN_STRING = "FIXT.1.1"
# DefaultApplVerID(1137) on the Logon: 8 is FIX 5.0 SP1, which the gateway expects.
DEFAULT_APPL_VER_ID = "8"
# How long a read waits before the session checks its heartbeat timers.
READ_TIMEOUT_SECONDS = 0.5
# How many orders may be unanswered before the session waits for answers to send more. A gateway stops sending to a
# member that does not read what it is sent, and the reading thread here shares the Python interpreter with the sending
# thread; without a limit, a burst of hundreds of thousands of orders gets so far ahead of the reading that the gateway
# gives up on the member.
MAX_UNANSWERED_ORDERS = 10_000

# A New Order Single's fields after ClOrdID(11) and before TransactTime(60), and after TransactTime: an order with every
# repeating group the venue's data dictionary defines, the same order the FIX load client sends, so that the venue does
# the same work for each order whichever client sent it.
_ORDER_BEFORE_TRANSACT_TIME = (
    "453=0\x0178=1\x0179=Account1\x01539=1\x01524=nestedpartyID1\x01804=1\x01545=subnestedpartyID1\x0155=BHP\x01"
    "711=3\x01311=BLAH\x01879=916.0\x01311=FOO\x01457=2\x01458=UnderBlah\x01458=OverFoo\x01311=BOOM\x01887=5\x01"
    "888=Reverera\x01888=Orlanda\x01888=Withroon\x01888=Longweed\x01888=Blechnod\x0154=1\x01")
_ORDER_AFTER_TRANSACT_TIME = "38=1657.0\x0140=2\x0144=31.94852\x0159=4\x01"


class InboundSequence:
    """The number a session next expects from the venue, and the gap it is waiting for the venue to fill.

    A message numbered as expected is taken and the expected number moves on. A message numbered above it shows that
    messages are missing: the first such message asks for a ResendRequest, and every such message is held as received,
    so that once the gap is filled the expected number moves past it. A message numbered below it was received before,
    and is a duplicate if it says so with PossDupFlag=Y; without that it is a fault the session cannot recover from.
    """

    def __init__(self, expected: int) -> None:
        self.expected = expected
        # The numbers received above a gap, waiting for the gap to be filled.
        self._ahead: set[int] = set()
        # Where the outstanding ResendRequest asked from, or None when none is outstanding.
        self.resend_requested_from: int | None = None

    def receive(self, number: int, poss_dup: bool) -> str:
        """Takes a message numbered @p number, marked as a possible duplicate when @p poss_dup, and says what it is:
        "in order", "gap" when it opens a gap and a ResendRequest is to be sent, "ahead" when it arrives above a gap
        already asked about, "duplicate", or "too low"."""
        if number == self.expected:
            self._move_to(self.expected + 1)
            return "in order"
        if number > self.expected:
            self._ahead.add(number)
            if self.resend_requested_from is None:
                self.resend_requested_from = self.expected
                return "gap"
            return "ahead"
        return "duplicate" if poss_dup else "too low"

    def fill_to(self, new_number: int) -> None:
        """A gap fill or reset (SequenceReset) says the next message is numbered @p new_number. A gap fill never moves
        the expected number back."""
        if new_number > self.expected:
            self._move_to(new_number)

    def _move_to(self, number: int) -> None:
        self.expected = number
        self._ahead = {held for held in self._ahead if held >= number}
        while self.expected in self._ahead:
            self._ahead.discard(self.expected)
            self.expected += 1
        if not self._ahead:
            self.resend_requested_from = None


class SequenceStore:
    """The session's next outbound number and the number it next expects from the venue, kept in a file.

    Written in place, as two fixed-width numbers, every time either changes: one system call, so that a session killed
    at any moment leaves the numbers it had reached for the next session to carry on from. With no file named, nothing
    is kept."""

    _WIDTH = 20

    def __init__(self, path: Path | None) -> None:
        self._descriptor = os.open(path, os.O_RDWR | os.O_CREAT, 0o644) if path is not None else None

    def load(self) -> tuple[int, int] | None:
        """The numbers last kept, outbound then inbound, or None if the file is new or was never named."""
        if self._descriptor is None:
            return None
        text = os.pread(self._descriptor, 2 * self._WIDTH + 2, 0).decode("ascii").split()
        if len(text) != 2 or not all(part.isdigit() for part in text):
            return None
        return int(text[0]), int(text[1])

    def save(self, outbound: int, inbound: int) -> None:
        """Keeps @p outbound and @p inbound."""
        if self._descriptor is not None:
            os.pwrite(self._descriptor, f"{outbound:0{self._WIDTH}d} {inbound:0{self._WIDTH}d}\n".encode("ascii"), 0)

    def close(self) -> None:
        """Closes the file."""
        if self._descriptor is not None:
            os.close(self._descriptor)
            self._descriptor = None


@dataclass
class SessionSettings:
    """What the session is told on its command line: where to connect, who it is, and how it numbers its messages."""

    address: tuple[str, int]
    sender_comp_id: str
    target_comp_id: str
    password: str
    heartbeat_seconds: int
    reset_sequence_numbers: bool
    logon_timeout_seconds: float


@dataclass
class Numbering:
    """The session's next outbound number, the numbers it expects from the venue, and the file both are kept in."""

    next_outbound: int
    inbound: InboundSequence
    store: SequenceStore

    def save(self) -> None:
        """Keeps the next outbound number and the expected inbound number in the store."""
        self.store.save(self.next_outbound, self.inbound.expected)


def joined(fields: list[tuple[str, str]]) -> str:
    """@p fields as they go on the wire, each tag=value followed by SOH."""
    return "".join(f"{tag}={value}\x01" for tag, value in fields)


class OrderWindow:
    """The orders the session has sent and the answers it has had: it numbers the orders, and holds back the next one
    while too many are unanswered.

    An order is answered by its first execution report, New or Rejected, or by a Reject or a BusinessMessageReject. A
    report sent again, marked PossDupFlag=Y, answers nothing new and is not counted."""

    def __init__(self, limit: int) -> None:
        self.limit = limit
        # The number in the next order's ClOrdID, which is ord followed by this number.
        self.next_order_number = 1
        self._unanswered = 0
        self._answered = threading.Condition()

    @property
    def unanswered(self) -> int:
        """How many orders have been sent and not yet answered."""
        with self._answered:
            return self._unanswered

    def wait_for_room(self, ended: threading.Event) -> None:
        """Waits until fewer than the limit are unanswered, or until @p ended is set, then counts one more order sent."""
        with self._answered:
            while self._unanswered >= self.limit and not ended.is_set():
                self._answered.wait(0.1)
            self._unanswered += 1

    def answer(self, fields: dict[str, str]) -> None:
        """Counts the message @p fields as an answer if it is one."""
        msg_type = fields.get("35")
        is_answer = msg_type in ("3", "j") or (msg_type == "8" and fields.get("150") in ("0", "8"))
        if is_answer and fields.get("43") != "Y":
            with self._answered:
                self._unanswered = max(0, self._unanswered - 1)
                self._answered.notify()


@dataclass
class SessionStatus:
    """What has happened to the session, set by the thread that reads the venue's messages."""

    logged_on: threading.Event = field(default_factory=threading.Event)
    ended: threading.Event = field(default_factory=threading.Event)
    logout_sent: bool = False
    failure: str | None = None
    last_sent: float = field(default_factory=time.monotonic)
    last_received: float = field(default_factory=time.monotonic)
    test_request_sent: float | None = None


class MemberSession:
    """One FIX session to the gateway, as a member keeps it; see the module's description."""

    def __init__(self, settings: SessionSettings, numbering: Numbering, received: IO[str],
                 max_unanswered_orders: int = MAX_UNANSWERED_ORDERS) -> None:
        self._settings = settings
        self._numbering = numbering
        self._received = received
        # The orders sent and answered, and the number of the next ClOrdID.
        self.orders = OrderWindow(max_unanswered_orders)
        self._status = SessionStatus()
        self._socket: socket.socket | None = None
        self._send_lock = threading.Lock()

    @property
    def status(self) -> SessionStatus:
        """What has happened to the session."""
        return self._status

    @property
    def expected_inbound(self) -> int:
        """The number the session next expects from the venue."""
        return self._numbering.inbound.expected

    def connect_and_log_on(self) -> None:
        """Connects, sends the Logon and waits for the gateway's; raises FixFileClientError if it does not come."""
        settings = self._settings
        self._socket = socket.create_connection(settings.address, timeout=settings.logon_timeout_seconds)
        self._socket.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
        # No timeout on the socket itself: a send to a gateway that has stopped reading waits until it reads again, as a
        # member's would. The reading thread waits for data with select instead, so that it can keep the heartbeats.
        self._socket.settimeout(None)
        threading.Thread(target=self._read_loop, name="fix-session-reader", daemon=True).start()
        logon = [("98", "0"), ("108", str(settings.heartbeat_seconds))]
        if settings.reset_sequence_numbers:
            logon.append(("141", "Y"))
        if settings.password:
            logon.append(("554", settings.password))
        logon.append(("1137", DEFAULT_APPL_VER_ID))
        self._send("A", joined(logon))
        deadline = time.monotonic() + settings.logon_timeout_seconds
        while not self._status.logged_on.is_set() and not self._status.ended.is_set() and time.monotonic() < deadline:
            self._status.logged_on.wait(0.05)
        if not self._status.logged_on.is_set():
            raise FixFileClientError(self._status.failure or f"no Logon from the gateway within {settings.logon_timeout_seconds:.0f}s")

    def send_orders(self, count: int) -> None:
        """Sends @p count New Order Single messages, numbered on from the last ClOrdID sent, waiting whenever
        MAX_UNANSWERED_ORDERS of them are unanswered."""
        for _ in range(count):
            self.orders.wait_for_room(self._status.ended)
            number = self.orders.next_order_number
            self.orders.next_order_number += 1
            self._send("D", f"11=ord{number}\x01{_ORDER_BEFORE_TRANSACT_TIME}60={format_current_time()}\x01"
                       f"{_ORDER_AFTER_TRANSACT_TIME}")

    def ask_for_resend(self, begin: int, end: int) -> None:
        """Sends a ResendRequest for the gateway's messages numbered @p begin to @p end, 0 meaning all after @p begin."""
        self._send("2", joined([("7", str(begin)), ("16", str(end))]))

    def log_out(self, timeout: float) -> bool:
        """Sends a Logout and waits up to @p timeout seconds for the gateway's; True if it came."""
        self._status.logout_sent = True
        self._send("5", "")
        return self._status.ended.wait(timeout)

    def close(self) -> None:
        """Closes the connection."""
        if self._socket is not None:
            self._socket.close()

    def _send(self, msg_type: str, body: str, number: int | None = None, poss_dup: bool = False) -> None:
        """Sends one message of type @p msg_type with @p body, its fields already joined, after the standard header.

        It takes the next outbound number, unless @p number gives the one to use, as a gap fill does, which then does
        not move the next number on."""
        with self._send_lock:
            sequence = self._numbering.next_outbound if number is None else number
            now = format_current_time()
            # A message marked as possibly sent before carries OrigSendingTime(122) too, as FIX requires.
            header = (f"35={msg_type}\x0149={self._settings.sender_comp_id}\x0156={self._settings.target_comp_id}\x01"
                      f"34={sequence}\x01" + (f"43=Y\x0152={now}\x01122={now}\x01" if poss_dup else f"52={now}\x01"))
            encoded = (header + body).encode("ascii")
            message = f"8={BEGIN_STRING}\x019={len(encoded)}\x01".encode("ascii") + encoded
            message += f"10={sum(message) % 256:03d}\x01".encode("ascii")
            assert self._socket is not None
            self._socket.sendall(message)
            if number is None:
                self._numbering.next_outbound += 1
                self._numbering.save()
            self._status.last_sent = time.monotonic()

    def _read_loop(self) -> None:
        """Reads the gateway's messages until the session ends, recording each and acting on it."""
        buffer = FixMessageBuffer()
        try:
            while not self._status.ended.is_set():
                self._keep_alive()
                assert self._socket is not None
                readable, _, _ = select.select([self._socket], [], [], READ_TIMEOUT_SECONDS)
                if not readable:
                    continue
                data = self._socket.recv(65536)
                if not data:
                    if not self._status.logout_sent:
                        self._status.failure = self._status.failure or "the gateway closed the connection"
                    break
                for message in buffer.append(data):
                    self._handle(message)
                # Once for each read rather than for each message, which costs a system call each.
                self._received.flush()
                with self._send_lock:
                    self._numbering.save()
        except (OSError, FixFileClientError, ValueError) as error:
            self._status.failure = self._status.failure or str(error)
        self._received.flush()
        self._status.ended.set()

    def _handle(self, message: bytes) -> None:
        """Records one message from the gateway, checks its number, and acts on it."""
        fields: dict[str, str] = {}
        for tag, value in parse_wire_fields(message):
            fields.setdefault(tag, value)
        self._received.write(json.dumps(fields) + "\n")
        self.orders.answer(fields)
        self._status.last_received = time.monotonic()
        self._status.test_request_sent = None
        msg_type, number = fields.get("35", ""), int(fields.get("34", "0"))
        if msg_type == "4":
            self._sequence_reset(fields, number)
        else:
            outcome = self._numbering.inbound.receive(number, fields.get("43") == "Y")
            if outcome == "too low":
                raise FixProtocolError(f"the gateway sent MsgSeqNum {number} below the expected {self._numbering.inbound.expected} "
                                       "without PossDupFlag")
            if outcome == "gap":
                self._send("2", joined([("7", str(self._numbering.inbound.resend_requested_from)), ("16", "0")]))
            if outcome != "duplicate":
                self._act_on(msg_type, fields)

    def _sequence_reset(self, fields: dict[str, str], number: int) -> None:
        """A SequenceReset: a reset, which sets the expected number whatever it was, or a gap fill, which takes the
        place of the messages from its own number up to NewSeqNo(36) and is checked like any other message."""
        new_number = int(fields.get("36", "0"))
        if fields.get("123") != "Y":
            self._numbering.inbound.fill_to(new_number)
        elif number > self._numbering.inbound.expected:
            if self._numbering.inbound.receive(number, False) == "gap":
                self._send("2", joined([("7", str(self._numbering.inbound.resend_requested_from)), ("16", "0")]))
        elif number == self._numbering.inbound.expected:
            self._numbering.inbound.fill_to(new_number)

    def _act_on(self, msg_type: str, fields: dict[str, str]) -> None:
        """Acts on a session message; an application message needs nothing beyond being recorded."""
        if msg_type == "A":
            self._status.logged_on.set()
        elif msg_type == "1":
            self._send("0", joined([("112", fields.get("112", ""))]))
        elif msg_type == "2":
            # A member's orders are not sent twice: the range asked for is filled to the next number.
            self._send("4", joined([("123", "Y"), ("36", str(self._numbering.next_outbound))]), number=int(fields.get("7", "1")), poss_dup=True)
        elif msg_type == "5":
            if not self._status.logout_sent:
                self._status.logout_sent = True
                self._send("5", "")
            if not self._status.logged_on.is_set():
                self._status.failure = f"the gateway logged the session out: {fields.get('58', 'no reason given')}"
            self._status.ended.set()

    def _keep_alive(self) -> None:
        """Sends a heartbeat after a heartbeat interval with nothing sent, and a test request after one with nothing
        received; ends the session when a test request goes unanswered for another interval."""
        if not self._status.logged_on.is_set() or self._status.logout_sent:
            return
        now, interval, status = time.monotonic(), self._settings.heartbeat_seconds, self._status
        if status.test_request_sent is not None and now - status.test_request_sent >= interval:
            raise FixProtocolError("the gateway did not answer a TestRequest within a heartbeat interval")
        if now - status.last_sent >= interval:
            self._send("0", "")
        if status.test_request_sent is None and now - status.last_received >= interval:
            status.test_request_sent = now
            self._send("1", joined([("112", f"TEST{int(now)}")]))


def create_argument_parser() -> argparse.ArgumentParser:
    """The command line: see the module's description."""
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--host", default="127.0.0.1", help="the gateway's host (default 127.0.0.1)")
    parser.add_argument("--port", type=int, required=True, help="the gateway's port for members")
    parser.add_argument("--sender-comp-id", default="CLIENT", help="the session's SenderCompID (default CLIENT)")
    parser.add_argument("--target-comp-id", default="GATEWAY", help="the gateway's CompID (default GATEWAY)")
    parser.add_argument("--password", default="", help="the password sent in Password(554); none is sent when it is empty, the default")
    parser.add_argument("--heartbeat-seconds", type=int, default=10, help="HeartBtInt(108) (default 10)")
    parser.add_argument("--keep-sequence-numbers", action="store_true",
                        help="do not send ResetSeqNumFlag=Y on the Logon, and carry on from --sequence-store's numbers")
    parser.add_argument("--sequence-store", type=Path, help="a file keeping the session's next outbound and expected inbound numbers")
    parser.add_argument("--next-expected-inbound", type=int,
                        help="start expecting this number from the gateway, whatever the store says; below the gateway's next number it "
                             "makes a gap the session asks to have filled")
    parser.add_argument("--first-order-number", type=int, default=1,
                        help="the number in the first order's ClOrdID: ord1 by default. A session that comes back under the same "
                             "comp id needs ClOrdIDs its earlier session did not use, because the venue refuses one used already today")
    parser.add_argument("--received", type=Path, required=True, help="the file each received message is written to, one JSON line each")
    parser.add_argument("--logon-timeout-seconds", type=float, default=10.0, help="how long to wait for the gateway's Logon (default 10)")
    return parser


def starting_numbers(arguments: argparse.Namespace, store: SequenceStore) -> tuple[int, int]:
    """The first outbound number and the first expected inbound number: 1 and 1 when the numbering is reset, otherwise
    those the store kept, or 1 and 1 when it kept none; --next-expected-inbound replaces the inbound one either way."""
    outbound, inbound = 1, 1
    if arguments.keep_sequence_numbers:
        outbound, inbound = store.load() or (1, 1)
    if arguments.next_expected_inbound is not None:
        inbound = arguments.next_expected_inbound
    return outbound, inbound


def follow_commands(session: MemberSession, commands: IO[str]) -> int:
    """Carries out each command from @p commands until a logout, or until the session ends, and returns the exit status.

    The commands are read on a thread of their own, so that a session that fails while the harness has nothing to say
    to it still ends the process, and the harness sees it exit."""
    outcome: list[int] = []
    reader = threading.Thread(target=lambda: outcome.append(_carry_out_commands(session, commands)), name="fix-session-commands",
                              daemon=True)
    reader.start()
    while reader.is_alive() and not session.status.ended.is_set():
        session.status.ended.wait(0.2)
    reader.join(0.0 if session.status.ended.is_set() and not session.status.logout_sent else 15.0)
    if outcome:
        return outcome[0]
    return EXIT_SESSION_FAILED if session.status.failure else EXIT_LOGGED_OUT


def _carry_out_commands(session: MemberSession, commands: IO[str]) -> int:
    """Carries out each command from @p commands until a logout or the end of the input; returns the exit status."""
    for line in commands:
        words = line.split()
        if session.status.ended.is_set():
            break
        if len(words) == 2 and words[0] == "orders" and words[1].isdigit():
            try:
                session.send_orders(int(words[1]))
            except OSError as error:
                session.status.failure = session.status.failure or f"sending orders failed: {error}"
                return EXIT_SESSION_FAILED
            print(f"sent {words[1]} order(s); the next ClOrdID is ord{session.orders.next_order_number}", flush=True)
        elif len(words) == 3 and words[0] == "resend" and words[1].isdigit() and words[2].isdigit():
            session.ask_for_resend(int(words[1]), int(words[2]))
            print(f"asked for {words[1]} to {words[2]} again", flush=True)
        elif words == ["logout"]:
            logged_out = session.log_out(10.0)
            print("logged out" if logged_out else "no Logout from the gateway within 10s", flush=True)
            return EXIT_LOGGED_OUT if logged_out else EXIT_SESSION_FAILED
        elif words:
            print(f"unknown command: {line.strip()!r}", flush=True)
    session.status.ended.wait()
    return EXIT_SESSION_FAILED if session.status.failure else EXIT_LOGGED_OUT


def main() -> int:
    """Logs on, follows the commands on standard input, and returns the exit status."""
    arguments = create_argument_parser().parse_args()
    settings = SessionSettings((arguments.host, arguments.port), arguments.sender_comp_id, arguments.target_comp_id, arguments.password,
                               arguments.heartbeat_seconds, not arguments.keep_sequence_numbers, arguments.logon_timeout_seconds)
    store = SequenceStore(arguments.sequence_store)
    outbound, inbound = starting_numbers(arguments, store)
    with arguments.received.open("w", encoding="ascii") as received:
        session = MemberSession(settings, Numbering(outbound, InboundSequence(inbound), store), received)
        session.orders.next_order_number = arguments.first_order_number
        try:
            session.connect_and_log_on()
        except (OSError, FixFileClientError) as error:
            print(f"session not established: {error}", flush=True)
            session.close()
            return EXIT_NOT_ESTABLISHED
        print(f"logged on as {settings.sender_comp_id}, sending from MsgSeqNum {outbound}, expecting {inbound}", flush=True)
        status = follow_commands(session, sys.stdin)
        if session.status.failure:
            print(f"session failed: {session.status.failure}", flush=True)
            status = EXIT_SESSION_FAILED
        session.close()
    store.close()
    return status


if __name__ == "__main__":
    sys.exit(main())

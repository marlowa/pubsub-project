# Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
# SPDX-License-Identifier: Apache-2.0
"""Tests of the FIX member session that scripts/ha_test.py drives: its rules for the numbers it expects from the venue,
the file it keeps its numbers in, and whole sessions against a stand-in gateway that opens gaps on purpose."""

from __future__ import annotations

import io
import json
import socket
import threading
import time
from pathlib import Path

import pytest

from fix_file_protocol import FixMessageBuffer, parse_wire_fields
from fix_session_client import (InboundSequence, MemberSession, Numbering, OrderWindow, SequenceStore, SessionSettings,
                                create_argument_parser, follow_commands, starting_numbers)


# ── The numbers expected from the venue ─────────────────────────────────────────────────────────────────────────────

def test_a_message_numbered_as_expected_moves_the_expected_number_on() -> None:
    """A message numbered as expected is taken, and the session then expects the next number."""
    inbound = InboundSequence(5)
    assert inbound.receive(5, False) == "in order"
    assert inbound.expected == 6
    assert inbound.resend_requested_from is None


def test_a_message_above_the_expected_number_opens_a_gap_from_the_expected_number() -> None:
    """A message numbered above the expected number shows a gap, to be asked for from the expected number."""
    inbound = InboundSequence(5)
    assert inbound.receive(9, False) == "gap"
    assert inbound.resend_requested_from == 5
    assert inbound.expected == 5


def test_only_the_first_message_above_a_gap_asks_for_a_resend() -> None:
    """Once a gap has been asked about, later messages above it do not ask again."""
    inbound = InboundSequence(5)
    assert inbound.receive(9, False) == "gap"
    assert inbound.receive(10, False) == "ahead"
    assert inbound.receive(11, False) == "ahead"


def test_filling_a_gap_moves_past_the_messages_held_above_it() -> None:
    """When messages sent again fill a gap, the expected number moves past those received above it."""
    inbound = InboundSequence(5)
    inbound.receive(8, False)
    inbound.receive(9, False)
    for number in (5, 6, 7):
        assert inbound.receive(number, True) == "in order"
    assert inbound.expected == 10
    assert inbound.resend_requested_from is None


def test_a_gap_fill_moves_past_the_messages_held_above_it() -> None:
    """A gap fill moves the expected number past the messages received above the gap too."""
    inbound = InboundSequence(5)
    inbound.receive(8, False)
    inbound.fill_to(8)
    assert inbound.expected == 9
    assert inbound.resend_requested_from is None


def test_a_gap_fill_never_moves_the_expected_number_back() -> None:
    """A gap fill to a number below the expected one leaves the expected number where it is."""
    inbound = InboundSequence(20)
    inbound.fill_to(10)
    assert inbound.expected == 20


def test_a_message_below_the_expected_number_marked_possdup_is_a_duplicate() -> None:
    """A message numbered below the expected number and marked PossDupFlag=Y is a duplicate, and ignored."""
    inbound = InboundSequence(20)
    assert inbound.receive(10, True) == "duplicate"
    assert inbound.expected == 20


def test_a_message_below_the_expected_number_not_marked_possdup_is_too_low() -> None:
    """A message numbered below the expected number without PossDupFlag is a fault."""
    assert InboundSequence(20).receive(10, False) == "too low"


def test_a_resent_message_held_above_the_gap_is_a_duplicate_once_the_gap_is_filled() -> None:
    """A message received above a gap and sent again once the gap is filled is a duplicate."""
    inbound = InboundSequence(5)
    inbound.receive(7, False)
    inbound.receive(5, True)
    inbound.receive(6, True)
    assert inbound.receive(7, True) == "duplicate"
    assert inbound.expected == 8


# ── The file the numbers are kept in ────────────────────────────────────────────────────────────────────────────────

def test_the_store_keeps_both_numbers_for_the_next_session(tmp_path: Path) -> None:
    """The numbers saved are the numbers a new store on the same file loads."""
    store = SequenceStore(tmp_path / "session")
    store.save(1234, 5678)
    store.close()
    again = SequenceStore(tmp_path / "session")
    assert again.load() == (1234, 5678)
    again.close()


def test_a_new_store_holds_no_numbers(tmp_path: Path) -> None:
    """A store on a new file has no numbers to load."""
    store = SequenceStore(tmp_path / "session")
    assert store.load() is None
    store.close()


def test_a_smaller_number_overwrites_a_larger_one_completely(tmp_path: Path) -> None:
    """Numbers with fewer digits replace longer ones without leaving any of their digits behind."""
    store = SequenceStore(tmp_path / "session")
    store.save(123456789, 987654321)
    store.save(2, 3)
    assert store.load() == (2, 3)
    store.close()


def test_with_no_file_named_nothing_is_kept() -> None:
    """A store with no file keeps nothing."""
    store = SequenceStore(None)
    store.save(10, 20)
    assert store.load() is None


def _arguments(*extra: str) -> object:
    """The command line with @p extra added to the two options it requires."""
    return create_argument_parser().parse_args(["--port", "1", "--received", "x", *extra])


def test_a_session_that_resets_starts_at_one_whatever_the_store_holds(tmp_path: Path) -> None:
    """A session that asks for a reset numbers from one in both directions, whatever the store holds."""
    store = SequenceStore(tmp_path / "session")
    store.save(50, 60)
    assert starting_numbers(_arguments(), store) == (1, 1)
    store.close()


def test_a_session_that_keeps_its_numbers_starts_from_the_store(tmp_path: Path) -> None:
    """A session that keeps its numbers starts from those in the store."""
    store = SequenceStore(tmp_path / "session")
    store.save(50, 60)
    assert starting_numbers(_arguments("--keep-sequence-numbers"), store) == (50, 60)
    store.close()


def test_next_expected_inbound_replaces_the_stored_inbound_number(tmp_path: Path) -> None:
    """The number given with --next-expected-inbound replaces the stored inbound number, and not the outbound one."""
    store = SequenceStore(tmp_path / "session")
    store.save(50, 60)
    assert starting_numbers(_arguments("--keep-sequence-numbers", "--next-expected-inbound", "40"), store) == (50, 40)
    store.close()


# ── Whole sessions against a stand-in gateway ──────────────────────────────────────────────────────────────────────

class StandInGateway:
    """Accepts one connection and lets a test send it whatever messages it likes, numbered however it likes, while
    recording what the member sends."""

    def __init__(self) -> None:
        self._listener = socket.create_server(("127.0.0.1", 0))
        self.port = self._listener.getsockname()[1]
        self._connection: socket.socket | None = None
        self.received: list[dict[str, str]] = []
        self._arrived = threading.Condition()
        threading.Thread(target=self._serve, daemon=True).start()

    def _serve(self) -> None:
        self._connection, _ = self._listener.accept()
        buffer = FixMessageBuffer()
        while True:
            try:
                data = self._connection.recv(65536)
            except OSError:
                return
            if not data:
                return
            for message in buffer.append(data):
                fields: dict[str, str] = {}
                for tag, value in parse_wire_fields(message):
                    fields.setdefault(tag, value)
                with self._arrived:
                    self.received.append(fields)
                    self._arrived.notify_all()

    def wait_for(self, msg_type: str, count: int = 1, timeout: float = 5.0) -> list[dict[str, str]]:
        """The member's messages of @p msg_type, once at least @p count have arrived."""
        deadline = time.monotonic() + timeout
        with self._arrived:
            while True:
                found = [fields for fields in self.received if fields.get("35") == msg_type]
                if len(found) >= count or time.monotonic() >= deadline:
                    return found
                self._arrived.wait(0.05)

    def send(self, msg_type: str, number: int, *fields: tuple[str, str], poss_dup: bool = False) -> None:
        """Sends the member a message of @p msg_type numbered @p number."""
        body = f"35={msg_type}\x0149=GATEWAY\x0156=CLIENT\x0134={number}\x01" + ("43=Y\x01" if poss_dup else "")
        body += "52=20261205-12:00:00\x01" + "".join(f"{tag}={value}\x01" for tag, value in fields)
        message = f"8=FIXT.1.1\x019={len(body)}\x01{body}".encode("ascii")
        message += f"10={sum(message) % 256:03d}\x01".encode("ascii")
        assert self._connection is not None
        self._connection.sendall(message)

    def close(self) -> None:
        """Closes the connection and the listener."""
        if self._connection is not None:
            # Shut down first: a close alone, while this object's own thread is blocked reading the connection, leaves
            # the connection open, and the member would not see it end.
            self._connection.shutdown(socket.SHUT_RDWR)
            self._connection.close()
        self._listener.close()


def _settings(gateway: StandInGateway, *, reset: bool = True, heartbeat: int = 30, password: str = "secret") -> SessionSettings:
    """Settings for a member session to @p gateway as CLIENT."""
    return SessionSettings(("127.0.0.1", gateway.port), "CLIENT", "GATEWAY", password, heartbeat, reset, 5.0)


def _session(settings: SessionSettings, received: io.StringIO, *, inbound: int = 1, outbound: int = 1,
             store: SequenceStore | None = None) -> MemberSession:
    """A member session with @p settings, starting from the numbers given and keeping them nowhere unless @p store is given."""
    return MemberSession(settings, Numbering(outbound, InboundSequence(inbound), store or SequenceStore(None)), received)


def _log_on(gateway: StandInGateway, session: MemberSession, logon_number: int) -> None:
    """Logs @p session on to @p gateway, whose Logon is numbered @p logon_number."""
    thread = threading.Thread(target=session.connect_and_log_on)
    thread.start()
    gateway.wait_for("A")
    gateway.send("A", logon_number, ("98", "0"), ("108", "30"))
    thread.join(5.0)
    assert session.status.logged_on.is_set()


def test_the_logon_asks_for_a_reset_and_carries_the_password() -> None:
    """The Logon is numbered one, asks for a reset, and carries the password and DefaultApplVerID 8."""
    gateway = StandInGateway()
    session = _session(_settings(gateway), io.StringIO())
    _log_on(gateway, session, 1)
    logon = gateway.wait_for("A")[0]
    assert (logon["34"], logon["141"], logon["554"], logon["1137"]) == ("1", "Y", "secret", "8")
    session.close()
    gateway.close()


def test_a_session_that_keeps_its_numbers_does_not_ask_for_a_reset() -> None:
    """A session that keeps its numbers sends its Logon at its stored number and does not ask for a reset."""
    gateway = StandInGateway()
    session = _session(_settings(gateway, reset=False), io.StringIO(), outbound=40, inbound=30)
    _log_on(gateway, session, 30)
    logon = gateway.wait_for("A")[0]
    assert logon["34"] == "40"
    assert "141" not in logon
    session.close()
    gateway.close()


def test_orders_are_numbered_ord1_onwards_and_recorded_reports_are_written_as_json() -> None:
    """Orders carry ClOrdIDs ord1, ord2, ..., and each message received is written as a line of JSON."""
    gateway = StandInGateway()
    received = io.StringIO()
    session = _session(_settings(gateway), received)
    _log_on(gateway, session, 1)
    session.send_orders(3)
    orders = gateway.wait_for("D", 3)
    assert [order["11"] for order in orders] == ["ord1", "ord2", "ord3"]
    assert [order["34"] for order in orders] == ["2", "3", "4"]
    gateway.send("8", 2, ("11", "ord1"), ("150", "0"))
    deadline = time.monotonic() + 5.0
    while received.getvalue().count("\n") < 2 and time.monotonic() < deadline:
        time.sleep(0.01)
    lines = [json.loads(line) for line in received.getvalue().splitlines()]
    assert lines[1]["35"] == "8" and lines[1]["11"] == "ord1" and lines[1]["150"] == "0"
    session.close()
    gateway.close()


def test_a_gap_seen_on_the_logon_is_asked_about_from_the_expected_number_and_filled_by_resend_and_gap_fill() -> None:
    """A Logon numbered above the expected number is asked about once, from the expected number; the messages sent again
    and a gap fill close the gap, and a message received above it is not expected again."""
    gateway = StandInGateway()
    session = _session(_settings(gateway, reset=False), io.StringIO(), inbound=10, outbound=50)
    _log_on(gateway, session, 20)
    request = gateway.wait_for("2")
    assert len(request) == 1 and request[0]["7"] == "10" and request[0]["16"] == "0"
    gateway.send("8", 21, ("11", "live"), ("150", "0"))
    for number in range(10, 15):
        gateway.send("8", number, ("11", f"again{number}"), ("150", "0"), poss_dup=True)
    gateway.send("4", 15, ("123", "Y"), ("36", "20"), poss_dup=True)
    deadline = time.monotonic() + 5.0
    while session.expected_inbound != 22 and time.monotonic() < deadline:
        time.sleep(0.01)
    assert session.expected_inbound == 22
    gateway.send("0", 22)
    time.sleep(0.2)
    assert len(gateway.wait_for("2")) == 1, "the gap was asked about more than once"
    assert not session.status.ended.is_set()
    session.close()
    gateway.close()


def test_a_message_numbered_below_the_expected_number_without_possdup_ends_the_session() -> None:
    """A message numbered below the expected number without PossDupFlag ends the session as a failure."""
    gateway = StandInGateway()
    session = _session(_settings(gateway), io.StringIO(), inbound=1)
    _log_on(gateway, session, 1)
    gateway.send("0", 2)
    gateway.send("0", 2)
    assert session.status.ended.wait(5.0)
    assert "below the expected" in (session.status.failure or "")
    session.close()
    gateway.close()


def test_a_resend_request_from_the_venue_is_answered_with_a_gap_fill_to_the_next_number() -> None:
    """The venue's ResendRequest is answered with a gap fill to the member's next number, which it does not move on."""
    gateway = StandInGateway()
    session = _session(_settings(gateway), io.StringIO())
    _log_on(gateway, session, 1)
    session.send_orders(5)
    gateway.wait_for("D", 5)
    gateway.send("2", 2, ("7", "2"), ("16", "0"))
    fill = gateway.wait_for("4")
    assert len(fill) == 1
    assert (fill[0]["34"], fill[0]["123"], fill[0]["36"], fill[0]["43"]) == ("2", "Y", "7", "Y")
    assert "122" in fill[0]
    session.send_orders(1)
    assert gateway.wait_for("D", 6)[-1]["34"] == "7", "the gap fill moved the member's own numbering on"
    session.close()
    gateway.close()


def test_a_test_request_is_answered_with_its_id() -> None:
    """A TestRequest is answered by a Heartbeat carrying its TestReqID."""
    gateway = StandInGateway()
    session = _session(_settings(gateway), io.StringIO())
    _log_on(gateway, session, 1)
    gateway.send("1", 2, ("112", "PING7"))
    heartbeats = gateway.wait_for("0")
    assert heartbeats and heartbeats[0]["112"] == "PING7"
    session.close()
    gateway.close()


def test_a_heartbeat_is_sent_after_an_interval_with_nothing_sent() -> None:
    """A Heartbeat is sent when nothing has been sent for a heartbeat interval."""
    gateway = StandInGateway()
    session = _session(_settings(gateway, heartbeat=1), io.StringIO())
    _log_on(gateway, session, 1)
    assert gateway.wait_for("0", timeout=3.0)
    session.close()
    gateway.close()


def test_a_logout_from_the_venue_is_answered_and_ends_the_session_cleanly() -> None:
    """The venue's Logout is answered with a Logout, and the session ends without a failure."""
    gateway = StandInGateway()
    session = _session(_settings(gateway), io.StringIO())
    _log_on(gateway, session, 1)
    gateway.send("5", 2)
    assert gateway.wait_for("5")
    assert session.status.ended.wait(5.0)
    assert session.status.failure is None
    session.close()
    gateway.close()


def test_the_logout_command_sends_a_logout_and_exits_with_status_zero_when_the_venue_answers() -> None:
    """The logout command sends a Logout, and the exit status is 0 when the venue answers it."""
    gateway = StandInGateway()
    session = _session(_settings(gateway), io.StringIO())
    _log_on(gateway, session, 1)
    answer = threading.Thread(target=lambda: (gateway.wait_for("5"), gateway.send("5", 2)))
    answer.start()
    assert follow_commands(session, io.StringIO("orders 2\nlogout\n")) == 0
    answer.join(5.0)
    assert len(gateway.wait_for("D", 2)) == 2
    session.close()
    gateway.close()


def test_a_session_that_fails_ends_the_command_loop_while_commands_are_still_awaited() -> None:
    """A session that fails while the harness is sending no commands still ends, with status 3, without waiting for one."""
    gateway = StandInGateway()
    session = _session(_settings(gateway), io.StringIO())
    _log_on(gateway, session, 1)
    read_end, write_end = socket.socketpair()
    commands = read_end.makefile("r")
    gateway.close()
    started = time.monotonic()
    assert follow_commands(session, commands) == 3
    assert time.monotonic() - started < 5.0
    session.close()
    write_end.close()
    read_end.close()


@pytest.mark.parametrize("password, carried", [("", False), ("p", True)])
def test_no_password_field_is_sent_when_the_password_is_empty(password: str, carried: bool) -> None:
    """Password(554) is on the Logon when a password is given, and absent when none is."""
    gateway = StandInGateway()
    session = _session(_settings(gateway, password=password), io.StringIO())
    _log_on(gateway, session, 1)
    assert ("554" in gateway.wait_for("A")[0]) is carried
    session.close()
    gateway.close()


def test_the_store_holds_the_next_numbers_after_orders_are_sent_with_nothing_received(tmp_path: Path) -> None:
    """Each message sent moves the stored outbound number on, even when nothing is received."""
    gateway = StandInGateway()
    store = SequenceStore(tmp_path / "session")
    session = _session(_settings(gateway, reset=False), io.StringIO(), store=store)
    _log_on(gateway, session, 1)
    session.send_orders(4)
    gateway.wait_for("D", 4)
    assert SequenceStore(tmp_path / "session").load() == (6, 2)
    session.close()
    store.close()
    gateway.close()


def test_orders_start_from_the_first_order_number_when_one_is_given() -> None:
    """With a first order number of 1001 the ClOrdIDs are ord1001, ord1002, ..."""
    gateway = StandInGateway()
    session = _session(_settings(gateway), io.StringIO())
    session.orders.next_order_number = 1001
    _log_on(gateway, session, 1)
    session.send_orders(2)
    assert [order["11"] for order in gateway.wait_for("D", 2)] == ["ord1001", "ord1002"]
    session.close()
    gateway.close()


def test_the_resend_command_asks_for_a_range_and_the_duplicates_it_brings_change_nothing() -> None:
    """The resend command sends a ResendRequest for the range given; the messages sent again are recorded, and the
    number the session expects next stays where it was."""
    gateway = StandInGateway()
    received = io.StringIO()
    session = _session(_settings(gateway), received)
    _log_on(gateway, session, 1)
    for number in range(2, 6):
        gateway.send("0", number)
    answer = threading.Thread(target=lambda: (gateway.wait_for("2"), gateway.send("8", 3, ("11", "again"), poss_dup=True)))
    answer.start()
    follow_thread = threading.Thread(target=follow_commands, args=(session, io.StringIO("resend 3 4\n")), daemon=True)
    follow_thread.start()
    request = gateway.wait_for("2")
    assert (request[0]["7"], request[0]["16"]) == ("3", "4")
    answer.join(5.0)
    deadline = time.monotonic() + 5.0
    while '"again"' not in received.getvalue() and time.monotonic() < deadline:
        time.sleep(0.01)
    assert '"again"' in received.getvalue()
    assert session.expected_inbound == 6
    assert not session.status.ended.is_set()
    session.close()
    gateway.close()


def test_the_order_window_counts_first_reports_and_refusals_as_answers_and_nothing_sent_again() -> None:
    """New and Rejected reports, Rejects and BusinessMessageRejects answer an order; a Canceled report, a report sent
    again with PossDupFlag=Y, and a heartbeat do not."""
    ended = threading.Event()
    window = OrderWindow(100)
    for _ in range(6):
        window.wait_for_room(ended)
    for fields in ({"35": "8", "150": "4"}, {"35": "8", "150": "0", "43": "Y"}, {"35": "0"}):
        window.answer(fields)
    assert window._unanswered == 6  # pylint: disable=protected-access
    for fields in ({"35": "8", "150": "0"}, {"35": "8", "150": "8"}, {"35": "3"}, {"35": "j"}):
        window.answer(fields)
    assert window._unanswered == 2  # pylint: disable=protected-access


def test_a_session_holds_back_orders_beyond_the_limit_until_they_are_answered() -> None:
    """With a limit of five unanswered orders, a burst of eight sends five, and sends the rest as answers arrive."""
    gateway = StandInGateway()
    settings = _settings(gateway)
    session = MemberSession(settings, Numbering(1, InboundSequence(1), SequenceStore(None)), io.StringIO(), max_unanswered_orders=5)
    _log_on(gateway, session, 1)
    sender = threading.Thread(target=session.send_orders, args=(8,), daemon=True)
    sender.start()
    assert len(gateway.wait_for("D", 5)) == 5
    time.sleep(0.3)
    assert len(gateway.wait_for("D", 6, timeout=0.1)) == 5, "a sixth order was sent while five were unanswered"
    for number, order in enumerate(gateway.wait_for("D", 5)[:3], start=2):
        gateway.send("8", number, ("11", order["11"]), ("150", "0"))
    assert len(gateway.wait_for("D", 8)) == 8
    sender.join(5.0)
    assert not sender.is_alive()
    session.close()
    gateway.close()

# Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
# SPDX-License-Identifier: Apache-2.0
"""The test's end of tell_the_test: it listens for the programs under test, and keeps the events they send.

A test makes a TestEventListener before it starts any program, and tells each program the port. Each program connects,
says who it is (Hello), and sends its events. An event is a class here, with the same number and the same fields, in the
same order, as the program's own:

    @dataclass
    class TookCharge(Event):
        MESSAGE_ID = 1
        server: str
        after_silence_of_ms: int

    listener = TestEventListener([TookCharge])
    ...
    listener.wait_for(message_of(TookCharge, server="B"), timeout=5.0)

The listener reads its sockets only while the test waits for an event or a checkpoint. It has no thread of its own:
whatever arrives meanwhile waits in the operating system's buffers.

Events from one connection keep the order they were sent in; there is no order between connections. A test that checks
that something did NOT happen asks the program for a checkpoint first ("have you told me everything?"). The program
answers once it has dealt with everything before the question, so every event it sent before the answer has arrived when
the answer does.

Anything that would weaken a test fails it instead: a message that does not decode, a message number no event has, a
stream that has lost its place, or a program's connection closing while its process goes on running. All of these are
collected in `failures`, and check() raises on the first.

A connection closes, and nothing is wrong, whenever a program is stopped or killed. So a closed connection fails the test
only if the process that made it is still running a few seconds later (close_grace): then the program lost its connection
while it carried on, and events it reported afterwards were never seen. The few seconds allow for a program that closes
its connections as it shuts down and then takes a moment to exit.

It runs on Linux, with Python 3.12 or later, using only the standard library.
"""

from __future__ import annotations

import selectors
import socket
import struct
import time
import typing
from dataclasses import dataclass, field
from pathlib import Path
from typing import Callable, ClassVar, Dict, Iterable, List, Optional

from pdu_framing import FramingError, PduReader, encode_pdu


class TestEventFailure(AssertionError):
    """Something about the events that would make a test's conclusion untrustworthy."""


_INTEGER = struct.Struct("<q")
_STRING_LENGTH = struct.Struct("<I")


def _pack_field(kind: type, value) -> bytes:
    """The bytes of one field, as FieldWriter in Messages.hpp writes it."""
    if kind is str:
        text = value.encode()
        return _STRING_LENGTH.pack(len(text)) + text
    return bytes([1 if value else 0]) if kind is bool else _INTEGER.pack(value)


def _unpack_field(kind: type, body: bytes, position: int) -> tuple[object, int]:
    """One field at position, and the position after it. Raises ValueError if it is not all there."""
    try:
        if kind is bool:
            return struct.unpack_from("?", body, position)[0], position + 1
        if kind is int:
            return _INTEGER.unpack_from(body, position)[0], position + _INTEGER.size
        end = position + _STRING_LENGTH.size + _STRING_LENGTH.unpack_from(body, position)[0]
    except struct.error as error:
        raise ValueError(f"the message ends inside a field: {error}") from error
    if end > len(body):
        raise ValueError("the message ends inside a string")
    return body[position + _STRING_LENGTH.size:end].decode(), end


class Event:
    """What a program tells the test. Each kind of event is a dataclass based on this one, with a number of its own.

    Its fields may be str, int (64 bits) and bool, and are in the order the program writes them."""

    MESSAGE_ID: ClassVar[int]
    MESSAGE_VERSION: ClassVar[int] = 1

    def __init_subclass__(cls) -> None:
        super().__init_subclass__()
        for name, kind in cls._layout():
            if kind not in (str, int, bool):
                raise TypeError(f"{cls.__name__}.{name} is {kind}; a field of an event is str, int or bool")

    @classmethod
    def _layout(cls) -> List[tuple[str, type]]:
        """The name and the kind of each field, in order."""
        return [(name, kind) for name, kind in typing.get_type_hints(cls).items() if typing.get_origin(kind) is not ClassVar]

    def encode(self) -> bytes:
        """The bytes of the event, as a program sends them."""
        return b"".join(_pack_field(kind, getattr(self, name)) for name, kind in self._layout())

    @classmethod
    def decode(cls, body: bytes) -> tuple[Event, int]:
        """The event in body, and how many bytes of it were read. Raises ValueError if it is not all there."""
        values = []
        position = 0
        for _, kind in cls._layout():
            value, position = _unpack_field(kind, body, position)
            values.append(value)
        return cls(*values), position


# The library's own three messages, whose numbers Messages.hpp has. Everything else that arrives is a program's event.

@dataclass
class Hello(Event):
    """The first message on a connection: which program, which copy of it, and which of its threads is speaking."""

    MESSAGE_ID = 140
    component: str
    instance: int
    thread: str
    process_id: int


@dataclass
class _CheckpointRequest(Event):
    """From the test: have you told me everything?"""

    MESSAGE_ID = 141
    number: int


@dataclass
class _CheckpointReached(Event):
    """The answer, yes, with the number of the question."""

    MESSAGE_ID = 142
    number: int


@dataclass
class ReceivedEvent:
    """One event as it arrived: which connection, which component sent it, and the decoded message."""

    index: int
    arrived: float
    connection: int
    component: str
    instance: int
    thread: str
    message: object


@dataclass
class _Connection:
    number: int
    sock: socket.socket
    reader: object
    component: str = ""
    instance: int = 0
    thread: str = ""
    process_id: int = 0
    open: bool = True
    closed_at: float = 0.0
    how_closed: str = ""
    checkpoints: Dict[int, bool] = field(default_factory=dict)


class TestEventListener:
    """Accepts the programs' connections on the loopback interface and keeps what they send."""

    def __init__(self, event_classes: Iterable[type], close_grace: float = 5.0) -> None:
        """Listens for the events in event_classes: classes based on Event, or any others that have a
        MESSAGE_ID and a decode() like Event's."""
        self._messages_by_id: Dict[int, type] = {}
        for message_class in (Hello, _CheckpointRequest, _CheckpointReached, *event_classes):
            earlier = self._messages_by_id.setdefault(message_class.MESSAGE_ID, message_class)
            if earlier is not message_class:
                raise TestEventFailure(f"message id {message_class.MESSAGE_ID} is that of both {earlier.__name__} and {message_class.__name__}")
        self._selector = selectors.DefaultSelector()
        self._server = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
        self._server.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        self._server.bind(("127.0.0.1", 0))
        self._server.listen(32)
        self._server.setblocking(False)
        self._selector.register(self._server, selectors.EVENT_READ, None)
        self._connections: Dict[int, _Connection] = {}
        self._next_connection = 1
        self._next_checkpoint = 1
        self.events: List[ReceivedEvent] = []
        self.failures: List[str] = []
        # How long a component's process may go on running after its connection closed before the test fails.
        self._close_grace = close_grace
        # Connections that have closed, whose process has not yet been seen to end.
        self._closed_awaiting_exit: List[_Connection] = []

    @property
    def host(self) -> str:
        """The address the listener accepts connections on: the loopback interface."""
        return "127.0.0.1"

    @property
    def port(self) -> int:
        """The port the operating system chose for the listener."""
        return self._server.getsockname()[1]

    def close(self) -> None:
        """Close every connection and stop listening."""
        for connection in self._connections.values():
            if connection.open:
                self._selector.unregister(connection.sock)
                connection.sock.close()
        self._selector.unregister(self._server)
        self._server.close()

    # ------------------------------------------------------------------------------------------------------------
    # Reading
    # ------------------------------------------------------------------------------------------------------------

    def pump(self, timeout: float = 0.0) -> None:
        """Read whatever has arrived, waiting up to timeout seconds for something to.

        A connection accepted on one pass can only be read on the next, so after a pass that accepted one it makes another at once. Then
        a component that connected while the test was not reading has introduced itself, and what it sent since has been read, by the
        time pump returns. Without that, a component started again would look as though it had no connection, and a test that asks
        whether it has done something would not ask it for a checkpoint, and would find nothing.
        """
        ready = self._selector.select(timeout)
        while ready:
            accepted = False
            for key, _ in ready:
                if key.data is None:
                    self._accept()
                    accepted = True
                else:
                    self._read(key.data)
            ready = self._selector.select(0) if accepted else []

    def _accept(self) -> None:
        sock, _ = self._server.accept()
        sock.setblocking(False)
        connection = _Connection(number=self._next_connection, sock=sock, reader=PduReader())
        self._next_connection += 1
        self._connections[connection.number] = connection
        self._selector.register(sock, selectors.EVENT_READ, connection)

    def _read(self, connection: _Connection) -> None:
        try:
            data = connection.sock.recv(65536)
        except ConnectionError as error:
            self._note_closed(connection, f"connection error: {error}")
            return
        if not data:
            self._note_closed(connection, "closed")
            return
        try:
            pdus = connection.reader.feed(data)
        except FramingError as error:
            self.failures.append(f"test events from {self._who(connection)}: {error}")
            return
        for header, body in pdus:
            self._handle(connection, header, body)

    def _handle(self, connection: _Connection, header, body: bytes) -> None:
        message_class = self._messages_by_id.get(header.pdu_id)
        if message_class is None:
            self.failures.append(f"test events from {self._who(connection)}: message id {header.pdu_id} is not a test event")
            return
        try:
            message, end = message_class.decode(body)
        except ValueError as error:
            self.failures.append(f"test events from {self._who(connection)}: {error}")
            return
        if end != len(body):
            self.failures.append(f"test events from {self._who(connection)}: {len(body) - end} byte(s) after a {message_class.__name__}")
            return
        if isinstance(message, Hello):
            connection.component, connection.instance, connection.thread = message.component, message.instance, message.thread
            connection.process_id = message.process_id
            # Kept among the events as well, so that a test can wait for a component to start, and can look only at what
            # the component's present process reported (since_introduction).
        elif isinstance(message, _CheckpointReached):
            connection.checkpoints[message.number] = True
            return
        self.events.append(ReceivedEvent(index=len(self.events), arrived=time.monotonic(), connection=connection.number,
                                         component=connection.component, instance=connection.instance, thread=connection.thread,
                                         message=message))

    def _note_closed(self, connection: _Connection, how: str) -> None:
        connection.open = False
        connection.closed_at = time.monotonic()
        connection.how_closed = how
        self._selector.unregister(connection.sock)
        connection.sock.close()
        # A connection that closed before introducing itself had sent no events, so nothing was lost.
        if connection.process_id != 0:
            self._closed_awaiting_exit.append(connection)
        self._judge_closed_connections()

    def _judge_closed_connections(self) -> None:
        """Fail the test for each closed connection whose process is still running close_grace seconds after the close."""
        still_waiting = []
        for connection in self._closed_awaiting_exit:
            if not process_is_running(connection.process_id):
                continue
            if time.monotonic() - connection.closed_at < self._close_grace:
                still_waiting.append(connection)
                continue
            self.failures.append(f"the test event connection from {self._who(connection)} {connection.how_closed}, "
                                 f"and its process {connection.process_id} was still running {self._close_grace:.0f}s later")
        self._closed_awaiting_exit = still_waiting

    @staticmethod
    def _who(connection: _Connection) -> str:
        return f"{connection.component or 'an unnamed component'} ({connection.thread or 'thread not yet named'})"

    # ------------------------------------------------------------------------------------------------------------
    # What a test uses
    # ------------------------------------------------------------------------------------------------------------

    def check(self) -> None:
        """Raise TestEventFailure if anything has gone wrong on the channel."""
        self.pump()
        self._judge_closed_connections()
        if self.failures:
            raise TestEventFailure(self.failures[0])

    def mark(self) -> int:
        """A position in the events: pass it as since to consider only the events that arrive after now."""
        self.pump()
        return len(self.events)

    def since_introduction(self, component: str) -> int:
        """The position of the newest introduction from component, so that only its present process's events are considered.

        A test that looks for what a component has done since it started, rather than since some step of the test,
        passes this as since. When component has not introduced itself, every event is considered.
        """
        self.pump()
        for event in reversed(self.events):
            if event.component == component and isinstance(event.message, Hello):
                return event.index
        return 0

    def has_open_connection(self, component: str) -> bool:
        """Whether component has a test event connection open now."""
        self.pump()
        return any(c.open and c.component == component for c in self._connections.values())

    def settle(self, component: str, timeout: float = 10.0) -> bool:
        """Make sure every event component has sent so far has been read, before a test checks that something is absent.

        With a connection open, this is a checkpoint. With none, the component's process has gone, and its
        connection was read to the end before the close was seen, so everything it sent has already arrived.
        """
        if self.has_open_connection(component):
            return self.checkpoint(component, timeout)
        return True

    def find(self, predicate: Callable[[ReceivedEvent], bool], since: int = 0) -> Optional[ReceivedEvent]:
        """The first event at or after since for which predicate holds, among those already read; or None."""
        for event in self.events[since:]:
            if predicate(event):
                return event
        return None

    def wait_for(self, predicate: Callable[[ReceivedEvent], bool], timeout: float, since: int = 0) -> Optional[ReceivedEvent]:
        """The first event at or after since for which predicate holds, waiting up to timeout seconds; or None."""
        deadline = time.monotonic() + timeout
        while True:
            self.check()
            found = self.find(predicate, since)
            if found is not None:
                return found
            remaining = deadline - time.monotonic()
            if remaining <= 0:
                return None
            self.pump(min(remaining, 0.05))

    def checkpoint(self, component: str, timeout: float = 10.0) -> bool:
        """Ask every open connection from component for a checkpoint, and wait until each has answered.

        Once this returns True, every event those connections sent before answering, or before closing, has been read.
        """
        targets = [c for c in self._connections.values() if c.open and c.component == component]
        if not targets:
            self.pump(0.05)
            targets = [c for c in self._connections.values() if c.open and c.component == component]
        if not targets:
            self.failures.append(f"checkpoint: no open test event connection from {component}")
            return False
        number = self._next_checkpoint
        self._next_checkpoint += 1
        frame = encode_pdu(_CheckpointRequest.MESSAGE_ID, _CheckpointRequest.MESSAGE_VERSION, _CheckpointRequest(number=number).encode())
        for connection in targets:
            connection.sock.setblocking(True)
            connection.sock.sendall(frame)
            connection.sock.setblocking(False)
        deadline = time.monotonic() + timeout
        # A connection that closes while waiting has been read to the end before its close was seen, so everything the
        # component sent on it has arrived: it counts as answered, as settle() counts a connection already closed.
        while not all(c.checkpoints.get(number) or not c.open for c in targets):
            self.check()
            if time.monotonic() >= deadline:
                self.failures.append(f"checkpoint: {component} did not answer within {timeout:.0f}s")
                return False
            self.pump(0.05)
        return True


def process_is_running(process_id: int) -> bool:
    """Whether process_id names a process that has not ended.

    A process that has ended but has not yet been waited for by its parent (a zombie) has ended: it runs no code and
    holds no sockets. The state is the third field of /proc/<pid>/stat, after the command name in parentheses, which
    may itself contain spaces and parentheses, hence the search from the right.
    """
    try:
        stat = Path(f"/proc/{process_id}/stat").read_text(encoding="utf-8", errors="replace")
    except OSError:
        return False
    state = stat[stat.rfind(")") + 1:].split()[0]
    return state not in ("Z", "X")


def introduced(component: Optional[str] = None) -> Callable[[ReceivedEvent], bool]:
    """A predicate: a thread of component (any component, if none is named) introduced itself: it has started."""
    def predicate(event: ReceivedEvent) -> bool:
        return isinstance(event.message, Hello) and (component is None or event.component == component)
    return predicate


def message_of(message_class, component: Optional[str] = None, **expected) -> Callable[[ReceivedEvent], bool]:
    """A predicate: a message of message_class, from component if one is named, whose fields have the values expected."""
    def predicate(event: ReceivedEvent) -> bool:
        return (isinstance(event.message, message_class) and (component is None or event.component == component)
                and all(getattr(event.message, name) == value for name, value in expected.items()))
    return predicate

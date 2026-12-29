# Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
# SPDX-License-Identifier: Apache-2.0
"""Tests of the listener with a program played by the test itself, and of the C++ connection with the example server."""

import os
import socket
import struct
import subprocess
import threading
import unittest
from dataclasses import dataclass

from pdu_framing import PduReader, encode_pdu
from test_two_servers import TookCharge
from tell_the_test import Event, Hello, TestEventFailure, TestEventListener, introduced, message_of


@dataclass
class Measured(Event):
    """An event with a field of each kind."""

    MESSAGE_ID = 7
    what: str
    amount: int
    accepted: bool


class Listening(unittest.TestCase):
    """The listener, with the test's own process playing the program."""

    def setUp(self) -> None:
        self.listener = TestEventListener([Measured], close_grace=0.1)
        self.addCleanup(self.listener.close)

    def program(self) -> socket.socket:
        """A connection that has said it is from "program", running as this process."""
        connection = socket.create_connection((self.listener.host, self.listener.port))
        self.addCleanup(connection.close)
        connection.sendall(encode_pdu(140, 1, Hello("program", 1, "main", os.getpid()).encode()))
        return connection

    def test_an_event_arrives_whole_with_its_sender(self) -> None:
        """An event sent a byte at a time is put together again, with the name its sender gave."""
        connection = self.program()
        sent = Measured("size é", -3, True)
        for byte in encode_pdu(7, 1, sent.encode()):
            connection.sendall(bytes([byte]))
        found = self.listener.wait_for(message_of(Measured, "program", amount=-3), timeout=5.0)
        self.assertIsNotNone(found)
        self.assertEqual(found.message, sent)

    def test_the_bytes_of_an_event(self) -> None:
        """The layout the C++ side writes: a string's length in four bytes, integers little-endian, a truth value in one."""
        self.assertEqual(Measured("ab", 1, True).encode(), b"\x02\0\0\0ab" + struct.pack("<q", 1) + b"\x01")

    def test_what_cannot_be_trusted_fails_the_test(self) -> None:
        """An unknown number, a message cut short, bytes left over and a lost place in the stream are each a failure."""
        whole = Measured("ab", 1, True).encode()
        lost_place = bytearray(encode_pdu(7, 1, whole))
        lost_place[16] = 0
        for bad, expected in ((encode_pdu(99, 1, b""), "99"), (encode_pdu(7, 1, whole[:3]), "ends inside"), (encode_pdu(7, 1, whole[:5]), "ends inside"),
                              (encode_pdu(7, 1, whole + b"x"), "after a Measured"), (bytes(lost_place), "canary")):
            with self.subTest(expected=expected):
                listener = TestEventListener([Measured])
                self.addCleanup(listener.close)
                with socket.create_connection((listener.host, listener.port)) as connection:
                    connection.sendall(bad)
                    with self.assertRaisesRegex(TestEventFailure, expected):
                        listener.wait_for(message_of(Measured), timeout=5.0)

    def test_two_events_with_one_number_are_refused(self) -> None:
        """Otherwise a message could be read as the wrong event. The library's own numbers are refused too."""
        @dataclass
        class Another(Event):
            """Another event with Measured's number."""

            MESSAGE_ID = 7
            number: int

        @dataclass
        class LikeTheLibrarys(Event):
            """An event with the number of the library's question."""

            MESSAGE_ID = 141
            number: int

        for clashing in ([Measured, Another], [LikeTheLibrarys]):
            with self.assertRaisesRegex(TestEventFailure, "is that of both"):
                TestEventListener(clashing)

    def test_a_field_of_another_kind_is_refused(self) -> None:
        """A field the C++ side cannot write is refused when the class is made, not when the event arrives."""
        with self.assertRaisesRegex(TypeError, "str, int or bool"):
            type("WithAList", (Event,), {"MESSAGE_ID": 8, "__annotations__": {"names": list}})

    def test_a_program_that_does_not_answer_fails_the_test(self) -> None:
        """An unanswered question must not pass as an answer."""
        self.program()
        self.assertIsNotNone(self.listener.wait_for(introduced("program"), timeout=5.0))
        self.assertFalse(self.listener.checkpoint("program", timeout=0.2))
        with self.assertRaisesRegex(TestEventFailure, "did not answer"):
            self.listener.check()

    def test_an_event_sent_before_the_answer_is_there_when_the_answer_is(self) -> None:
        """What makes it possible to say that something did not happen."""
        connection = self.program()
        self.assertIsNotNone(self.listener.wait_for(introduced("program"), timeout=5.0))

        def send_an_event_and_then_answer() -> None:
            reader = PduReader()
            questions: list = []
            while not questions:
                questions = reader.feed(connection.recv(4096))
            connection.sendall(encode_pdu(7, 1, Measured("late", 1, False).encode()) + encode_pdu(142, 1, questions[0][1]))

        answering = threading.Thread(target=send_an_event_and_then_answer)
        answering.start()
        self.assertTrue(self.listener.settle("program", timeout=5.0))
        answering.join()
        self.assertIsNotNone(self.listener.find(message_of(Measured, what="late")))

    def test_a_connection_lost_by_a_running_program_fails_the_test(self) -> None:
        """Events the program reports afterwards would never be seen."""
        connection = self.program()
        self.assertIsNotNone(self.listener.wait_for(introduced("program"), timeout=5.0))
        connection.close()
        with self.assertRaisesRegex(TestEventFailure, "still running"):
            self.listener.wait_for(message_of(Measured), timeout=5.0)


class TheProgramsEnd(unittest.TestCase):
    """SocketEventChannel, in the example server."""

    def setUp(self) -> None:
        self.server: subprocess.Popen | None = None
        self.addCleanup(self.stop_the_server)

    def start_the_server(self, test_port: int) -> subprocess.Popen:
        """The example server, in charge, connected to test_port."""
        with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as free:
            free.bind(("127.0.0.1", 0))
            own_port = free.getsockname()[1]
        # Not in a with block: the server runs until the test stops it.
        self.server = subprocess.Popen(
            [os.environ["EXAMPLE_SERVER"], "A", str(own_port), str(own_port), str(test_port), "--starts-in-charge"],
            stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
        return self.server

    def stop_the_server(self) -> None:
        """Leaves nothing running when a test ends."""
        if self.server is not None:
            self.server.kill()
            self.server.communicate()

    def test_many_questions_are_answered(self) -> None:
        """Each question is answered, with its own number, and nothing goes wrong on the connection."""
        listener = TestEventListener([TookCharge])
        self.addCleanup(listener.close)
        server = self.start_the_server(listener.port)
        self.assertIsNotNone(listener.wait_for(message_of(TookCharge, "A", server="A"), timeout=10.0))
        self.assertEqual(listener.find(introduced("A")).message, Hello("A", 1, "main", server.pid))
        for _ in range(50):
            self.assertTrue(listener.checkpoint("A"))
        listener.check()

    def test_a_program_goes_on_without_a_test(self) -> None:
        """With no test to tell, or one that goes away, the program runs as usual."""
        server = self.start_the_server(0)
        self.assertIn("in charge", server.stdout.readline())
        self.stop_the_server()
        listener = TestEventListener([TookCharge])
        server = self.start_the_server(listener.port)
        self.assertIsNotNone(listener.wait_for(message_of(TookCharge), timeout=10.0))
        listener.close()
        with self.assertRaises(subprocess.TimeoutExpired):
            server.wait(timeout=0.5)

    def test_a_program_closes_a_connection_that_has_lost_its_place(self) -> None:
        """Bytes that are not a question close the connection, and the program carries on."""
        with socket.create_server(("127.0.0.1", 0)) as test:
            server = self.start_the_server(test.getsockname()[1])
            connection, _ = test.accept()
            with connection:
                connection.settimeout(10.0)
                connection.sendall(bytes(24))
                try:
                    while connection.recv(4096):
                        pass
                except ConnectionResetError:
                    pass
        self.assertIsNone(server.poll())

    def test_a_program_that_cannot_reach_the_test_says_so(self) -> None:
        """A wrong port stops the example server, rather than leaving a test waiting for events that never come."""
        with socket.create_server(("127.0.0.1", 0)) as closed_soon:
            port = closed_soon.getsockname()[1]
        server = self.start_the_server(port)
        self.assertEqual(server.wait(timeout=10.0), 1)
        self.assertIn("cannot connect to the test", server.stderr.read())


if __name__ == "__main__":
    unittest.main()

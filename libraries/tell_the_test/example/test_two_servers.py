# Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
# SPDX-License-Identifier: Apache-2.0
"""An example: testing two servers, of which only one may be in charge, without reading what they print.

No test here sleeps. Each waits for something to happen, and then asks every server whether it has told the test
everything before checking that nothing else did.

ctest runs it. To run it by itself, set EXAMPLE_SERVER to the built tell_the_test_example_server and PYTHONPATH to the
library's python directory.
"""

import os
import socket
import subprocess
import unittest
from dataclasses import dataclass

from tell_the_test import Event, TestEventListener, introduced, message_of


@dataclass
class TookCharge(Event):
    """A server took charge. ExampleServer.cpp has the same event, with the same number and the same fields."""

    MESSAGE_ID = 1
    server: str
    after_silence_of_ms: int


@dataclass
class StandingBy(Event):
    """A server has heard from the one in charge, and so it stands by."""

    MESSAGE_ID = 2
    server: str


def two_free_ports() -> tuple[int, int]:
    """Two ports that nothing is using, for the servers to talk to each other on."""
    with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as first, socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as second:
        first.bind(("127.0.0.1", 0))
        second.bind(("127.0.0.1", 0))
        return first.getsockname()[1], second.getsockname()[1]


class TwoServers(unittest.TestCase):
    """Server A starts in charge and server B stands by."""

    def setUp(self) -> None:
        self.listener = TestEventListener([TookCharge, StandingBy])
        self.addCleanup(self.listener.close)
        port_a, port_b = two_free_ports()
        self.ports = {"A": (port_a, port_b), "B": (port_b, port_a)}
        self.servers: dict[str, subprocess.Popen] = {}
        self.addCleanup(self.kill_every_server)
        self.start("A", "--starts-in-charge")
        self.start("B")
        self.assertIsNotNone(self.listener.wait_for(message_of(TookCharge, server="A"), timeout=10.0))

    def start(self, name: str, *options: str) -> None:
        """Starts a server and waits until it has connected to the test."""
        since = self.listener.mark()
        own, other = self.ports[name]
        # Not in a with block: the server runs until the test kills it.
        self.servers[name] = subprocess.Popen(
            [os.environ["EXAMPLE_SERVER"], name, str(own), str(other), str(self.listener.port), *options], stdout=subprocess.DEVNULL)
        self.assertIsNotNone(self.listener.wait_for(introduced(name), timeout=10.0, since=since), f"server {name} did not connect")

    def kill(self, name: str) -> None:
        """Kills a server at once, as a machine that loses its power would."""
        server = self.servers.pop(name)
        server.kill()
        server.wait()

    def kill_every_server(self) -> None:
        """Leaves nothing running when a test ends, however it ends."""
        for name in list(self.servers):
            self.kill(name)

    def who_took_charge(self, since: int) -> list[str]:
        """Every server that has taken charge after the position since, once every server has told the test everything."""
        for name in self.servers:
            self.assertTrue(self.listener.settle(name))
        self.listener.check()
        return [each.message.server for each in self.listener.events[since:] if isinstance(each.message, TookCharge)]

    def test_the_other_takes_over(self) -> None:
        """When the server in charge dies the other takes charge, and only once."""
        since = self.listener.mark()
        self.kill("A")
        self.assertIsNotNone(self.listener.wait_for(message_of(TookCharge, server="B"), timeout=10.0, since=since))
        self.assertEqual(self.who_took_charge(since), ["B"])

    def test_a_server_that_returns_stands_by(self) -> None:
        """A server that is started again does not take charge, because the other has it.

        The test waits until server A has heard that server B is in charge. Asked before that, server A could truthfully say
        that it had told the test everything, and take charge a moment later.
        """
        self.kill("A")
        self.assertIsNotNone(self.listener.wait_for(message_of(TookCharge, server="B"), timeout=10.0))
        since = self.listener.mark()
        self.start("A")
        self.assertIsNotNone(self.listener.wait_for(message_of(StandingBy, server="A"), timeout=10.0, since=since))
        self.assertEqual(self.who_took_charge(since), [])

    def test_the_test_above_can_fail(self) -> None:
        """The same steps, with a fault put in on purpose: server A takes charge as it returns. The check sees it."""
        self.kill("A")
        self.assertIsNotNone(self.listener.wait_for(message_of(TookCharge, server="B"), timeout=10.0))
        since = self.listener.mark()
        self.start("A", "--starts-in-charge")
        self.assertEqual(self.who_took_charge(since), ["A"])


if __name__ == "__main__":
    unittest.main()

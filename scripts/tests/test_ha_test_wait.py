# Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
# SPDX-License-Identifier: Apache-2.0
"""Tests for waits in ha_test.py."""

from pathlib import Path

import pytest


import ha_test


class ExitedProcess:
    """A stand-in for the test FIX client's process that has already exited, counting how often it is asked."""
    def __init__(self) -> None:
        self.pid = 1
        self.poll_count = 0

    def poll(self) -> int:
        """As Popen.poll for a process that has exited with status 1, counting the call."""
        self.poll_count += 1
        return 1


def _wait_while_reports_arrive(process, count, sent_before, timeout):
    """await_new_orders_while_reports_arrive, given its stall timeout and answering as await_new_orders does."""
    found, elapsed, _first_reported_after = ha_test.await_new_orders_while_reports_arrive(process, count, sent_before, stall_timeout=timeout)
    return found, elapsed


@pytest.mark.parametrize("wait_function", [ha_test.await_new_orders, _wait_while_reports_arrive])
def test_order_wait_stops_when_the_client_exits(monkeypatch, wait_function):
    """A wait for the client's orders to be answered stops as soon as the client has exited, without sleeping again."""
    process = ExitedProcess()
    monkeypatch.setitem(ha_test.CLIENT_REPORTS, process.pid, ha_test.ClientReports(Path("not-created.txt")))

    def unexpected_sleep(_seconds: float) -> None:
        pytest.fail("the wait slept after the client exited")

    monkeypatch.setattr(ha_test.time, "sleep", unexpected_sleep)

    found, _elapsed = wait_function(process, 1, 0, timeout=60.0)

    assert not found
    assert process.poll_count == 1

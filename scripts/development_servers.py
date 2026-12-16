# Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
# SPDX-License-Identifier: Apache-2.0
"""Runs one of the servers a development environment has of its own, such as its Kafka, for as long as a script needs it.
scripts/development_kafka.py and scripts/development_schema_registry.py use it."""

from __future__ import annotations

import contextlib
import os
import signal
import subprocess
from collections.abc import Iterator
from pathlib import Path

_STOP_TIMEOUT = 20.0  # seconds


def process_file(run_dir: Path, component: str) -> Path:
    """The file that holds the number of a component's process, where scripts/devenv.py keeps it too."""
    return run_dir / f"{component}.pid"


def is_running(run_dir: Path, component: str) -> bool:
    """Whether a component is running, started by any script."""
    file = process_file(run_dir, component)
    if not file.is_file():
        return False
    try:
        os.kill(int(file.read_text(encoding="utf-8")), 0)
    except (ValueError, ProcessLookupError, PermissionError):
        return False
    return True


@contextlib.contextmanager
def started(component: str, command: list[str], environment: dict[str, str], run_dir: Path, output_file: Path) -> Iterator[subprocess.Popen]:
    """Starts a server for a with block, and stops it at the end. environment holds the variables it needs besides those of this script."""
    run_dir.mkdir(parents=True, exist_ok=True)
    output_file.parent.mkdir(parents=True, exist_ok=True)
    print(f"  starting {component}")
    with output_file.open("w", encoding="utf-8") as output, \
         subprocess.Popen(command, env={**os.environ, **environment}, stdout=output, stderr=subprocess.STDOUT, start_new_session=True) as server:
        # Written where devenv.py keeps it, so that "devenv.py stop" stops the server if this script is killed.
        process_file(run_dir, component).write_text(f"{server.pid}\n", encoding="utf-8")
        try:
            yield server
        finally:
            server.terminate()
            try:
                server.wait(_STOP_TIMEOUT)
            except subprocess.TimeoutExpired:
                server.send_signal(signal.SIGKILL)
                server.wait()
            process_file(run_dir, component).unlink(missing_ok=True)
            print(f"  stopped {component}")

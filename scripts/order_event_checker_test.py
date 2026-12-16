#!/usr/bin/env python3
# Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
# SPDX-License-Identifier: Apache-2.0
"""
order_event_checker_test.py -- test the order event checker and the order viewer with a real Kafka and schema registry.

It deploys to a directory of its own, which sets up Kafka, the schema registry and the checker's permissions. Then it has Maven run
java/order-event-checker's TopicReaderKafkaTest, which publishes streams of events as the order activity recorder's user, and checks
what the checker says of each: one that is right, and others with an event missing, two exchanged, a repeat altered, and an event that
cannot be decoded.

Then it starts the order viewer, which reads those same events, and asks it for what its web page shows: while Kafka runs, while Kafka is
stopped, and once Kafka is running again. It checks too that the viewer wrote nothing to its console.

It is not part of the build, because it needs a Kafka release and an Apicurio Registry release. It takes free ports, writes only to
tmp/order_event_checker_test under the directory it is run from, which it empties first, and takes about two minutes.

The exit status is 0 only if every test passed.

Usage:
    ./scripts/order_event_checker_test.py --kafka ~/kafka_2.13-4.3.1 --apicurio ~/apicurio-registry-app-3.4.0
"""

from __future__ import annotations

import contextlib
import json
import os
import re
import subprocess
import sys
import time
import urllib.error
import urllib.request
from collections.abc import Callable, Iterator
from pathlib import Path

import development_kafka
import development_schema_registry
import devenv
from deployment_under_test import PROJECT_ROOT, Deployment, new_deployment, read_command_line, require
from kafka_client_test import TestFailure

TESTS = 7
VIEWER = "order_viewer"


def run_java_tests(deployment: Deployment) -> int:
    """Runs the Java tests against the deployment's Kafka, and returns Maven's exit status, or 1 if any test was left out."""
    configuration = deployment.install_dir / "etc" / "order_event_checker" / "config" / "order_event_checker.toml"
    result = subprocess.run(["mvn", "--batch-mode", "test", "-Dtest=TopicReaderKafkaTest"], cwd=PROJECT_ROOT / "java" / "order-event-checker",
                            env={**os.environ, "PUBSUB_CHECKER_TEST_CONFIGURATION": str(configuration),
                                 "PUBSUB_CHECKER_TEST_SCHEMA": str(deployment.install_dir / "schemas" / "declared" / "OrderEvent.avsc")},
                            text=True, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, check=False)
    print(result.stdout)
    if result.returncode == 0 and re.search(rf"Tests run: {TESTS}, Failures: 0, Errors: 0, Skipped: 0", result.stdout) is None:
        print(f"FAILED: not all of the {TESTS} tests were run")
        return 1
    return result.returncode


class Viewer:
    """The order viewer, started as scripts/devenv.py starts it, from the jar Maven built."""

    def __init__(self, deployment: Deployment, directory: Path) -> None:
        env = deployment.env
        component = env["components"][VIEWER]
        jar = deployment.install_dir / component["jar"]
        jar.parent.mkdir(parents=True, exist_ok=True)
        jar.unlink(missing_ok=True)
        built = [path for path in (PROJECT_ROOT / "java" / "order-event-checker" / "target").glob("*.jar") if not path.name.startswith("original-")]
        require(len(built) == 1, f"there is not one jar built, but {built}")
        jar.symlink_to(built[0])
        directory.mkdir()
        (directory / "trading_day").write_text("20261216\n", encoding="utf-8")
        command, _ = devenv.build_command(VIEWER, component, deployment.install_dir, directory, directory)
        self._address = f"http://127.0.0.1:{env[VIEWER]['listen_port']}"
        self._console = directory / "console"
        self.log = devenv.application_log_path(directory, VIEWER, 20261216)
        self._command = command
        self._variables = {**os.environ, **devenv.component_environment(env, VIEWER, component, deployment.install_dir)}

    @contextlib.contextmanager
    def running(self) -> Iterator[None]:
        """Runs the viewer inside the with statement, and stops it at the end."""
        with self._console.open("wb") as console, \
             subprocess.Popen(self._command, stdout=console, stderr=subprocess.STDOUT, stdin=subprocess.DEVNULL, env=self._variables) as process:
            try:
                yield
                require(process.poll() is None, f"the viewer stopped, and its log is in {self.log}")
            finally:
                process.terminate()

    def console_output(self) -> str:
        """What it has written to its console."""
        return self._console.read_text(encoding="utf-8")

    def wait_for(self, wanted: Callable[[dict], bool], what: str) -> dict:
        """Asks what the page shows until wanted is true of it, for half a minute at most."""
        deadline = time.monotonic() + 30
        answer = {}
        while time.monotonic() < deadline:
            try:
                with urllib.request.urlopen(f"{self._address}/api/orders", timeout=5) as response:
                    answer = json.load(response)
                if wanted(answer):
                    return answer
            except urllib.error.URLError:
                pass
            time.sleep(0.2)
        answer.pop("orders", None)
        raise TestFailure(f"{what}, but the page shows {answer}")


def check_viewer(deployment: Deployment, kafka: contextlib.ExitStack, run_dir: Path) -> None:
    """The viewer shows the events the Java tests published, says when Kafka does not answer, and reads on once it does."""
    directory = deployment.install_dir.parent
    viewer = Viewer(deployment, directory / "viewer")
    with viewer.running():
        held = deployment.events_held()
        shown = viewer.wait_for(lambda answer: answer["trading_day"] > 0 and answer["events_still_to_read"] == 0, "every event should have been read")
        require(shown["problem"] == "" and shown["earlier_events_left"] == 0, f"the page says {shown['problem']!r}, and that it left events out")
        require(len(shown["orders"]) > 0 and all(order["fields"]["trading_day"] == str(shown["trading_day"]) for order in shown["orders"]),
                "the page does not show the orders of the latest trading day, and only those")
        require(shown["events_not_decoded"] == 1 and shown["last_not_decoded"], f"the page says {shown['events_not_decoded']} events were not decoded, not 1")
        kafka.close()
        viewer.wait_for(lambda answer: "Kafka does not answer" in answer["problem"] and len(answer["orders"]) == len(shown["orders"]),
                        "the page should say that Kafka does not answer, and go on showing the orders")
        kafka.enter_context(development_kafka.running(deployment.env, deployment.install_dir, run_dir))
        viewer.wait_for(lambda answer: answer["problem"] == "", "the page should no longer say that Kafka does not answer")
        # It has no headers, so it counts as an event that cannot be decoded.
        deployment.publish_as_recorder("not an event\n")
        viewer.wait_for(lambda answer: answer["events_not_decoded"] == 2, "the event published after the interruption should have been read")
    require(viewer.console_output() == "", f"the viewer wrote to its console: {viewer.console_output()[:500]}")
    logged = viewer.log.read_text(encoding="utf-8")
    for expected in ("are shown at", "cannot be decoded", "Kafka does not answer", "events are being read again"):
        require(expected in logged, f"{viewer.log} does not contain {expected!r}")
    configuration = deployment.install_dir / deployment.env["components"][VIEWER]["config"]
    text, replaced = re.subn(r"^events_read_at_start = \d+$", "events_read_at_start = 2", configuration.read_text(encoding="utf-8"), flags=re.M)
    require(replaced == 1, f"{configuration} has no setting events_read_at_start")
    configuration.write_text(text, encoding="utf-8")
    viewer = Viewer(deployment, directory / "viewer_of_the_last_two")
    with viewer.running():
        viewer.wait_for(lambda answer: answer["earlier_events_left"] == held + 1 - 2 and answer["events_still_to_read"] == 0,
                        f"all but the last two of {held + 1} events should have been left unread")


def main() -> int:
    """Reads the command line, deploys and runs the tests."""
    build, _ = read_command_line(__doc__, [])
    deployment = new_deployment("order_event_checker_test", build)
    result = deployment.deploy()
    if result.returncode != 0:
        print(f"the deployment failed: {result.stdout[-3000:]}")
        return 1
    run_dir = deployment.install_dir / "run"
    with contextlib.ExitStack() as kafka:
        kafka.enter_context(development_kafka.running(deployment.env, deployment.install_dir, run_dir))
        with development_schema_registry.running(deployment.env, deployment.install_dir, run_dir):
            status = run_java_tests(deployment)
            if status == 0:
                try:
                    check_viewer(deployment, kafka, run_dir)
                    print("the order viewer showed what it should")
                except TestFailure as failure:
                    print(f"FAILED: {failure}")
                    status = 1
    print("every test passed" if status == 0 else "FAILED")
    return 0 if status == 0 else 1


if __name__ == "__main__":
    sys.exit(main())

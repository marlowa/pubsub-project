# Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
# SPDX-License-Identifier: Apache-2.0
"""The Kafka, the schema registry and the order event checker of those scenarios of scripts/ha_test.py that run the order activity recorder.

Each scenario has a Kafka of its own, empty at the start, in var/ha_test_kafka under the install directory. The deployed configurations of
both recorders and the checker are copied there, so that nothing the deployment made is changed, whether or not the environment runs the
recorder. The servers listen at the development environment's ports."""

from __future__ import annotations

import contextlib
import os
import re
import shutil
import signal
import subprocess
import time
from pathlib import Path

import check_order_events
import development_kafka
import development_schema_registry
import development_servers
import devenv
import kafka_administration
import schema_registry
from kafka_administration import KafkaError

# The two instances of the recorder.
RECORDERS = ("order_activity_recorder_primary", "order_activity_recorder_secondary")
# How long the recorder may be unable to store events before it says so, in place of the deployed 60 seconds, so that a scenario can wait
# for it to.
CANNOT_STORE_ALARM_AFTER = 5
# How long the leading recorder goes on after the end-of-day end, for Kafka to confirm every event of the day, in place of the deployed 60
# seconds, so that a scenario that ends a day with Kafka stopped need not wait a minute for it. The leading matching engine publisher is
# given the same time, by ha_test.py.
RECORDER_END_OF_DAY_WAIT = 10
_NEEDED = (kafka_administration.KAFKA_DIRECTORY_VARIABLE, development_schema_registry.APICURIO_DIRECTORY_VARIABLE)


def missing_variables() -> list[str]:
    """Which of the environment variables that name the Kafka and Apicurio releases are not set."""
    return [variable for variable in _NEEDED if not os.environ.get(variable)]


class RecorderKafka:
    """A running Kafka with its schema registry, set up for the recorder and the checker as a deployment does it."""

    def __init__(self, prefix: Path) -> None:
        """Makes the directory afresh and starts both servers. Raises KafkaError if that fails, having stopped what it started."""
        self.directory = prefix / "var" / "ha_test_kafka"
        self._run_dir = self.directory / "run"
        self._env = devenv.load_env(devenv.DEFAULT_ENV_FILE)
        self._env["oar"]["enabled"] = True
        self._env[check_order_events.SECTION]["jar"] = str(prefix / "lib" / "order-event-checker.jar")
        shutil.rmtree(self.directory, ignore_errors=True)
        shutil.copytree(prefix / "schemas", self.directory / "schemas")
        self.recorder_configs = {name: self._copy_of_recorder_configuration(prefix, name) for name in RECORDERS}
        self._copy_of_configuration(prefix, self._env[check_order_events.SECTION]["config"])
        # The order viewer is not run, but its user is set up with the others, from its configuration.
        self._copy_of_configuration(prefix, self._env["components"]["order_viewer"]["config"])
        self._kafka = contextlib.ExitStack()
        self._registry = contextlib.ExitStack()
        try:
            development_kafka.prepare(self._env, self.directory, False)
            self.start_kafka()
            kafka_administration.set_up_topics(self._env, self.directory)
            development_schema_registry.prepare(self._env, self.directory)
            self._registry.enter_context(development_schema_registry.running(self._env, self.directory, self._run_dir))
            schema_registry.register_schemas(self._env, self.directory)
        except BaseException:
            self.stop()
            raise
        self._administration = kafka_administration.KafkaAdministration(self._env, self.directory)

    def _copy_of_configuration(self, prefix: Path, name: str) -> Path:
        """Copies a deployed configuration, naming this Kafka's certificate authority in it."""
        copy = self.directory / name
        copy.parent.mkdir(parents=True, exist_ok=True)
        copy.write_text((prefix / name).read_text(encoding="utf-8").replace(str(prefix / "etc" / "kafka"), str(self.directory / "etc" / "kafka")),
                        encoding="utf-8")
        return copy

    def _copy_of_recorder_configuration(self, prefix: Path, name: str) -> Path:
        """Copies a recorder's deployed configuration, changed for the scenarios."""
        copy = self._copy_of_configuration(prefix, self._env["components"][name]["config"])
        text = copy.read_text(encoding="utf-8")
        # The machine's layout of processor cores has no entry for the recorder unless the environment runs it.
        for setting, deployed, wanted in (("cpu_pinning_enabled", "true", "false"),
                                          ("cannot_store_alarm_after", '"60s"', f'"{CANNOT_STORE_ALARM_AFTER}s"'),
                                          ("wait", '"60s"', f'"{RECORDER_END_OF_DAY_WAIT}s"')):
            text, replaced = re.subn(rf"^{setting}\s*=\s*{deployed}$", f"{setting} = {wanted}", text, flags=re.M)
            if replaced != 1:
                raise KafkaError(f"{copy} has {replaced} settings {setting} = {deployed}, not one")
        copy.write_text(text, encoding="utf-8")
        return copy

    def recorder_environment(self) -> dict[str, str]:
        """The environment variables either recorder takes its passwords from."""
        return {variable: kafka_administration.required_password(self._env, variable) for variable in self._env["components"][RECORDERS[0]]["passwords"]}

    def port(self) -> int:
        """The port Kafka listens on."""
        return int(self._env["oar"]["kafka"]["bootstrap_servers"][0].rsplit(":", 1)[1])

    def start_kafka(self) -> None:
        """Starts Kafka, and returns once it answers."""
        self._kafka.enter_context(development_kafka.running(self._env, self.directory, self._run_dir))

    def kill_kafka(self) -> int:
        """Kills Kafka with SIGKILL, and returns the number its process had once it is gone."""
        pid = int(development_servers.process_file(self._run_dir, development_kafka.COMPONENT).read_text(encoding="utf-8"))
        os.kill(pid, signal.SIGKILL)
        self._kafka.close()
        if Path(f"/proc/{pid}").exists():
            raise KafkaError(f"Kafka (PID {pid}) is still running after SIGKILL")
        return pid

    def events_held(self) -> int:
        """How many events the recorder's topic holds, repeats included."""
        return self._administration.events_held(kafka_administration.publishers(self._env, self.directory)[0].topics[0])

    def wait_for_events(self, count: int, timeout: float) -> int:
        """Waits until the topic holds at least count events, and returns how many it holds then, or when timeout seconds have passed."""
        deadline = time.monotonic() + timeout
        while (held := self.events_held()) < count and time.monotonic() < deadline:
            time.sleep(0.5)
        return held

    def check_events(self, trading_day: int, exec_ids: set[str]) -> subprocess.CompletedProcess:
        """Runs the order event checker, from where it last stopped, telling it that each of exec_ids must have an event."""
        expected = self.directory / f"expected_{trading_day}.txt"
        expected.write_text("".join(f"{exec_id}\n" for exec_id in sorted(exec_ids)), encoding="utf-8")
        return check_order_events.run_checker(self._env, self.directory, 5, (trading_day, expected))

    def read_events_without_checking(self) -> subprocess.CompletedProcess:
        """Runs the order event checker, from where it last stopped, telling it of no event that must be there, so that it reads every
        event Kafka holds and the next check starts after them. For a day whose record is known to be incomplete."""
        return check_order_events.run_checker(self._env, self.directory, 5)

    def stop(self) -> None:
        """Stops both servers. The registry is first, because it keeps its data in Kafka."""
        self._registry.close()
        self._kafka.close()

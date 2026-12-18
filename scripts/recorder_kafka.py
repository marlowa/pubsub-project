# Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
# SPDX-License-Identifier: Apache-2.0
"""The Kafka, the schema registry and the order event checker of those scenarios of scripts/ha_test.py that run the order activity recorder.

One Kafka is started for a whole run of the suite, in var/ha_test_kafka under the install directory, and is emptied at the start of each
scenario that runs the recorder. The deployed configurations of
both recorders and the checker are copied there, so that nothing the deployment made is changed, whether or not the environment runs the
recorder. The servers listen at the development environment's ports."""

from __future__ import annotations

import contextlib
import io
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


# How often, in milliseconds, the suite's Kafka writes down the first offset of each topic.
_START_OF_EACH_TOPIC_WRITTEN_EVERY_MS = 1000


class RecorderKafka:
    """A running Kafka with its schema registry, set up for the recorder and the checker as a deployment does it. One is started for a
    whole run of ha_test.py, because starting one takes about a minute, and each scenario that runs the recorder calls begin_scenario()
    to have it as if it had just been started."""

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
        # Kafka's process while it runs, and nothing while it does not: a scenario can kill it.
        self._kafka: contextlib.ExitStack | None = None
        self._registry = contextlib.ExitStack()
        try:
            development_kafka.prepare(self._env, self.directory, False)
            self._write_the_start_of_each_topic_down_often()
            self.start_kafka()
            kafka_administration.set_up_topics(self._env, self.directory)
            development_schema_registry.prepare(self._env, self.directory)
            self._registry.enter_context(development_schema_registry.running(self._env, self.directory, self._run_dir))
            schema_registry.register_schemas(self._env, self.directory)
        except BaseException:
            self.stop()
            raise
        self._administration = kafka_administration.KafkaAdministration(self._env, self.directory)

    def _write_the_start_of_each_topic_down_often(self) -> None:
        """Has Kafka write the first offset of each topic to its file every second, not every minute. Emptying a topic moves its first
        offset on, and a Kafka killed before it next writes that file starts again with the old offset, so that the events of an earlier
        scenario come back. Scenarios kill Kafka."""
        settings = self.directory / "etc" / "kafka" / "server.properties"
        with settings.open("a", encoding="utf-8") as file:
            file.write(f"log.flush.start.offset.checkpoint.interval.ms={_START_OF_EACH_TOPIC_WRITTEN_EVERY_MS}\n")

    def _wait_until_the_start_is_written_down(self, topic: str) -> None:
        """Waits until Kafka's file of the first offset of each topic holds the topic's first offset as it is now. Raises KafkaError if
        that takes more than ten times as long as Kafka should take to write the file."""
        first = self._administration.first_offset(topic)
        written_down = self.directory / self._env["kafka_server"]["data_directory"] / "log-start-offset-checkpoint"
        deadline = time.monotonic() + 10 * _START_OF_EACH_TOPIC_WRITTEN_EVERY_MS / 1000
        while True:
            lines = written_down.read_text(encoding="utf-8").splitlines() if written_down.exists() else []
            if any(line.split() == [topic, "0", str(first)] for line in lines):
                return
            if time.monotonic() > deadline:
                raise KafkaError(f"Kafka has not written down that the first event of {topic} is now at offset {first}: {written_down} holds {lines}")
            time.sleep(0.2)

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
        self._kafka = contextlib.ExitStack()
        self._kafka.enter_context(development_kafka.running(self._env, self.directory, self._run_dir))

    def begin_scenario(self) -> None:
        """Makes Kafka as it was when it had just been started: running, which a scenario that killed it may have left it not, with its
        topics empty and no consumer's position remembered. The schemas stay registered, as they would in a deployment."""
        if self._kafka is None:
            self.start_kafka()
        with contextlib.redirect_stdout(io.StringIO()):
            kafka_administration.empty_topics(self._env, self.directory)
        topic = kafka_administration.publishers(self._env, self.directory)[0].topics[0]
        if self._administration.next_offset(topic) > 0:
            self._wait_until_the_start_is_written_down(topic)

    def kill_kafka(self) -> int:
        """Kills Kafka with SIGKILL, and returns the number its process had once it is gone."""
        pid = int(development_servers.process_file(self._run_dir, development_kafka.COMPONENT).read_text(encoding="utf-8"))
        os.kill(pid, signal.SIGKILL)
        if self._kafka is not None:
            self._kafka.close()
            self._kafka = None
        if Path(f"/proc/{pid}").exists():
            raise KafkaError(f"Kafka (PID {pid}) is still running after SIGKILL")
        return pid

    def events_held(self, prefix: str = "") -> int:
        """How many events the recorder's topic holds, repeats included; or, given a prefix, the topic a day is published again to that is
        named with it in front."""
        return self._administration.events_held(prefix + kafka_administration.publishers(self._env, self.directory)[0].topics[0])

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

    def check_replayed_events(self, prefix: str, trading_day: int, exec_ids: set[str]) -> subprocess.CompletedProcess:
        """As check_events, for the topic a day was published again to, named with prefix in front: the checker reads it with a configuration
        of its own, under a consumer name of its own, so that where it stopped there is kept apart from the everyday topic's. That consumer is
        not one of the environment's, so emptying the topics does not delete its position; it is deleted here, and the checker reads the
        whole topic each time."""
        expected = self.directory / f"expected_{prefix}{trading_day}.txt"
        expected.write_text("".join(f"{exec_id}\n" for exec_id in sorted(exec_ids)), encoding="utf-8")
        environment, reader = self._replay_checker_environment(prefix)
        self._administration.forget_position(reader)
        return check_order_events.run_checker(environment, self.directory, 5, (trading_day, expected))

    def _replay_checker_environment(self, prefix: str) -> tuple[dict, kafka_administration.Consumer]:
        """The environment with the checker's configuration replaced by a copy that reads the topics named with prefix in front, under a consumer
        name of its own, which the checker's user is given permission to read them as, and that consumer. Made the first time it is asked
        for."""
        settings = self._env[check_order_events.SECTION]
        name = str(Path(settings["config"]).with_name(f"order_event_checker_{prefix.rstrip('.')}.toml"))
        copy = self.directory / name
        if not copy.exists():
            text = (self.directory / settings["config"]).read_text(encoding="utf-8")
            text, prefixed = re.subn(r'^topic_prefix = "([^"]*)"$', lambda match: f'topic_prefix = "{prefix}{match.group(1)}"', text, flags=re.M)
            text, renamed = re.subn(r'^consumer_name = "([^"]*)"$', lambda match: f'consumer_name = "{match.group(1)}_{prefix.rstrip(".")}"', text,
                                    flags=re.M)
            if prefixed != 1 or renamed != 1:
                raise KafkaError(f"{self.directory / settings['config']} has {prefixed} topic_prefix and {renamed} consumer_name settings, not one each")
            copy.write_text(text, encoding="utf-8")
            with contextlib.redirect_stdout(io.StringIO()):
                self._administration.allow_consuming(kafka_administration.consumer_from_configuration(copy))
        return dict(self._env, **{check_order_events.SECTION: dict(settings, config=name)}), kafka_administration.consumer_from_configuration(copy)

    def read_events_without_checking(self) -> subprocess.CompletedProcess:
        """Runs the order event checker, from where it last stopped, telling it of no event that must be there, so that it reads every
        event Kafka holds and the next check starts after them. For a day whose record is known to be incomplete."""
        return check_order_events.run_checker(self._env, self.directory, 5)

    def stop(self) -> None:
        """Stops both servers. The registry is first, because it keeps its data in Kafka."""
        self._registry.close()
        if self._kafka is not None:
            self._kafka.close()
            self._kafka = None

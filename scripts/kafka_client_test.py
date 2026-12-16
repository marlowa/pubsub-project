#!/usr/bin/env python3
# Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
# SPDX-License-Identifier: Apache-2.0
"""
kafka_client_test.py -- find out whether librdkafka can lose the order activity recorder's events.

Why it exists
-------------
The order activity recorder finds where to resume by reading the last event Kafka has stored. That is safe only if
Kafka never holds an event while an earlier one is missing. librdkafka breaks that rule when it is given a limit of time
for storing an event, and it marks the setting that covers other failures, enable.gapless.guarantee, as experimental. So
run this with every new version of librdkafka, before the project takes it. Section 12.2 of
docs/pubsub/oar_external_stream.md gives the reasoning and the results.

What it does
------------
It compiles the program in applications/order_activity_recorder/kafka_client_test, starts Kafka servers of its own, and
disturbs them while that program publishes numbered events and recovers from each failure as the recorder is designed
to. Then it reads the topic as a consumer would, and counts the events that are missing. The tests:

  calm              no disturbance
  frozen            Kafka is frozen repeatedly; the publisher reacts at once, and enforces the limit of time itself
  frozen_late       the same, but the publisher reacts one second late
  requests_time_out Kafka is frozen repeatedly; librdkafka gives up on each request, and sends it again by itself
  library_limit     the same as frozen_late, but librdkafka enforces the limit of time. EVENTS MUST BE LOST
  crashes           Kafka and the publisher are killed at random, and publishers overlap as at a change of leader
  machine_lost      one machine of a three-machine Kafka cluster at a time is killed and restarted
  second_cluster    MirrorMaker copies the topic to a second cluster, and lags. The first cluster is lost, and the publisher moves
  damaged           some batches are damaged on their way, so that Kafka refuses them but accepts others sent with them
  refused           one event is too large for the topic. Nothing may be stored after the batch that holds it
  refused_no_guarantee  the same with enable.gapless.guarantee off. EVENTS MUST BE LOST
  batch_too_large   events gathered into a batch larger than the topic accepts. Publishing must stick until batch.size is reduced
  last_event        finding the last event stored, in topics in various states

Two tests pass only if events are lost. They show that the checks can see a loss. If library_limit stops losing events,
either librdkafka has changed or the disturbance no longer happens, and the passes of the other tests prove nothing
until it is known which.

What it needs
-------------
An unpacked Kafka release and Java 17 or later to run it, a C++17 compiler, and librdkafka and fmt installed
under THIRDPARTY_DIR. The librdkafka tested is the version the build uses, which the environment variable
RDKAFKA_VERSION names: load it with ". tmp/cmake_env.sh". To test another version, give its directory with
--librdkafka. It downloads nothing. It takes free ports, so it does not disturb a Kafka already running. It
writes only to tmp/kafka_client_test under the directory it is run from, which it empties first.

With the usual three runs of each test that depends on chance, it takes about 15 minutes. The exit status is 0 only if
every test passed.

Usage:
    ./scripts/kafka_client_test.py --kafka ~/kafka_2.13-4.3.1
    ./scripts/kafka_client_test.py --kafka ~/kafka_2.13-4.3.1 --runs 1 library_limit frozen_late
"""

from __future__ import annotations

import argparse
import asyncio
import contextlib
import json
import os
import random
import re
import shutil
import signal
import socket
import struct
import subprocess
import sys
import threading
import time
from collections.abc import Callable, Iterator
from dataclasses import dataclass, field
from pathlib import Path

PROJECT_ROOT = Path(__file__).resolve().parent.parent
SOURCE_DIRECTORY = PROJECT_ROOT / "applications" / "order_activity_recorder" / "kafka_client_test"
COMPILER_OPTIONS = ["-std=c++17", "-O2", "-Wall", "-Wextra", "-Werror", "-DFMT_HEADER_ONLY"]
KAFKA_DID_NOT_ANSWER = 3
LIMIT_MS = 2000
SMALL_BATCH_LIMIT = 200_000


class TestFailure(Exception):
    """A test did not come out as it must, or could not be carried out."""


def free_ports(count: int) -> list[int]:
    """Different ports nothing is listening on. They are below the range Linux takes the ports of outgoing connections from, which
    starts at 32768, so that no connection takes one of them before it is used."""
    found: list[int] = []
    for port in random.sample(range(20_000, 32_000), 1000):
        with contextlib.suppress(OSError), socket.create_server(("localhost", port)):
            found.append(port)
        if len(found) == count:
            return found
    raise TestFailure("too few free ports")


def kafka_environment(directory: Path) -> dict[str, str]:
    """The environment to run Kafka and its tools in, so that what they log goes under a directory."""
    return {**os.environ, "LOG_DIR": str(directory / "kafka_logs"), "KAFKA_HEAP_OPTS": "-Xmx512m"}


def run_kafka_tool(kafka: Path, directory: Path, script: str, *arguments: str) -> str:
    """Runs one of Kafka's own command-line tools and returns what it printed."""
    result = subprocess.run([str(kafka / "bin" / script), *arguments], env=kafka_environment(directory), text=True,
                            stdout=subprocess.PIPE, stderr=subprocess.STDOUT, check=False, timeout=120)
    if result.returncode != 0:
        raise TestFailure(f"{script} failed: {result.stdout.strip()[-500:]}")
    return result.stdout


class KafkaMachine:
    """One Kafka server, standing for one machine of a cluster. It can be killed, restarted and frozen."""

    def __init__(self, kafka: Path, directory: Path, properties: dict[str, str]) -> None:
        self._kafka = kafka
        self._directory = directory
        self._process: subprocess.Popen | None = None
        directory.mkdir(parents=True)
        properties["log.dirs"] = str(directory / "data")
        self._properties_file = directory / "server.properties"
        self._properties_file.write_text("".join(f"{name}={value}\n" for name, value in properties.items()), encoding="utf-8")

    def command(self, script: str, *arguments: str) -> str:
        """Runs one of Kafka's own command-line tools and returns what it printed."""
        return run_kafka_tool(self._kafka, self._directory, script, *arguments)

    def format_storage(self, cluster_id: str) -> None:
        """Prepares the server's data directory, which Kafka requires before its first start."""
        self.command("kafka-storage.sh", "format", "-t", cluster_id, "-c", str(self._properties_file))

    def start(self) -> None:
        """Starts the server, adding its output to server.out."""
        with open(self._directory / "server.out", "ab") as output:
            # The start script replaces itself with the Java process, so signals sent to this process reach Kafka itself.
            self._process = subprocess.Popen([str(self._kafka / "bin" / "kafka-server-start.sh"), str(self._properties_file)],
                                             env=kafka_environment(self._directory), stdout=output, stderr=output)

    def kill(self) -> None:
        """Kills the server with no chance to tidy up, and waits until it is gone."""
        if self._process is not None:
            self._process.kill()
            self._process.wait()
            self._process = None

    def ensure_running(self) -> None:
        """Starts the server if it is not running, and lets it continue if it is frozen."""
        if self._process is None or self._process.poll() is not None:
            self.start()
        else:
            self._process.send_signal(signal.SIGCONT)

    def freeze(self, seconds: float) -> None:
        """Stops the server from running at all for a while, as a stalled machine would."""
        assert self._process is not None
        self._process.send_signal(signal.SIGSTOP)
        time.sleep(seconds)
        self._process.send_signal(signal.SIGCONT)


class KafkaCluster:
    """A cluster of one or more Kafka servers on this computer, each both a broker and a controller."""

    def __init__(self, kafka: Path, directory: Path, size: int) -> None:
        ports = free_ports(2 * size + 2)
        clients, controllers = ports[:size], ports[size:2 * size]
        self.proxied_port = ports[-2]
        self.proxy_port = ports[-1]
        self.brokers = ",".join(f"localhost:{port}" for port in clients)
        self.size = size
        self.machines = [KafkaMachine(kafka, directory / f"machine{number}", self._properties(number, clients, controllers))
                         for number in range(1, size + 1)]
        cluster_id = self.machines[0].command("kafka-storage.sh", "random-uuid").strip().splitlines()[-1]
        for machine in self.machines:
            machine.format_storage(cluster_id)
            machine.start()
        self.wait_until_ready()

    def _properties(self, number: int, clients: list[int], controllers: list[int]) -> dict[str, str]:
        listeners = {"PLAINTEXT": clients[number - 1], "CONTROLLER": controllers[number - 1]}
        advertised = {"PLAINTEXT": clients[number - 1]}
        if self.size == 1:
            # A client that connects through the PROXIED listener is told to come back to the proxy's port for everything else.
            listeners["PROXIED"] = self.proxied_port
            advertised["PROXIED"] = self.proxy_port
        return {
            "process.roles": "broker,controller",
            "node.id": str(number),
            "controller.quorum.voters": ",".join(f"{index}@localhost:{port}" for index, port in enumerate(controllers, 1)),
            "listeners": ",".join(f"{name}://localhost:{port}" for name, port in listeners.items()),
            "advertised.listeners": ",".join(f"{name}://localhost:{port}" for name, port in advertised.items()),
            "controller.listener.names": "CONTROLLER",
            "inter.broker.listener.name": "PLAINTEXT",
            "listener.security.protocol.map": ",".join(f"{name}:PLAINTEXT" for name in listeners),
            "offsets.topic.replication.factor": str(self.size),
            "auto.create.topics.enable": "false",
            "broker.session.timeout.ms": "3000",
            "broker.heartbeat.interval.ms": "500",
        }

    def wait_until_ready(self) -> None:
        """Waits until every machine is running and answers as part of the cluster."""
        for machine in self.machines:
            machine.ensure_running()
        deadline = time.monotonic() + 90
        while time.monotonic() < deadline:
            with contextlib.suppress(TestFailure, subprocess.TimeoutExpired):
                answer = self.machines[0].command("kafka-broker-api-versions.sh", "--bootstrap-server", self.brokers)
                if len(re.findall(r"\(id: \d+ ", answer)) == self.size:
                    return
            time.sleep(0.5)
        raise TestFailure("Kafka did not become ready within 90 seconds; see server.out")

    def create_topic(self, name: str) -> None:
        """Creates a topic with one partition, stored on every machine, all but one of which must store an event to confirm it."""
        self.machines[0].command("kafka-topics.sh", "--bootstrap-server", self.brokers, "--create", "--topic", name, "--partitions", "1",
                                 "--replication-factor", str(self.size), "--config", f"min.insync.replicas={max(1, self.size - 1)}")

    def limit_batches(self, topic: str) -> None:
        """Makes a topic refuse any batch of more than SMALL_BATCH_LIMIT bytes."""
        self.machines[0].command("kafka-configs.sh", "--bootstrap-server", self.brokers, "--alter", "--topic", topic, "--add-config",
                                 f"max.message.bytes={SMALL_BATCH_LIMIT}")

    def remove_events_before(self, topic: str, offset: int, directory: Path) -> None:
        """Deletes the events stored before an offset, or every event if it is -1."""
        request = directory / "delete_records.json"
        request.write_text(json.dumps({"partitions": [{"topic": topic, "partition": 0, "offset": offset}], "version": 1}), encoding="utf-8")
        self.machines[0].command("kafka-delete-records.sh", "--bootstrap-server", self.brokers, "--offset-json-file", str(request))

    def stop(self) -> None:
        """Kills every server."""
        for machine in self.machines:
            machine.kill()


class Copying:
    """MirrorMaker, Kafka's own program for copying topics between clusters, copying one topic from one cluster to another."""

    def __init__(self, bench: TestBench, topic: str, source: KafkaCluster, destination: KafkaCluster) -> None:
        directory = bench.directory / f"copying_{topic}"
        directory.mkdir(parents=True)
        internal_topics = ("checkpoints.topic", "heartbeats.topic", "offset-syncs.topic", "offset.storage", "status.storage", "config.storage")
        properties = {
            "clusters": "source, destination",
            "source.bootstrap.servers": source.brokers,
            "destination.bootstrap.servers": destination.brokers,
            "source->destination.enabled": "true",
            "source->destination.topics": topic,
            # Keeps the topic's name. By default MirrorMaker puts the name of the source cluster in front of it.
            "replication.policy.class": "org.apache.kafka.connect.mirror.IdentityReplicationPolicy",
            "replication.factor": "1",
            **{f"{name}.replication.factor": "1" for name in internal_topics},
        }
        properties_file = directory / "mirror_maker.properties"
        properties_file.write_text("".join(f"{name} = {value}\n" for name, value in properties.items()), encoding="utf-8")
        self._command = [str(bench.kafka / "bin" / "connect-mirror-maker.sh"), str(properties_file)]
        self._environment = {**os.environ, "LOG_DIR": str(directory / "logs"), "KAFKA_HEAP_OPTS": "-Xmx512m"}
        self._output = directory / "mirror_maker.out"
        self._process: subprocess.Popen | None = None

    def __enter__(self) -> Copying:
        with open(self._output, "ab") as output:
            self._process = subprocess.Popen(self._command, env=self._environment, stdout=output, stderr=output)
        return self

    def __exit__(self, *_: object) -> None:
        self.stop()

    def pause(self) -> None:
        """Stops the copying for a while without ending it, as a failed link between two sites would."""
        assert self._process is not None
        self._process.send_signal(signal.SIGSTOP)

    def stop(self) -> None:
        """Ends the copying at once. Does nothing if it has ended already."""
        if self._process is not None:
            self._process.kill()
            self._process.wait()
            self._process = None


class DamagingProxy:
    """Passes traffic on to Kafka, damaging chosen produce requests so that Kafka refuses them with a checksum error."""

    PRODUCE_REQUEST = 0

    def __init__(self, cluster: KafkaCluster, requests_to_damage: tuple[int, ...]) -> None:
        self._cluster = cluster
        self._requests_to_damage = requests_to_damage
        self._loop = asyncio.new_event_loop()
        self._ready = threading.Event()
        self._thread = threading.Thread(target=self._run, daemon=True)
        self.damaged = 0

    def __enter__(self) -> DamagingProxy:
        self._thread.start()
        if not self._ready.wait(10):
            raise TestFailure("the proxy did not start")
        return self

    def __exit__(self, *_: object) -> None:
        self._loop.call_soon_threadsafe(self._loop.stop)
        self._thread.join()

    def _run(self) -> None:
        asyncio.set_event_loop(self._loop)
        server = self._loop.run_until_complete(asyncio.start_server(self._serve, "localhost", self._cluster.proxy_port))
        self._ready.set()
        self._loop.run_forever()
        # The next proxy listens on the same port, so this one must have let go of it, and of its connections, by the time it ends.
        server.close()
        connections = asyncio.all_tasks(self._loop)
        for connection in connections:
            connection.cancel()
        self._loop.run_until_complete(asyncio.gather(*connections, return_exceptions=True))
        self._loop.close()

    async def _serve(self, from_client: asyncio.StreamReader, to_client: asyncio.StreamWriter) -> None:
        from_kafka, to_kafka = await asyncio.open_connection("localhost", self._cluster.proxied_port)
        answers = asyncio.ensure_future(self._pass_answers(from_kafka, to_client))
        produce_requests = 0
        with contextlib.suppress(asyncio.IncompleteReadError, ConnectionError):
            while True:
                size = await from_client.readexactly(4)
                request = bytearray(await from_client.readexactly(struct.unpack(">i", size)[0]))
                if struct.unpack(">h", request[:2])[0] == self.PRODUCE_REQUEST:
                    produce_requests += 1
                    if produce_requests in self._requests_to_damage:
                        request[request.rindex(b"xxxxxxxx")] = ord("y")
                        self.damaged += 1
                to_kafka.write(size + request)
                await to_kafka.drain()
        answers.cancel()
        to_kafka.close()
        to_client.close()

    @staticmethod
    async def _pass_answers(from_kafka: asyncio.StreamReader, to_client: asyncio.StreamWriter) -> None:
        with contextlib.suppress(ConnectionError):
            while data := await from_kafka.read(65536):
                to_client.write(data)
                await to_client.drain()
        to_client.close()


class Client:
    """The compiled C++ program, and the settings every use of it in one test has in common."""

    def __init__(self, program: Path, library_directory: Path, output: Path, settings: dict[str, object]) -> None:
        self._program = program
        self._environment = {**os.environ, "LD_LIBRARY_PATH": str(library_directory)}
        self._output = output
        self._settings = settings

    def with_settings(self, **settings: object) -> Client:
        """The same program with some settings added or changed. An underscore in a name stands for a hyphen."""
        renamed = {name.replace("_", "-"): value for name, value in settings.items()}
        return Client(self._program, Path(self._environment["LD_LIBRARY_PATH"]), self._output, {**self._settings, **renamed})

    def start_publishing(self) -> subprocess.Popen:
        """Starts a publisher in the background."""
        with open(self._output, "ab") as output:
            return subprocess.Popen(self._command("publish"), env=self._environment, stdout=output, stderr=output)

    def publish(self, timeout: float = 300) -> None:
        """Publishes every event. Fails the test if that does not finish."""
        if not self.publish_for(timeout):
            raise TestFailure(f"publishing did not finish within {timeout:.0f} seconds; see {self._output}")

    def publish_for(self, seconds: float) -> bool:
        """Publishes for a limited time. Returns True if every event was confirmed in that time."""
        process = self.start_publishing()
        try:
            if process.wait(seconds) != 0:
                raise TestFailure(f"the publisher failed; see {self._output}")
            return True
        except subprocess.TimeoutExpired:
            return False
        finally:
            process.kill()
            process.wait()

    def check(self) -> dict[str, int]:
        """Reads the whole topic, and returns how many events were lost, stored and repeated."""
        result = self._ask("check")
        if result.returncode != 0:
            raise TestFailure(f"the topic could not be read: {result.stderr.strip()}")
        return {name: int(value) for name, value in re.findall(r"(\w+)=(\d+)", result.stdout)}

    def last_event(self) -> int | None:
        """The number of the last event stored, 0 if the topic holds none, or None if Kafka did not answer."""
        result = self._ask("last")
        if result.returncode == KAFKA_DID_NOT_ANSWER:
            return None
        if result.returncode != 0:
            raise TestFailure(f"looking for the last event failed: {result.stderr.strip()}")
        return int(result.stdout.strip().removeprefix("number="))

    def _ask(self, mode: str) -> subprocess.CompletedProcess:
        return subprocess.run(self._command(mode), env=self._environment, text=True, capture_output=True, check=False, timeout=120)

    def _command(self, mode: str) -> list[str]:
        return [str(self._program), mode, *(f"--{name}={value}" for name, value in self._settings.items())]


@dataclass
class TestBench:
    """What every test is given: how to make a cluster and a client, and the source of chance."""

    kafka: Path
    program: Path
    library_directory: Path
    directory: Path
    chance: random.Random
    clusters: dict[str, KafkaCluster] = field(default_factory=dict)
    topics: int = 0

    def cluster(self, size: int = 1, name: str = "cluster") -> KafkaCluster:
        """The cluster of that size and name, started the first time it is asked for and shared by the tests after that."""
        full_name = f"{name}_of_{size}"
        if full_name not in self.clusters:
            self.clusters[full_name] = KafkaCluster(self.kafka, self.directory / full_name, size)
        self.clusters[full_name].wait_until_ready()
        return self.clusters[full_name]

    def client(self, cluster: KafkaCluster, **settings: object) -> Client:
        """A client with a new topic of its own."""
        self.topics += 1
        topic = f"events{self.topics}"
        cluster.create_topic(topic)
        base = Client(self.program, self.library_directory, self.directory / f"{topic}.out", {"brokers": cluster.brokers, "topic": topic})
        return base.with_settings(**{"own_limit_ms": LIMIT_MS, **settings})

    def stop(self) -> None:
        """Kills every Kafka server the tests started."""
        for cluster in self.clusters.values():
            cluster.stop()


@contextlib.contextmanager
def disturbance(disturb: Callable[[threading.Event], None]) -> Iterator[None]:
    """Runs a function in the background for as long as the block runs. It is given an event that is set when it must stop."""
    stopping = threading.Event()
    thread = threading.Thread(target=disturb, args=(stopping,), daemon=True)
    thread.start()
    try:
        yield
    finally:
        stopping.set()
        thread.join()


def require_no_loss(found: dict[str, int], disturbances: str) -> str:
    """Fails the test if any event was lost. Otherwise describes the run."""
    description = f"{found['lost']} events lost, {found['stored']} stored, {found['repeats']} repeats; {disturbances}"
    if found["lost"] != 0:
        raise TestFailure(description)
    return description


def require_loss(found: dict[str, int], disturbances: str) -> str:
    """Fails the test if no event was lost, because this one shows that the checks can see a loss."""
    description = f"{found['lost']} events lost, as they must be here; {disturbances}"
    if found["lost"] == 0:
        raise TestFailure(f"no events were lost, but these settings are known to lose them; {disturbances}")
    return description


def publish_to_freezing_kafka(bench: TestBench, **settings: object) -> tuple[dict[str, int], str]:
    """Publishes while Kafka is frozen again and again, for a little less or a little more than the limit of time."""
    cluster = bench.cluster()
    client = bench.client(cluster, count=60_000, **settings)
    freezes: list[float] = []

    def freeze(stopping: threading.Event) -> None:
        while not stopping.wait(bench.chance.uniform(0.5, 1.5)):
            freezes.append(bench.chance.uniform(1.2, 3.5))
            cluster.machines[0].freeze(freezes[-1])

    with disturbance(freeze):
        client.publish()
    if not freezes:
        raise TestFailure("Kafka was never frozen")
    return client.check(), f"Kafka frozen {len(freezes)} times"


def calm(bench: TestBench) -> str:
    """No disturbance."""
    client = bench.client(bench.cluster(), count=20_000)
    client.publish()
    return require_no_loss(client.check(), "no disturbance")


def frozen(bench: TestBench) -> str:
    """Kafka is frozen repeatedly, and the publisher enforces the limit of time itself."""
    return require_no_loss(*publish_to_freezing_kafka(bench))


def frozen_late(bench: TestBench) -> str:
    """The same, with a publisher that reacts one second late."""
    return require_no_loss(*publish_to_freezing_kafka(bench, reaction_delay_ms=1000))


def requests_time_out(bench: TestBench) -> str:
    """Kafka is frozen for longer than librdkafka waits for an answer, so it closes the connection and sends the events again."""
    found, disturbances = publish_to_freezing_kafka(bench, socket_timeout_ms=1000, own_limit_ms=30_000)
    if found["repeats"] != 0:
        raise TestFailure(f"{found['repeats']} events are stored twice, although librdkafka sent them again by itself and was to prevent that")
    return require_no_loss(found, disturbances)


def library_limit(bench: TestBench) -> str:
    """The same again, with librdkafka enforcing the limit of time, which loses events."""
    return require_loss(*publish_to_freezing_kafka(bench, reaction_delay_ms=1000, library_limit_ms=LIMIT_MS, own_limit_ms=0))


def overlap_publishers(client: Client, leader: subprocess.Popen) -> None:
    """Pauses the leading publisher, lets another take over, and lets the first wake and carry on for a while before it is killed."""
    leader.send_signal(signal.SIGSTOP)
    time.sleep(0.5)
    successor = client.start_publishing()
    time.sleep(1.5)
    leader.send_signal(signal.SIGCONT)
    time.sleep(0.5)
    for publisher in (leader, successor):
        publisher.kill()
        publisher.wait()


def crashes(bench: TestBench) -> str:
    """Kafka and the publisher are killed at random."""
    cluster = bench.cluster()
    client = bench.client(cluster, count=60_000, rate=3000, reaction_delay_ms=300)
    kafka_kills: list[float] = []

    def kill_kafka(stopping: threading.Event) -> None:
        while not stopping.wait(bench.chance.uniform(7, 12)):
            cluster.machines[0].kill()
            kafka_kills.append(time.monotonic())
            time.sleep(bench.chance.uniform(0.2, 3))
            cluster.machines[0].start()

    publisher_kills = overlaps = 0
    with disturbance(kill_kafka):
        while True:
            publisher = client.start_publishing()
            try:
                if publisher.wait(bench.chance.uniform(3, 9)) != 0:
                    raise TestFailure("the publisher failed")
                break
            except subprocess.TimeoutExpired:
                if bench.chance.random() < 0.5:
                    publisher.kill()
                    publisher.wait()
                    publisher_kills += 1
                else:
                    overlap_publishers(client, publisher)
                    overlaps += 1
    cluster.wait_until_ready()
    if not kafka_kills or publisher_kills + overlaps == 0:
        raise TestFailure("chance killed nothing; choose another --seed")
    return require_no_loss(client.check(), f"Kafka killed {len(kafka_kills)} times, the publisher {publisher_kills} times, publishers overlapped "
                                           f"{overlaps} times")


def machine_lost(bench: TestBench) -> str:
    """One machine of three at a time is killed and restarted."""
    cluster = bench.cluster(3)
    client = bench.client(cluster, count=100_000, own_limit_ms=4000, reaction_delay_ms=300)
    kills: list[int] = []

    def kill_machines(stopping: threading.Event) -> None:
        while not stopping.wait(bench.chance.uniform(4, 8)):
            kills.append(bench.chance.randrange(cluster.size))
            cluster.machines[kills[-1]].kill()
            time.sleep(bench.chance.uniform(0.5, 5))
            cluster.machines[kills[-1]].start()

    with disturbance(kill_machines):
        client.publish()
    cluster.wait_until_ready()
    if not kills:
        raise TestFailure("no machine was killed")
    return require_no_loss(client.check(), f"machines killed: {', '.join(str(index + 1) for index in kills)}")


def wait_for_copy(client: Client, number: int) -> None:
    """Waits until a cluster's copy of the topic has reached an event."""
    deadline = time.monotonic() + 90
    while time.monotonic() < deadline:
        if (client.last_event() or 0) >= number:
            return
        time.sleep(0.5)
    raise TestFailure("MirrorMaker copied nothing within 90 seconds; see mirror_maker.out")


def second_cluster(bench: TestBench) -> str:
    """The first cluster is lost while the copy in the second is behind, and the publisher carries on with the second."""
    first, second = bench.cluster(), bench.cluster(name="second_cluster")
    client = bench.client(first, count=150_000, rate=3000, reaction_delay_ms=300)
    copy = client.with_settings(brokers=second.brokers)
    with Copying(bench, f"events{bench.topics}", first, second) as copying:
        publisher = client.start_publishing()
        try:
            wait_for_copy(copy, 1)
            time.sleep(bench.chance.uniform(2, 5))
            copying.pause()
            time.sleep(bench.chance.uniform(0.2, 2))
            first.machines[0].kill()
            copying.stop()
            time.sleep(bench.chance.uniform(0, 2))
        finally:
            publisher.kill()
            publisher.wait()
    copied = copy.last_event()
    copy.publish()
    # The first cluster is started again only to find out how far it had got when it was lost.
    first.wait_until_ready()
    stored = client.last_event()
    if copied is None or stored is None or not 0 < copied < stored:
        raise TestFailure(f"the copy was not behind when the first cluster was lost: it held event {copied} of {stored}")
    return require_no_loss(copy.check(), f"the first cluster held event {stored} when it was lost, and the copy only {copied}")


def damaged(bench: TestBench) -> str:
    """Batches are damaged on their way, including the first a new producer sends."""
    cluster = bench.cluster()
    total = 0
    for in_flight in (5, 1):
        for requests_to_damage in ((1,), (2,), (1, 2), (4,), (3, 5)):
            client = bench.client(cluster, count=5000, rate=20_000, linger_ms=0, batch_num_messages=100, max_in_flight=in_flight, own_limit_ms=10_000,
                                  reaction_delay_ms=500)
            with DamagingProxy(cluster, requests_to_damage) as proxy:
                client.with_settings(brokers=f"localhost:{cluster.proxy_port}").publish(timeout=60)
            if proxy.damaged != len(requests_to_damage):
                raise TestFailure(f"{proxy.damaged} batches were damaged, not {len(requests_to_damage)}")
            total += proxy.damaged
            require_no_loss(client.check(), f"requests {requests_to_damage} damaged, {in_flight} in flight")
    return f"0 events lost; {total} batches damaged in 10 topics"


def publish_refused_event(bench: TestBench, guarantee: str) -> Client:
    """Publishes 3000 events, of which number 1000 is larger than the topic accepts."""
    cluster = bench.cluster()
    # Batches of 100 ordinary events are well within the topic's limit, so only the batch that holds event 1000 is refused.
    client = bench.client(cluster, count=3000, rate=5000, oversized_event=1000, batch_num_messages=100, reaction_delay_ms=1000, own_limit_ms=5000,
                          enable_gapless_guarantee=guarantee)
    cluster.limit_batches(f"events{bench.topics}")
    client.publish_for(12)
    return client


def refused(bench: TestBench) -> str:
    """An event Kafka will never accept stops the publisher, and nothing after it is stored."""
    client = publish_refused_event(bench, "true")
    last, found = client.last_event(), client.check()
    if last is None or not 0 < last < 1000 or found["gaps"] != 0:
        raise TestFailure(f"expected events up to somewhere below 1000 and no others: last event {last}, {found['gaps']} gaps")
    return f"event 1000 was refused, and the last event stored was {last}, with no gap before it"


def refused_no_guarantee(bench: TestBench) -> str:
    """The same without enable.gapless.guarantee, which loses events."""
    client = publish_refused_event(bench, "false")
    if client.check()["gaps"] == 0:
        raise TestFailure("events were stored with no gap, but these settings are known to leave one")
    return require_loss(client.check(), "event 1000 was refused")


def batch_too_large(bench: TestBench) -> str:
    """Ordinary events gathered into a batch larger than the topic accepts are refused for ever, however often they are tried."""
    cluster = bench.cluster()
    client = bench.client(cluster, count=20_000, rate=1_000_000)
    cluster.limit_batches(f"events{bench.topics}")
    if client.publish_for(10):
        raise TestFailure("every event was stored, so batches were kept within the topic's limit and the design no longer needs to ensure it")
    stuck_at = client.last_event()
    client.with_settings(batch_size=SMALL_BATCH_LIMIT // 2).publish(timeout=60)
    return require_no_loss(client.check(), f"stuck at event {stuck_at} with librdkafka's batch size, and finished with one below the topic's limit")


def last_event(bench: TestBench) -> str:
    """Finding the last event stored, in a topic in each state the recorder can meet."""
    cluster = bench.cluster()
    client = bench.client(cluster, rate=100_000, own_limit_ms=20_000)
    topic = f"events{bench.topics}"
    answers: list[tuple[str, int | None, int | None]] = []

    def expect(state: str, expected: int | None) -> None:
        answers.append((state, expected, client.last_event()))

    expect("no event published", 0)
    client.with_settings(count=1).publish()
    expect("one event", 1)
    client.with_settings(count=50_000).publish()
    expect("50000 events", 50_000)
    cluster.machines[0].kill()
    expect("Kafka not running", None)
    cluster.wait_until_ready()
    expect("Kafka killed and restarted", 50_000)
    cluster.remove_events_before(topic, 49_999, bench.directory)
    expect("all but the last event removed", 50_000)
    cluster.remove_events_before(topic, -1, bench.directory)
    expect("every event removed", 0)
    answers.append(("no such topic", None, client.with_settings(topic="no-such-topic").last_event()))
    wrong = [f"{state}: expected {expected}, found {found}" for state, expected, found in answers if found != expected]
    if wrong:
        raise TestFailure("; ".join(wrong))
    return f"the right answer in each of {len(answers)} states"


# Each test, and whether it depends on chance and so is run several times.
TESTS: dict[str, tuple[Callable[[TestBench], str], bool]] = {
    "calm": (calm, False), "frozen": (frozen, True), "frozen_late": (frozen_late, True), "requests_time_out": (requests_time_out, True),
    "library_limit": (library_limit, True), "crashes": (crashes, True),
    "machine_lost": (machine_lost, True), "second_cluster": (second_cluster, True), "damaged": (damaged, False), "refused": (refused, False),
    "refused_no_guarantee": (refused_no_guarantee, False), "batch_too_large": (batch_too_large, False), "last_event": (last_event, False)}


def find_installed(third_party: Path, package: str, wanted: str) -> Path:
    """The directory of the newest installed version of a package that holds the wanted file."""
    found = [path for path in (third_party / "installed" / package).glob("*") if (path / wanted).exists()]
    if not found:
        raise TestFailure(f"no version of {package} under {third_party / 'installed' / package} holds {wanted}")
    return max(found, key=lambda path: [int(number) for number in re.findall(r"\d+", path.name)])


def librdkafka_of_the_build(third_party: Path) -> Path:
    """The directory of the installed librdkafka the build uses, whose version the environment variable RDKAFKA_VERSION names."""
    version = os.environ.get("RDKAFKA_VERSION", "")
    if not version:
        raise TestFailure("the environment variable RDKAFKA_VERSION is not set: load it with \". tmp/cmake_env.sh\", or name a librdkafka "
                          "with --librdkafka")
    installed = third_party / "installed" / "librdkafka" / version
    if not (installed / "lib" / "librdkafka++.so").exists():
        raise TestFailure(f"librdkafka {version} is not in {installed}: build it with scripts/build_librdkafka.sh")
    return installed


def compile_program(librdkafka: Path, fmt: Path, program: Path) -> None:
    """Compiles the C++ program against the librdkafka to be tested."""
    sources = sorted(str(path) for path in SOURCE_DIRECTORY.glob("*.cpp"))
    subprocess.run(["g++", *COMPILER_OPTIONS, "-isystem", str(librdkafka / "include"), "-isystem", str(fmt / "include"), *sources,
                    f"-L{librdkafka / 'lib'}", "-lrdkafka++", "-lrdkafka", "-o", str(program)], check=True)


def run_tests(bench: TestBench, names: list[str], runs: int) -> int:
    """Runs the named tests, says how each came out, and returns the number that failed."""
    failures = 0
    for name in names:
        test, depends_on_chance = TESTS[name]
        for run in range(1, (runs if depends_on_chance else 1) + 1):
            label = f"{name} {run}" if depends_on_chance else name
            try:
                print(f"PASS  {label:22} {test(bench)}", flush=True)
            except (TestFailure, subprocess.TimeoutExpired) as failure:
                failures += 1
                print(f"FAIL  {label:22} {failure}", flush=True)
    return failures


def parse_arguments() -> argparse.Namespace:
    """Reads the command line."""
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--kafka", type=Path, required=True, help="the directory of an unpacked Kafka release")
    parser.add_argument("--librdkafka", type=Path, help="the installed librdkafka to test; by default version RDKAFKA_VERSION under THIRDPARTY_DIR")
    parser.add_argument("--third-party", type=Path, default=os.environ.get("THIRDPARTY_DIR", "/home/marlowa/mystuff/thirdparty"),
                        help="where the third-party libraries are installed; by default THIRDPARTY_DIR (%(default)s)")
    parser.add_argument("--runs", type=int, default=3, help="how many times to run each test that depends on chance (default %(default)s)")
    parser.add_argument("--seed", type=int, help="repeat the random choices of an earlier run")
    parser.add_argument("tests", nargs="*", metavar="test", help=f"the tests to run, by default all of them: {', '.join(TESTS)}")
    arguments = parser.parse_args()
    unknown = [name for name in arguments.tests if name not in TESTS]
    if unknown:
        parser.error(f"there is no test called {', '.join(unknown)}")
    if not (arguments.kafka / "bin" / "kafka-server-start.sh").exists():
        parser.error(f"{arguments.kafka} is not an unpacked Kafka release")
    return arguments


def main() -> int:
    """Compiles the program, runs the tests asked for, and always stops the servers it started."""
    arguments = parse_arguments()
    directory = Path.cwd() / "tmp" / "kafka_client_test"
    shutil.rmtree(directory, ignore_errors=True)
    directory.mkdir(parents=True)
    seed = arguments.seed if arguments.seed is not None else random.randrange(1_000_000)
    try:
        librdkafka = arguments.librdkafka or librdkafka_of_the_build(arguments.third_party)
        compile_program(librdkafka, find_installed(arguments.third_party, "fmt", "include/fmt/format.h"), directory / "kafka_client_test")
    except (TestFailure, subprocess.CalledProcessError) as failure:
        print(f"ERROR: {failure}", file=sys.stderr)
        return 2
    print(f"librdkafka: {librdkafka}\nKafka: {arguments.kafka}\nseed: {seed}", flush=True)
    # Without this, SIGTERM would end the script at once and leave the Kafka servers running.
    signal.signal(signal.SIGTERM, lambda *_: sys.exit(1))
    bench = TestBench(arguments.kafka.resolve(), directory / "kafka_client_test", librdkafka / "lib", directory, random.Random(seed))
    try:
        failures = run_tests(bench, arguments.tests or list(TESTS), arguments.runs)
    finally:
        bench.stop()
    print("every test passed" if failures == 0 else f"{failures} FAILED; the output of Kafka and of the program is in {directory}")
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())

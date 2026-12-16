#!/usr/bin/env python3
# Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
# SPDX-License-Identifier: Apache-2.0
"""
kafka_recorder_test.py -- test the order activity recorder with a real Kafka.

What it does
------------
It starts a Kafka server of its own and runs the program order_activity_recorder_kafka_test, which the build makes. The program's
tests run the recorder's own thread, with a publisher for it to read from, and disturb Kafka while it publishes: they freeze it,
kill it and restart it, make it refuse events, take permissions away and delete events. Then they read the topic as a consumer
would, and check that no event is missing, that the order is right and that every repeat is identical to the first copy.

Every connection the recorder makes is encrypted, and proves who it is with a user name and password, or in one test with a
certificate. Kafka gives the recorder's
user permission to write to its topic and to read it, and nothing else.

With --kerberos it also starts a Kerberos server, and runs the tests of a recorder that logs in to Kafka with Kerberos. One of them
counts the SIGCHLD signals that librdkafka causes by running kinit, and prints the count. That needs a build tree made with the CMake
option ENABLE_KAFKA_KERBEROS (docs/orientation/building.md).

scripts/kafka_client_test.py is different: it tests librdkafka alone, and is run with every new version of it.

What it needs
-------------
An unpacked Kafka release and Java 17 or later to run it, openssl, and a finished build. It is not part of the build, because it
needs a Kafka release. It downloads nothing. It takes free ports, so it does not disturb a Kafka already running. It writes only to
tmp/kafka_recorder_test under the directory it is run from, which it empties first.

The exit status is 0 only if every test passed.

Usage:
    ./scripts/kafka_recorder_test.py --kafka ~/kafka_2.13-4.3.1
    ./scripts/kafka_recorder_test.py --kafka ~/kafka_2.13-4.3.1 --tests '*Frozen*' --repeat 10
    ./scripts/kafka_recorder_test.py --kafka ~/kafka_2.13-4.3.1 --kerberos --build build-kerberos --tests '*Kerberos*'
"""

from __future__ import annotations

import argparse
import contextlib
import json
import os
import re
import shlex
import shutil
import signal
import subprocess
import sys
import time
from pathlib import Path

import kerberos_server
from kafka_client_test import TestFailure, free_ports, kafka_environment, run_kafka_tool

PROJECT_ROOT = Path(__file__).resolve().parent.parent
TEST_PROGRAM = Path("applications") / "order_activity_recorder" / "order_activity_recorder_kafka_test"
RECORDER = "recorder"
RECORDER_PASSWORD = "the recorder's password"
ADMINISTRATOR = "administrator"
ADMINISTRATOR_PASSWORD = "the-administrators-password"
# Smaller than a batch of a hundred events, and larger than one event.
SMALL_BATCH_LIMIT = 2000
# Short, so that a test can outlast a ticket.
TICKET_SECONDS = 20


class SecureKafka:
    """One Kafka server that accepts only encrypted connections from users who give a password. Everything about it is kept in a
    directory, so that each command given to this script can find the server that an earlier one started."""

    def __init__(self, kafka: Path, directory: Path) -> None:
        self._kafka = kafka
        self._directory = directory
        self._properties_file = directory / "server.properties"
        self._administrator_file = directory / "administrator.properties"
        self._process_file = directory / "server.pid"
        self._certificates = directory / "authority.pem"
        self._kerberos_directory = directory / "kerberos"

    @property
    def _address(self) -> str:
        """Where clients connect to that prove who they are with a password."""
        return (self._directory / "address").read_text(encoding="utf-8")

    def settings_for_tests(self) -> dict[str, str]:
        """The environment variables that tell the test program how to connect."""
        return {
            "PUBSUB_KAFKA_TEST_SERVER": self._address,
            "PUBSUB_KAFKA_TEST_USERNAME": RECORDER,
            "PUBSUB_KAFKA_TEST_PASSWORD": RECORDER_PASSWORD,
            "PUBSUB_KAFKA_TEST_CERTIFICATE_SERVER": (self._directory / "certificate_address").read_text(encoding="utf-8"),
            "PUBSUB_KAFKA_TEST_CLIENT_CERTIFICATE": str(self._directory / "recorder.crt"),
            "PUBSUB_KAFKA_TEST_CLIENT_KEY": str(self._directory / "recorder.key"),
            "PUBSUB_KAFKA_TEST_CERTIFICATES": str(self._certificates),
        }

    def settings_for_kerberos_tests(self) -> dict[str, str]:
        """The environment variables that tell the test program how to connect with Kerberos, and where Kerberos's own settings are."""
        return {
            "PUBSUB_KAFKA_TEST_KERBEROS_SERVER": (self._directory / "kerberos_address").read_text(encoding="utf-8"),
            "PUBSUB_KAFKA_TEST_KERBEROS_PRINCIPAL": f"{RECORDER}@{kerberos_server.REALM}",
            "PUBSUB_KAFKA_TEST_KERBEROS_KEYTAB": str(self._directory / "recorder.keytab"),
            "PUBSUB_KAFKA_TEST_KERBEROS_OLD_KEYTAB": str(self._directory / "old_recorder.keytab"),
            "PUBSUB_KAFKA_TEST_KERBEROS_TICKETS": str(self._directory / "tickets"),
            "PUBSUB_KAFKA_TEST_KERBEROS_TICKET_SECONDS": str(TICKET_SECONDS),
            "KRB5_CONFIG": str(self._kerberos_directory / kerberos_server.SETTINGS_FILE),
        }

    def create(self, with_kerberos: bool) -> contextlib.AbstractContextManager[None]:
        """Makes the certificates, the configuration and the users, but starts nothing. Returns what runs the Kerberos server, if one is
        wanted, which has to be running while Kafka does."""
        self._directory.mkdir(parents=True)
        self._make_certificates()
        ports = free_ports(5)
        kerberos = self._make_kerberos(ports[3], ports[4]).running() if with_kerberos else contextlib.nullcontext()
        self._configure(ports[0], ports[1], ports[2], self._kerberos_properties(ports[4]) if with_kerberos else {})
        return kerberos

    def _make_kerberos(self, port: int, kafka_port: int) -> kerberos_server.KerberosServer:
        """Makes a Kerberos server that knows Kafka and the recorder, whose name Kafka takes to be that of the user with permission to write.
        It leaves the recorder two files: one with its key, and one with a key that has been replaced."""
        (self._directory / "kerberos_address").write_text(f"localhost:{kafka_port}", encoding="utf-8")
        (self._directory / "tickets").mkdir()
        kerberos = kerberos_server.KerberosServer(self._kerberos_directory, port, TICKET_SECONDS)
        for name, files in {"kafka/localhost": ["kafka.keytab"], RECORDER: ["old_recorder.keytab", "recorder.keytab"]}.items():
            kerberos.add_principal(name)
            for file in files:
                kerberos.write_key(name, self._directory / file)
        return kerberos

    def _kerberos_properties(self, port: int) -> dict[str, str]:
        """The server's settings for another address, where it accepts only Kerberos."""
        return {
            "listeners": f"KERBEROS://localhost:{port}",
            "advertised.listeners": f"KERBEROS://localhost:{port}",
            "listener.security.protocol.map": "KERBEROS:SASL_SSL",
            "listener.name.kerberos.sasl.enabled.mechanisms": "GSSAPI",
            "listener.name.kerberos.sasl.kerberos.service.name": "kafka",
            "listener.name.kerberos.gssapi.sasl.jaas.config":
                "com.sun.security.auth.module.Krb5LoginModule required useKeyTab=true storeKey=true "
                f'keyTab="{self._directory / "kafka.keytab"}" principal="kafka/localhost@{kerberos_server.REALM}";',
        }

    def _configure(self, clients: int, certificate_clients: int, controller: int, more: dict[str, str]) -> None:
        """Makes the server's configuration and users. A setting in `more` that the server has already is added to it."""
        (self._directory / "address").write_text(f"localhost:{clients}", encoding="utf-8")
        (self._directory / "certificate_address").write_text(f"localhost:{certificate_clients}", encoding="utf-8")
        login = 'org.apache.kafka.common.security.scram.ScramLoginModule required username="{}" password="{}";'
        administrator_login = login.format(ADMINISTRATOR, ADMINISTRATOR_PASSWORD)
        properties = {
            "process.roles": "broker,controller",
            "node.id": "1",
            "controller.quorum.voters": f"1@localhost:{controller}",
            "listeners": f"SASL_SSL://localhost:{clients},SSL://localhost:{certificate_clients},CONTROLLER://localhost:{controller}",
            "advertised.listeners": f"SASL_SSL://localhost:{clients},SSL://localhost:{certificate_clients}",
            "controller.listener.names": "CONTROLLER",
            "inter.broker.listener.name": "SASL_SSL",
            "listener.security.protocol.map": "SASL_SSL:SASL_SSL,SSL:SSL,CONTROLLER:PLAINTEXT",
            "sasl.enabled.mechanisms": "SCRAM-SHA-512",
            "sasl.mechanism.inter.broker.protocol": "SCRAM-SHA-512",
            "listener.name.sasl_ssl.scram-sha-512.sasl.jaas.config": administrator_login,
            "listener.name.ssl.ssl.client.auth": "required",
            # The user is the name in the certificate.
            "ssl.principal.mapping.rules": "RULE:^CN=(.*)$/$1/",
            "ssl.keystore.type": "PEM",
            "ssl.keystore.location": str(self._directory / "server.pem"),
            "ssl.truststore.type": "PEM",
            "ssl.truststore.location": str(self._certificates),
            "authorizer.class.name": "org.apache.kafka.metadata.authorizer.StandardAuthorizer",
            "super.users": f"User:{ADMINISTRATOR};User:ANONYMOUS",
            "log.dirs": str(self._directory / "data"),
            "offsets.topic.replication.factor": "1",
            "auto.create.topics.enable": "false",
        }
        for name, value in more.items():
            properties[name] = f"{properties[name]},{value}" if name in properties else value
        self._write_properties(self._properties_file, properties)
        self._write_properties(self._administrator_file, {
            "security.protocol": "SASL_SSL",
            "sasl.mechanism": "SCRAM-SHA-512",
            "sasl.jaas.config": administrator_login,
            "ssl.truststore.type": "PEM",
            "ssl.truststore.location": str(self._certificates),
        })
        cluster_id = self._tool("kafka-storage.sh", "random-uuid").strip().splitlines()[-1]
        self._tool("kafka-storage.sh", "format", "-t", cluster_id, "-c", str(self._properties_file),
                   "--add-scram", f'SCRAM-SHA-512=[name="{ADMINISTRATOR}",password="{ADMINISTRATOR_PASSWORD}"]',
                   "--add-scram", f'SCRAM-SHA-512=[name="{RECORDER}",password="{RECORDER_PASSWORD}"]')

    def start(self) -> None:
        """Starts the server, or lets it continue if it is frozen, and waits until it answers."""
        process = self._process()
        if process is not None:
            os.kill(process, signal.SIGCONT)
        else:
            with open(self._directory / "server.out", "ab") as output:
                # The start script replaces itself with the Java process, so signals sent to this process reach Kafka itself.
                server = subprocess.Popen([str(self._kafka / "bin" / "kafka-server-start.sh"), str(self._properties_file)],
                                          env=self._server_environment(), stdout=output, stderr=output, start_new_session=True)
            self._process_file.write_text(str(server.pid), encoding="utf-8")
        deadline = time.monotonic() + 90
        while time.monotonic() < deadline:
            with contextlib.suppress(TestFailure, subprocess.TimeoutExpired):
                self._administrator_tool("kafka-broker-api-versions.sh")
                return
            time.sleep(0.5)
        raise TestFailure(f"Kafka did not become ready within 90 seconds; see {self._directory / 'server.out'}")

    def _server_environment(self) -> dict[str, str]:
        """The environment to run the server in, which tells Java where the Kerberos server is, if there is one."""
        settings_file = self._kerberos_directory / kerberos_server.SETTINGS_FILE
        java = {"KAFKA_OPTS": f"-Djava.security.krb5.conf={settings_file}"} if settings_file.is_file() else {}
        return {**kafka_environment(self._directory), **java}

    def kill(self) -> None:
        """Kills the server with no chance to tidy up, and waits until it is gone."""
        process = self._process()
        if process is None:
            return
        os.kill(process, signal.SIGKILL)
        while self._process() is not None:
            time.sleep(0.01)

    def freeze(self) -> None:
        """Stops the server from running at all, as a stalled machine would, until start or thaw."""
        self._signal(signal.SIGSTOP)

    def thaw(self) -> None:
        """Lets a frozen server continue."""
        self._signal(signal.SIGCONT)

    def create_topic(self, name: str, partitions: str = "1") -> None:
        """Creates a topic, which the recorder may write to and read. It should have one partition."""
        self._administrator_tool("kafka-topics.sh", "--create", "--topic", name, "--partitions", partitions, "--replication-factor", "1")
        self._administrator_tool("kafka-acls.sh", "--add", "--allow-principal", f"User:{RECORDER}", "--operation", "Write", "--operation", "Read",
                                 "--topic", name)

    def forbid_writing(self, name: str) -> None:
        """Takes away the recorder's permission to write to a topic."""
        self._administrator_tool("kafka-acls.sh", "--remove", "--force", "--allow-principal", f"User:{RECORDER}", "--operation", "Write", "--topic", name)

    def allow_writing(self, name: str) -> None:
        """Gives the recorder permission to write to a topic."""
        self._administrator_tool("kafka-acls.sh", "--add", "--allow-principal", f"User:{RECORDER}", "--operation", "Write", "--topic", name)

    def limit_batches(self, name: str) -> None:
        """Makes a topic refuse any batch of more than SMALL_BATCH_LIMIT bytes."""
        self._administrator_tool("kafka-configs.sh", "--alter", "--topic", name, "--add-config", f"max.message.bytes={SMALL_BATCH_LIMIT}")

    def remove_batch_limit(self, name: str) -> None:
        """Lets a topic accept batches up to Kafka's default limit again."""
        self._administrator_tool("kafka-configs.sh", "--alter", "--topic", name, "--delete-config", "max.message.bytes")

    def empty_topic(self, name: str) -> None:
        """Deletes every event in a topic."""
        request = self._directory / "delete_records.json"
        request.write_text(json.dumps({"partitions": [{"topic": name, "partition": 0, "offset": -1}], "version": 1}), encoding="utf-8")
        self._administrator_tool("kafka-delete-records.sh", "--offset-json-file", str(request))

    def expect_compression(self, name: str, wanted: str) -> None:
        """Checks how every batch in a topic is compressed, from the files Kafka keeps."""
        segments = ",".join(str(segment) for segment in (self._directory / "data" / f"{name}-0").glob("*.log"))
        found = set(re.findall(r"compresscodec: (\w+)", self._tool("kafka-dump-log.sh", "--files", segments)))
        if {kind.lower() for kind in found} != {wanted}:
            raise TestFailure(f"topic {name} holds batches compressed with {found}, not {wanted}")

    def _signal(self, number: signal.Signals) -> None:
        process = self._process()
        if process is None:
            raise TestFailure("Kafka is not running")
        os.kill(process, number)

    def _process(self) -> int | None:
        """The process of the server, or None if it is not running. One that has been killed, but not yet cleared away by the
        process that started it, is not running."""
        if not self._process_file.exists():
            return None
        process = int(self._process_file.read_text(encoding="utf-8"))
        with contextlib.suppress(FileNotFoundError, ProcessLookupError):
            state = Path(f"/proc/{process}/stat").read_text(encoding="utf-8").rsplit(")", 1)[1].split()[0]
            return None if state == "Z" else process
        return None

    def _make_certificates(self) -> None:
        """Makes a certificate authority, and certificates signed by it for the server's name, localhost, and for the recorder."""
        self._openssl("req", "-x509", "-newkey", "rsa:2048", "-nodes", "-days", "30", "-subj", "/CN=test authority",
                      "-keyout", str(self._directory / "authority.key"), "-out", str(self._certificates))
        server_key = self._directory / "server.key"
        server_certificate = self._directory / "server.crt"
        self._make_certificate("localhost", server_key, server_certificate)
        self._make_certificate(RECORDER, self._directory / "recorder.key", self._directory / "recorder.crt")
        # Kafka reads the server's key and its certificate from one file.
        (self._directory / "server.pem").write_text(server_key.read_text(encoding="utf-8") + server_certificate.read_text(encoding="utf-8"),
                                                    encoding="utf-8")

    def _make_certificate(self, name: str, key: Path, certificate: Path) -> None:
        """Makes a key, and a certificate for it that the certificate authority has signed."""
        request = self._directory / "request.csr"
        extensions = self._directory / "extensions"
        extensions.write_text(f"subjectAltName=DNS:{name}\n", encoding="utf-8")
        self._openssl("req", "-newkey", "rsa:2048", "-nodes", "-subj", f"/CN={name}", "-keyout", str(key), "-out", str(request))
        self._openssl("x509", "-req", "-days", "30", "-in", str(request), "-CA", str(self._certificates), "-CAkey", str(self._directory / "authority.key"),
                      "-CAcreateserial", "-extfile", str(extensions), "-out", str(certificate))

    @staticmethod
    def _openssl(*arguments: str) -> None:
        subprocess.run(["openssl", *arguments], check=True, capture_output=True)

    @staticmethod
    def _write_properties(file: Path, properties: dict[str, str]) -> None:
        file.write_text("".join(f"{name}={value}\n" for name, value in properties.items()), encoding="utf-8")

    def _administrator_tool(self, script: str, *arguments: str) -> str:
        return self._tool(script, "--bootstrap-server", self._address, "--command-config", str(self._administrator_file), *arguments)

    def _tool(self, script: str, *arguments: str) -> str:
        return run_kafka_tool(self._kafka, self._directory, script, *arguments)


def control(server: SecureKafka, command: list[str]) -> None:
    """Does one thing to the server, for a test. The command is the name of one of SecureKafka's functions, with hyphens for
    underscores, and its arguments."""
    commands = {function.__name__.replace("_", "-"): function for function in (
        server.start, server.kill, server.freeze, server.thaw, server.create_topic, server.forbid_writing, server.allow_writing, server.limit_batches,
        server.remove_batch_limit, server.empty_topic, server.expect_compression)}
    commands[command[0]](*command[1:])


def run_tests(kafka: Path, program: Path, arguments: argparse.Namespace) -> int:
    """Starts Kafka, and a Kerberos server if it is wanted, runs the test program and stops them. Returns the program's exit status."""
    directory = Path.cwd() / "tmp" / "kafka_recorder_test"
    if directory.exists():
        shutil.rmtree(directory)
    server = SecureKafka(kafka, directory / "kafka")
    environment = {
        **os.environ,
        "PUBSUB_KAFKA_TEST_CONTROL": shlex.join([sys.executable, str(Path(__file__).resolve()), "--kafka", str(kafka), "--server-directory",
                                                 str(directory / "kafka"), "--control"]),
    }
    with server.create(arguments.kerberos):
        try:
            server.start()
            environment.update(server.settings_for_tests())
            if arguments.kerberos:
                environment.update(server.settings_for_kerberos_tests())
            return subprocess.run([str(program), f"--gtest_filter={arguments.tests}", f"--gtest_repeat={arguments.repeat}",
                                   "--gtest_break_on_failure=0"], env=environment, check=False, cwd=directory).returncode
        finally:
            server.kill()


def main() -> int:
    """Runs the tests, or does one thing to the server they use."""
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--kafka", type=Path, required=True, help="directory of an unpacked Kafka release")
    parser.add_argument("--build", type=Path, default=PROJECT_ROOT / "build", help="the build tree (default: build in the project)")
    parser.add_argument("--tests", default="*", help="which tests to run, as GoogleTest's --gtest_filter names them (default: all)")
    parser.add_argument("--repeat", type=int, default=1, help="how many times to run them (default: 1)")
    parser.add_argument("--kerberos", action="store_true",
                        help="start a Kerberos server too. Needs a build tree made with -DENABLE_KAFKA_KERBEROS=ON, which --build names")
    parser.add_argument("--server-directory", type=Path, help=argparse.SUPPRESS)
    parser.add_argument("--control", nargs="+", help=argparse.SUPPRESS)
    arguments = parser.parse_args()
    kafka = arguments.kafka.expanduser().resolve()
    if not (kafka / "bin" / "kafka-server-start.sh").is_file():
        parser.error(f"{kafka} is not an unpacked Kafka release")
    try:
        if arguments.control:
            control(SecureKafka(kafka, arguments.server_directory), arguments.control)
            return 0
        program = arguments.build.resolve() / TEST_PROGRAM
        if not program.is_file():
            parser.error(f"{program} does not exist: build the project first, with ENABLE_KAFKA on")
        return run_tests(kafka, program, arguments)
    except (TestFailure, kerberos_server.KerberosError) as failure:
        print(f"FAILED: {failure}", file=sys.stderr)
        return 1


if __name__ == "__main__":
    sys.exit(main())

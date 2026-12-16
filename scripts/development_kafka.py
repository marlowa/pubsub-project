# Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
# SPDX-License-Identifier: Apache-2.0
"""The Kafka server a development environment runs for itself, on one machine: the component "kafka" of environments/dev.toml.

scripts/deploy.py calls prepare(), which makes the server's certificates, its configuration and its users, from the environment file's
[kafka_server] section. scripts/devenv.py then starts and stops the server with the venue's own components. A script that needs Kafka
while the venue is stopped, as deploy.py does to create a topic, holds running() open for as long as it does.

The server accepts clients only from this machine, over encrypted connections, and only those that give a user name and password. Its
other listener, for the controller inside the same process, is neither encrypted nor protected by a password, and also accepts only
connections from this machine. That is enough for development, and for nothing else."""

from __future__ import annotations

import contextlib
import os
import subprocess
import time
from collections.abc import Iterator
from pathlib import Path

import certificates
import development_servers
import kafka_administration
from kafka_administration import KafkaError

COMPONENT = "kafka"
_READY_TIMEOUT = 90.0  # seconds


def _settings_file(install_dir: Path) -> Path:
    return install_dir / "etc" / "kafka" / "server.properties"


def _data_directory(env: dict, install_dir: Path) -> Path:
    return install_dir / env["kafka_server"]["data_directory"]


def server_command(install_dir: Path) -> list[str]:
    """The command that runs the server. Kafka's script replaces itself with the Java process, so a signal sent to the process that this
    command starts reaches the server itself."""
    settings_file = _settings_file(install_dir)
    if not settings_file.is_file():
        raise KafkaError(f"there is no {settings_file}: deploy the venue with [oar] enabled = true in the environment file first")
    return [str(kafka_administration.kafka_directory() / "bin" / "kafka-server-start.sh"), str(settings_file)]


def server_environment(env: dict, install_dir: Path) -> dict[str, str]:
    """The environment variables the server needs besides those of its caller: where to write what it logs, how much memory it may use, and
    the administrator's password, which its configuration refers to."""
    variable = env["kafka_administrator"]["password_environment_variable"]
    return {"LOG_DIR": str(install_dir / "log" / "kafka"), "KAFKA_HEAP_OPTS": "-Xmx512m",
            variable: kafka_administration.password_for_login(kafka_administration.required_password(env, variable))}


def prepare(env: dict, install_dir: Path, renew_certificates: bool) -> None:
    """Makes what the server needs and does not have: its certificate, signed by a certificate authority of its own, and its data directory,
    whose users are the administrator, the schema registry and each program that publishes. The programs' deployed configurations say
    who they are. The server's own configuration is written every time."""
    directory = _settings_file(install_dir).parent
    directory.mkdir(parents=True, exist_ok=True)
    authority = install_dir / env["oar"]["kafka"]["trusted_certificates_file"]
    server_certificate = directory / "server.pem"
    if renew_certificates or not authority.exists() or not server_certificate.exists():
        _make_certificates(authority, server_certificate)
        print(f"  generated: {authority.relative_to(install_dir)} and {server_certificate.relative_to(install_dir)}")
    kafka_administration.write_settings(_settings_file(install_dir), _server_settings(env, install_dir, authority, server_certificate))
    if not (_data_directory(env, install_dir) / "meta.properties").exists():
        _make_data_directory(env, install_dir)


def _make_certificates(authority: Path, server_certificate: Path) -> None:
    """Makes a certificate authority, and the file that holds the server's key and the certificate that the authority signed for it."""
    authority_key = authority.with_suffix(".key")
    certificates.generate_certificate_authority(authority, authority_key, "pubsub development Kafka certificate authority")
    key = server_certificate.with_suffix(".key")
    certificate = server_certificate.with_suffix(".crt")
    certificates.generate_signed_certificate(certificate, key, "localhost",
                                             ["basicConstraints=CA:FALSE", "keyUsage=critical,digitalSignature,keyEncipherment",
                                              "extendedKeyUsage=serverAuth,clientAuth", "subjectAltName=DNS:localhost,IP:127.0.0.1"],
                                             authority, authority_key=authority_key)
    # Kafka reads the key and the certificate from one file.
    server_certificate.unlink(missing_ok=True)
    descriptor = os.open(server_certificate, os.O_WRONLY | os.O_CREAT | os.O_EXCL, 0o600)
    with os.fdopen(descriptor, "w") as both:
        both.write(key.read_text(encoding="utf-8") + certificate.read_text(encoding="utf-8"))


def _schema_registry_user(env: dict) -> list[str]:
    """The user the development environment's schema registry connects as, if it has a registry of its own."""
    return [env["schema_registry"]["kafka_username"]] if "schema_registry" in env else []


def _server_settings(env: dict, install_dir: Path, authority: Path, server_certificate: Path) -> dict[str, str]:
    clients = env["oar"]["kafka"]["bootstrap_servers"][0]
    controller = f"localhost:{env['kafka_server']['controller_port']}"
    administrator = env["kafka_administrator"]
    return {
        "process.roles": "broker,controller",
        "node.id": "1",
        "controller.quorum.voters": f"1@{controller}",
        "listeners": f"SASL_SSL://{clients},CONTROLLER://{controller}",
        "advertised.listeners": f"SASL_SSL://{clients}",
        "controller.listener.names": "CONTROLLER",
        "inter.broker.listener.name": "SASL_SSL",
        "listener.security.protocol.map": "SASL_SSL:SASL_SSL,CONTROLLER:PLAINTEXT",
        "sasl.enabled.mechanisms": "SCRAM-SHA-512",
        "sasl.mechanism.inter.broker.protocol": "SCRAM-SHA-512",
        "listener.name.sasl_ssl.scram-sha-512.sasl.jaas.config": kafka_administration.login(administrator["username"],
                                                                                         administrator["password_environment_variable"]),
        "ssl.keystore.type": "PEM",
        "ssl.keystore.location": str(server_certificate),
        "ssl.truststore.type": "PEM",
        "ssl.truststore.location": str(authority),
        "authorizer.class.name": "org.apache.kafka.metadata.authorizer.StandardAuthorizer",
        # The controller's listener does not ask who its clients are. The schema registry makes and uses topics of its own.
        "super.users": ";".join(f"User:{name}" for name in [administrator["username"], "ANONYMOUS", *_schema_registry_user(env)]),
        "log.dirs": str(_data_directory(env, install_dir)),
        "log.retention.hours": str(env["kafka_server"]["retention_hours"]),
        # Kafka's own topics need as many machines as these say, and there is one.
        "offsets.topic.replication.factor": "1",
        "transaction.state.log.replication.factor": "1",
        "transaction.state.log.min.isr": "1",
        # A name typed wrongly must not become a topic with the wrong settings.
        "auto.create.topics.enable": "false",
        **kafka_administration.READ_ENVIRONMENT_VARIABLES,
    }


def _make_data_directory(env: dict, install_dir: Path) -> None:
    """Makes the server's data directory, empty but for its users."""
    kafka = kafka_administration.kafka_directory()
    environment = {**kafka_administration.tool_environment(install_dir / "log" / "kafka_tools"), **server_environment(env, install_dir)}
    cluster = kafka_administration.run_tool(kafka, environment, "kafka-storage.sh", "random-uuid").strip().splitlines()[-1]
    administrator = env["kafka_administrator"]
    users = {administrator["username"]: administrator["password_environment_variable"]}
    users.update({publisher.username: publisher.password_environment_variable for publisher in kafka_administration.publishers(env, install_dir)})
    users.update({consumer.username: consumer.password_environment_variable for consumer in kafka_administration.consumers(env, install_dir)})
    if "schema_registry" in env:
        users[env["schema_registry"]["kafka_username"]] = env["schema_registry"]["kafka_password_environment_variable"]
    user_arguments = [argument for username, variable in users.items()
                      for argument in ("--add-scram", f'SCRAM-SHA-512=[name="{username}",password="{kafka_administration.required_password(env, variable)}"]')]
    kafka_administration.run_tool(kafka, environment, "kafka-storage.sh", "format", "--cluster-id", cluster, "--config", str(_settings_file(install_dir)),
                                  *user_arguments)
    print(f"  made Kafka's data directory, {_data_directory(env, install_dir)}")


@contextlib.contextmanager
def running(env: dict, install_dir: Path, run_dir: Path) -> Iterator[None]:
    """Has the development Kafka running inside a with block. If it is not running already, it is started, and stopped again at the end. An
    environment with no [kafka_server] section uses a Kafka that somebody else runs, and for that nothing is started."""
    if "kafka_server" not in env or development_servers.is_running(run_dir, COMPONENT):
        yield
        return
    output_file = install_dir / "log" / "kafka" / "started_for_a_script.out"
    with development_servers.started(COMPONENT, server_command(install_dir), server_environment(env, install_dir), run_dir, output_file) as server:
        _wait_until_ready(env, install_dir, server, output_file)
        yield


def _wait_until_ready(env: dict, install_dir: Path, server: subprocess.Popen, output_file: Path) -> None:
    administration = kafka_administration.KafkaAdministration(env, install_dir)
    deadline = time.monotonic() + _READY_TIMEOUT
    while True:
        if server.poll() is not None:
            raise KafkaError(f"Kafka stopped as soon as it was started; see {output_file}")
        try:
            administration.check_connection()
            return
        except KafkaError as error:
            if "Authentication failed" in str(error):
                raise KafkaError(f"Kafka does not accept the administrator's password. The development Kafka keeps the passwords it was given when its "
                                 f"data directory was made: to change them, remove {_data_directory(env, install_dir)} and deploy again") from error
            if time.monotonic() >= deadline:
                raise KafkaError(f"Kafka did not become ready within {_READY_TIMEOUT:.0f} seconds; see {output_file}. {error}") from error
        time.sleep(0.5)

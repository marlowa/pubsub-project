# Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
# SPDX-License-Identifier: Apache-2.0
"""What a deployment does to the schema registry (docs/pubsub/oar_external_stream.md, section 8.2).

scripts/deploy.py calls register_schemas(). For each topic a deployed program publishes to, it registers the schema of the topic's
messages, saves a copy of everything the registry holds, and writes the number the registry gave the schema into the program's
configuration. It never registers anything in a registry that has lost its data, because the schemas would get new numbers, and events
already published carry the old ones.

The registry is Apicurio, with a web server in front of it that checks passwords. Only the parts Confluent's interface does not have,
which are the address that says the registry is ready and the export, are Apicurio's own."""

from __future__ import annotations

import base64
import datetime
import http.client
import json
import os
import ssl
import time
import urllib.error
import urllib.request
import zipfile
from pathlib import Path

import environment_components
import kafka_administration
from kafka_administration import KafkaError
from toml_parser import read_toml

# Where Apicurio serves Confluent's interface. The configured address ends with it.
_CONFLUENT_PATH = "/apis/ccompat/v7"
_READY_TIMEOUT = 90.0  # seconds
_REQUEST_TIMEOUT = 20.0  # seconds
# The first line of what is added to a program's configuration.
_ADDED_BY_DEPLOYMENT = "# Added by the deployment: the number the schema registry gave to the schema of each message the program writes."


class SchemaRegistry:
    """The schema registry, as the deployment's user sees it."""

    def __init__(self, env: dict, install_dir: Path) -> None:
        """The environment file says where the registry is, in [oar.kafka.registry], and which user may change it, in
        [schema_registry_administrator]."""
        connection = env["oar"]["kafka"]["registry"]
        if not connection["url"].endswith(_CONFLUENT_PATH):
            raise KafkaError(f"the address of the schema registry, url in [oar.kafka.registry], must end with {_CONFLUENT_PATH}. It is {connection['url']}")
        self._address = connection["url"].removesuffix(_CONFLUENT_PATH)
        administrator = env["schema_registry_administrator"]
        variable = administrator["password_environment_variable"]
        password = environment_components.password(env, variable)
        if password is None:
            raise KafkaError(f"the environment variable {variable} must hold the password of the schema registry's user {administrator['username']}")
        self._login = "Basic " + base64.b64encode(f"{administrator['username']}:{password}".encode()).decode()
        authority = install_dir / connection["trusted_certificates_file"]
        if not authority.is_file():
            raise KafkaError(f"there is no {authority}, which must hold the certificate authority of the schema registry's web server")
        # The empty ProxyHandler stops a proxy named by an environment variable from being used.
        self._opener = urllib.request.build_opener(urllib.request.ProxyHandler({}),
                                                   urllib.request.HTTPSHandler(context=ssl.create_default_context(cafile=str(authority))))

    def request(self, method: str, path: str, body: bytes | None = None, headers: dict[str, str] | None = None) -> tuple[int, bytes]:
        """Sends one request and returns the HTTP status and the answer. Raises KafkaError if there is no answer, or the user is refused."""
        request = urllib.request.Request(self._address + path, data=body, method=method, headers={"Authorization": self._login, **(headers or {})})
        try:
            with self._opener.open(request, timeout=_REQUEST_TIMEOUT) as answer:
                return answer.status, answer.read()
        except urllib.error.HTTPError as error:
            if error.code in (401, 403):
                raise KafkaError(f"the schema registry at {self._address} refuses the deployment's user, or its password (HTTP status {error.code})") from error
            return error.code, error.read()
        except (OSError, http.client.HTTPException) as error:
            raise KafkaError(f"the schema registry at {self._address} cannot be reached: {error}") from error

    def _ask(self, method: str, path: str, body: dict | None = None) -> tuple[int, dict | list]:
        """Sends one request of Confluent's interface."""
        status, answer = self.request(method, _CONFLUENT_PATH + path, None if body is None else json.dumps(body).encode(),
                                      {"Content-Type": "application/vnd.schemaregistry.v1+json"})
        try:
            return status, json.loads(answer)
        except ValueError as error:
            raise KafkaError(f"the schema registry's answer to {method} {path} could not be understood: HTTP status {status}, {answer[:200]!r}") from error

    def is_ready(self) -> bool:
        """Whether the registry has read all its data. While it starts, it says of schemas it does hold that it has none."""
        return self.request("GET", "/health/ready")[0] == 200

    def wait_until_ready(self, time_limit: float = _READY_TIMEOUT) -> None:
        """Raises KafkaError if the registry is not ready within a number of seconds."""
        deadline = time.monotonic() + time_limit
        while True:
            problem = "it answers that it is not ready"
            try:
                if self.is_ready():
                    return
            except KafkaError as error:
                problem = str(error)
                if "HTTP status 401" in problem or "CERTIFICATE_VERIFY_FAILED" in problem:
                    raise
            if time.monotonic() >= deadline:
                raise KafkaError(f"the schema registry did not become ready within {time_limit:.0f} seconds: {problem}")
            time.sleep(0.5)

    def versions(self, subject: str) -> list[int]:
        """The versions registered for a subject, which is the registry's name for the schemas of one topic."""
        status, answer = self._ask("GET", f"/subjects/{subject}/versions")
        if status == 404:
            return []
        if status != 200:
            raise KafkaError(f"the schema registry did not say which versions it holds for {subject}: {answer}")
        return list(answer)

    def require_compatibility(self, subject: str) -> None:
        """Makes the registry refuse a version that is not compatible, in both directions, with every version already registered."""
        status, answer = self._ask("PUT", f"/config/{subject}", {"compatibility": "FULL_TRANSITIVE"})
        if status != 200:
            raise KafkaError(f"the schema registry did not accept the compatibility rule for {subject}: {answer}")

    def register(self, subject: str, version: int, schema: str) -> int:
        """Registers one version and returns its number. A version already registered keeps its number. If the registry holds another schema as
        that version, nothing is registered."""
        if version not in self.versions(subject):
            status, answer = self._ask("POST", f"/subjects/{subject}/versions", {"schema": schema})
            if status != 200:
                raise KafkaError(f"the schema registry refused version {version} of the schema for {subject}: {answer}")
        status, answer = self._ask("POST", f"/subjects/{subject}", {"schema": schema})
        # The text is compared too, because the registry finds a schema that differs only in its descriptions, and the program compares the
        # registry's text with its own when it starts.
        if status != 200 or int(answer["version"]) != version or answer["schema"] != schema:
            raise KafkaError(f"the schema registry does not hold this release's schema as version {version} for {subject}. Another schema was registered as "
                             "that version. Where that was an unreleased version, in a development environment, remove the data of its Kafka and the "
                             "exports of its schema registry, and deploy again")
        number = int(answer["id"])
        # What the program itself will ask when it starts.
        status, text = self.request("GET", f"{_CONFLUENT_PATH}/schemas/ids/{number}/schema")
        if status != 200 or text.decode("utf-8") != schema:
            raise KafkaError(f"the schema registry does not give back schema number {number} as it was registered")
        return number

    def export(self) -> bytes:
        """A copy of everything the registry holds, as a zip file, from which it can be restored with the same numbers."""
        status, answer = self.request("GET", "/apis/registry/v3/admin/export")
        if status != 200:
            raise KafkaError(f"the schema registry did not give an export: HTTP status {status}, {answer[:200]!r}")
        return answer

    def restore(self, export: bytes) -> None:
        """Loads an export into a registry that holds nothing, keeping the numbers."""
        status, answer = self.request("POST", "/apis/registry/v3/admin/import", export,
                                      {"Content-Type": "application/zip", "X-Registry-Preserve-GlobalId": "true", "X-Registry-Preserve-ContentId": "true"})
        if status not in (200, 201, 204):
            raise KafkaError(f"the schema registry did not accept the export: HTTP status {status}, {answer[:200]!r}")


def schema_versions(install_dir: Path, topic: str, register_unreleased: bool) -> tuple[str, list[str]]:
    """The message type a declared topic carries, and the text of each version of its schema, from version 1 to the one this release writes.

    A version that has not been released may still change, and what is registered can never be taken back. So it is registered only where the
    environment says so."""
    schemas = install_dir / "schemas"
    listed = read_toml(schemas / "declared" / "external_topics.toml")["topics"] if (schemas / "declared").is_dir() else []
    declared = {entry["name"]: entry for entry in listed}.get(topic)
    if declared is None:
        raise KafkaError(f"this release holds no schema for the topic {topic}: {schemas / 'declared'} does not list it")
    message, version = declared["message"], declared["version"]
    released = [schemas / "released" / message / f"v{number}.avsc" for number in range(1, version + 1)]
    files = [file for file in released if file.is_file()]
    if len(files) == version:
        return message, [file.read_text(encoding="utf-8") for file in files]
    if files != released[:-1]:
        raise KafkaError(f"this release does not hold every released version of {message} before version {version}: {schemas / 'released' / message}")
    if not register_unreleased:
        raise KafkaError(f"version {version} of {message}, which this release writes, has not been released, so it must not be registered with this "
                         "environment's schema registry. Only a development environment may do that, by setting register_unreleased_schemas = true in "
                         "[schema_registry_administrator]")
    return message, [file.read_text(encoding="utf-8") for file in [*files, schemas / "declared" / f"{message}.avsc"]]


def exports_holding(directory: Path, subject: str) -> list[Path]:
    """The saved exports that hold a schema for a subject, oldest first."""
    found = []
    for file in sorted(directory.glob("*.zip")):
        try:
            with zipfile.ZipFile(file) as export:
                if any(f"/artifacts/{subject}/" in name for name in export.namelist()):
                    found.append(file)
        except zipfile.BadZipFile as error:
            raise KafkaError(f"{file} is not a complete export of the schema registry. Remove it, and deploy again") from error
    return found


def _export_directory(env: dict, install_dir: Path) -> Path:
    """The directory exports are saved in, made if it is missing. Raises KafkaError if a file cannot be written there."""
    directory = install_dir / env["schema_registry_administrator"]["export_directory"]
    try:
        directory.mkdir(parents=True, exist_ok=True)
    except OSError as error:
        raise KafkaError(f"the directory for exports of the schema registry, {directory}, cannot be made: {error}") from error
    if not os.access(directory, os.W_OK | os.X_OK):
        raise KafkaError(f"exports of the schema registry cannot be written to {directory}")
    return directory


def _save_export(registry: SchemaRegistry, directory: Path, subjects: list[str]) -> Path:
    """Saves an export, under a name that no earlier one has, and checks that it holds the schemas just registered."""
    name = datetime.datetime.now(datetime.timezone.utc).strftime("schema_registry_%Y%m%dT%H%M%S_%fZ")
    incomplete = directory / f"{name}.incomplete"
    try:
        incomplete.write_bytes(registry.export())
        file = incomplete.rename(directory / f"{name}.zip")
    except OSError as error:
        raise KafkaError(f"the export of the schema registry could not be saved in {directory}: {error}") from error
    for subject in subjects:
        if file not in exports_holding(directory, subject):
            raise KafkaError(f"the export of the schema registry, {file}, does not hold the schema for {subject}")
    return file


def write_schema_numbers(config_file: Path, entries: list[tuple[str, int, int]]) -> None:
    """Adds to a program's configuration the message, version and number of each schema, in place of any an earlier deployment added."""
    text = config_file.read_text(encoding="utf-8").partition(_ADDED_BY_DEPLOYMENT)[0].rstrip("\n")
    tables = [f'[[external_messaging.kafka.schemas]]\nmessage = "{message}"\nversion = {version}\nregistry_id = {number}\n'
              for message, version, number in entries]
    config_file.write_text("\n".join([text, "", _ADDED_BY_DEPLOYMENT, *tables]), encoding="utf-8")


def register_schemas(env: dict, install_dir: Path) -> None:
    """Registers the schemas of every program of the environment that publishes to Kafka, saves an export of the registry, and writes the
    schemas' numbers into the programs' configurations. Raises KafkaError, and writes none, if any of it cannot be done."""
    administrator = env["schema_registry_administrator"]
    directory = _export_directory(env, install_dir)
    registry = SchemaRegistry(env, install_dir)
    registry.wait_until_ready()

    publishers = kafka_administration.publishers(env, install_dir)
    schemas = {name: schema_versions(install_dir, name.removeprefix(publisher.topic_prefix), administrator.get("register_unreleased_schemas", False))
               for publisher in publishers for name in publisher.topics}
    # A topic to which a day is published again carries the events of its everyday topic, so the same schemas are registered under its
    # name too, for tools that find a topic's schema by the topic's name. The events carry the everyday topic's numbers, which is all a
    # consumer needs to decode them (docs/pubsub/oar_external_stream.md, section 13.8).
    schemas.update({name: schemas[everyday] for publisher in publishers for name, everyday in publisher.replay_topics.items()})
    # Looked at for every topic before anything is registered, because registering changes what the registry would have to be restored from.
    for topic in schemas:
        subject = f"{topic}-value"
        exports = exports_holding(directory, subject)
        if exports and not registry.versions(subject):
            raise KafkaError(f"the schema registry holds no schema for {subject}, although an earlier deployment registered one. It has lost its data. "
                             "Registering the schema again could give it another number, and events already published could then not be read. Nothing "
                             f"has been registered. Load the latest export, {exports[-1]}, into the registry, and deploy again "
                             "(docs/pubsub/oar_external_stream.md, section 8.2)")

    entries = {}
    for topic, (message, texts) in schemas.items():
        subject = f"{topic}-value"
        registry.require_compatibility(subject)
        numbers = [registry.register(subject, version, text) for version, text in enumerate(texts, start=1)]
        entries[topic] = (message, len(numbers), numbers[-1])
        print(f"  schema {subject}: version {len(numbers)} of {message} has number {numbers[-1]}")
    print(f"  saved an export of the schema registry: {_save_export(registry, directory, [f'{topic}-value' for topic in schemas])}")
    for publisher in publishers:
        write_schema_numbers(publisher.config_file, [entries[topic] for topic in publisher.topics])

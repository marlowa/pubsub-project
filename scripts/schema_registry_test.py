#!/usr/bin/env python3
# Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
# SPDX-License-Identifier: Apache-2.0
"""
schema_registry_test.py -- test what a deployment and the order activity recorder do with a real schema registry.

What it does
------------
It runs scripts/deploy.py, for an environment like the development environment but with the order activity recorder switched on,
into an install directory of its own. That makes and starts a Kafka server, Apicurio Registry, and the web server in front of it. It
then checks that:

  - the schema is registered, its number is written into the recorder's configuration, and an export of the registry is saved;
  - deploying again gives the same number;
  - only the deployment's user can change the registry, whatever the request says about who is asking, and a request without a valid
    password, or that is not encrypted, is refused;
  - the deployment is refused, with nothing registered, for a version of the schema that has not been released, for one that is not
    compatible with what is registered, for one that differs from what is registered under its version, if the export cannot be saved,
    and if the registry has lost its data;
  - a registry that has lost its data, and is given the export, holds every schema under its old number;
  - the recorder starts if the registry confirms its schema, and refuses to start if its number belongs to another schema;
  - the recorder starts, and says what is wrong, if the registry does not hold its number, is not running, refuses its password, or has
    a certificate from another authority or for another host. In the last two cases it does not send its password.

What it needs
-------------
An unpacked Kafka release and an unpacked Apicurio Registry release, Java 21 to run them, Apache httpd, openssl, and a finished build.
It is not part of the build, because it needs those releases. It downloads nothing. It takes free ports, so it does not disturb a Kafka
already running. It writes only to tmp/schema_registry_test under the directory it is run from, which it empties first. It takes about
four minutes.

The exit status is 0 only if every test passed.

Usage:
    ./scripts/schema_registry_test.py --kafka ~/kafka_2.13-4.3.1 --apicurio ~/apicurio-registry-app-3.4.0
    ./scripts/schema_registry_test.py --kafka ~/kafka_2.13-4.3.1 --apicurio ~/apicurio-registry-app-3.4.0 wrong_number
"""

from __future__ import annotations

import base64
import contextlib
import http.server
import json
import ssl
import subprocess
import sys
import threading
import time
import urllib.error
import urllib.request
from collections.abc import Callable, Iterator
from pathlib import Path

import certificates
import development_kafka
import development_schema_registry
import development_servers
import schema_registry
from deployment_under_test import PASSWORDS, RECORDER_PROGRAM, TOPIC, Deployment, new_deployment, read_command_line, require, run_test
from kafka_client_test import TestFailure
from toml_parser import read_toml

SUBJECT = f"{TOPIC}-value"
CONFLUENT = "/apis/ccompat/v7"
JSON = {"Content-Type": "application/vnd.schemaregistry.v1+json"}
OTHER_SCHEMA = '{"type": "record", "name": "Other", "fields": []}'
STARTED = "OrderActivityRecorder: starting reactor"
CONFIRMED = "the schema registry confirms that version 1 of OrderEvent is its schema number"


def registry_of(deployment: Deployment) -> schema_registry.SchemaRegistry:
    """The registry, as the deployment's user sees it."""
    return schema_registry.SchemaRegistry(deployment.env, deployment.install_dir)


def configuration_file(deployment: Deployment, instance: str = "primary") -> Path:
    """The deployed configuration of one of the two recorders."""
    return deployment.install_dir / "etc" / "order_activity_recorder" / f"order_activity_recorder_{instance}.toml"


def configured_number(deployment: Deployment) -> int:
    """The number the deployment wrote into the configurations of both recorders."""
    schemas, others = (read_toml(configuration_file(deployment, instance))["external_messaging"]["kafka"]["schemas"] for instance in ("primary", "secondary"))
    require(schemas == others, f"the two recorders are given different schemas: {schemas} and {others}")
    require(len(schemas) == 1 and schemas[0]["message"] == "OrderEvent" and schemas[0]["version"] == 1, f"the configuration holds {schemas}")
    return schemas[0]["registry_id"]


def declared_schema(deployment: Deployment) -> Path:
    """The file of the schema that the release writes."""
    return deployment.install_dir / "schemas" / "declared" / "OrderEvent.avsc"


def exports(deployment: Deployment) -> list[Path]:
    """The exports saved, oldest first."""
    return sorted((deployment.install_dir / "var" / "schema_registry_exports").iterdir())


def status_of(deployment: Deployment, request_line: str, login: str | None, body: str | None = None, headers: dict[str, str] | None = None) -> int:
    """The HTTP status the registry's web server answers a request with. request_line is the method and the path, and login is a user name and
    password with a colon between them."""
    method, path = request_line.split(" ")
    connection = deployment.env["oar"]["kafka"]["registry"]
    request = urllib.request.Request(connection["url"].removesuffix(CONFLUENT) + path, method=method, data=None if body is None else body.encode(),
                                     headers={**JSON, **(headers or {})})
    if login is not None:
        request.add_header("Authorization", "Basic " + base64.b64encode(login.encode()).decode())
    context = ssl.create_default_context(cafile=str(deployment.install_dir / connection["trusted_certificates_file"]))
    try:
        with urllib.request.urlopen(request, context=context, timeout=20) as answer:
            return answer.status
    except urllib.error.HTTPError as error:
        return error.code


def run_recorder(deployment: Deployment, changes: dict[str, str] | None = None, password: str | None = None) -> tuple[int | None, str]:
    """Starts the recorder with its deployed configuration, each piece of text in changes replaced by the other, until it has started its
    reactor or given up. Returns its exit status, or None if it started, and its Quill log."""
    text = configuration_file(deployment).read_text(encoding="utf-8")
    # A processor layout and a port for its metrics belong to a whole venue, and there is none here.
    for old, new in {"cpu_pinning_enabled    = true": "cpu_pinning_enabled = false", "[metrics]\nenabled     = true": "[metrics]\nenabled = false",
                     **(changes or {})}.items():
        require(old in text, f"the recorder's configuration does not contain {old!r}, which this test replaces")
        text = text.replace(old, new)
    configuration = deployment.install_dir / "run" / "recorder_under_test.toml"
    configuration.write_text(text, encoding="utf-8")
    log = deployment.install_dir / "log" / "recorder_under_test.log"
    log.unlink(missing_ok=True)
    variables = {name: PASSWORDS[name] for name in ("PUBSUB_OAR_KAFKA_PASSWORD", "PUBSUB_OAR_KAFKA_REGISTRY_PASSWORD")}
    if password is not None:
        variables["PUBSUB_OAR_KAFKA_REGISTRY_PASSWORD"] = password
    with subprocess.Popen([str(deployment.build / RECORDER_PROGRAM), str(log), str(configuration), "--trading-day", "20260105"], env=variables,
                          stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL) as recorder:
        deadline = time.monotonic() + 30
        status = None
        while time.monotonic() < deadline:
            status = recorder.poll()
            if status is not None or (log.is_file() and STARTED in log.read_text(encoding="utf-8")):
                break
            time.sleep(0.05)
        else:
            recorder.kill()
            raise TestFailure("the recorder neither started nor gave up within 30 seconds")
        if status is None:
            recorder.terminate()
            try:
                recorder.wait(15)
            except subprocess.TimeoutExpired:
                recorder.kill()
                raise TestFailure("the recorder did not stop when it was asked to") from None
    return status, log.read_text(encoding="utf-8")


def expect_started(result: tuple[int | None, str], level: str, *expected: str) -> None:
    """Checks that the recorder started, and logged, at a level, a line that contains each text."""
    status, log = result
    require(status is None, f"the recorder did not start: {log[-1500:]}")
    lines = [line for line in log.splitlines() if "schema registry" in line]
    require(any(level in line and all(text in line for text in expected) for line in lines), f"the recorder did not log {expected} at {level}: {lines}")


def expect_refusal(deployment: Deployment, *expected: str) -> None:
    """Deploys, and checks that it is refused, saying each text expected, and that the registry holds what it did and no export was saved."""
    before = (registry_of(deployment).versions(SUBJECT), exports(deployment))
    result = deployment.deploy()
    refusal = result.stdout.partition("error: ")[2]
    require(result.returncode != 0, f"the deployment was accepted: {result.stdout[-1000:]}")
    for text in expected:
        require(text in refusal, f"the refusal does not say {text!r}: {refusal or result.stdout[-1000:]}")
    require((registry_of(deployment).versions(SUBJECT), exports(deployment)) == before, "the refused deployment registered a schema or saved an export")


def first_deployment(deployment: Deployment) -> None:
    """The first deployment makes the servers, registers the schema, saves an export, and stops the servers again."""
    result = deployment.deploy()
    require(result.returncode == 0, f"the deployment failed: {result.stdout[-2000:]}")
    number = configured_number(deployment)
    require(f"schema {SUBJECT}: version 1 of OrderEvent has number {number}" in result.stdout, f"the deployment said: {result.stdout[-1000:]}")
    require(len(exports(deployment)) == 1 and exports(deployment)[0].suffix == ".zip", f"the exports are {exports(deployment)}")
    for component in (development_kafka.COMPONENT, development_schema_registry.COMPONENT, development_schema_registry.WEB_SERVER_COMPONENT):
        require(f"stopped {component}\n" in result.stdout, f"the deployment left {component} running")


def deploying_again_gives_the_same_number(deployment: Deployment) -> None:
    """Nothing new is registered, and the configuration still has one entry."""
    number = configured_number(deployment)
    saved = len(exports(deployment))
    result = deployment.deploy()
    require(result.returncode == 0, f"the deployment failed: {result.stdout[-1500:]}")
    require(configured_number(deployment) == number, "the number changed")
    require(registry_of(deployment).versions(SUBJECT) == [1], f"the registry holds versions {registry_of(deployment).versions(SUBJECT)}")
    require(len(exports(deployment)) == saved + 1, "the second deployment did not save an export of its own")


def only_the_deployment_may_change_the_registry(deployment: Deployment) -> None:
    """The recorder's user can read, and nothing it sends lets it do more."""
    reader = f"oar:{PASSWORDS['PUBSUB_OAR_KAFKA_REGISTRY_PASSWORD']}"
    body = json.dumps({"schema": OTHER_SCHEMA})
    register = f"POST {CONFLUENT}/subjects/forged/versions"
    answers = {
        "reading": (200, status_of(deployment, f"GET {CONFLUENT}/subjects", reader)),
        "registering": (403, status_of(deployment, register, reader, body)),
        "registering with false names": (403, status_of(deployment, register, reader, body,
                                                        {"X-Forwarded-User": "deployment", "X-Forwarded-Groups": "sr-admin"})),
        "changing the compatibility rule": (403, status_of(deployment, f"PUT {CONFLUENT}/config/{SUBJECT}", reader, '{"compatibility": "NONE"}')),
        "deleting": (403, status_of(deployment, f"DELETE {CONFLUENT}/subjects/{SUBJECT}", reader)),
        "fetching the export": (403, status_of(deployment, "GET /apis/registry/v3/admin/export", reader)),
        "reading with a wrong password": (401, status_of(deployment, f"GET {CONFLUENT}/subjects", "oar:wrong")),
        "reading as nobody": (401, status_of(deployment, f"GET {CONFLUENT}/subjects", None)),
        "registering as nobody, with false names": (401, status_of(deployment, register, None, body,
                                                                   {"X-Forwarded-User": "deployment", "X-Forwarded-Groups": "sr-admin"})),
    }
    wrong = {what: answer for what, (expected, answer) in answers.items() if answer != expected}
    require(not wrong, f"these were answered wrongly: {wrong}")
    require(not registry_of(deployment).versions("forged"), "a schema was registered")
    plain = deployment.env["oar"]["kafka"]["registry"]["url"].replace("https://", "http://")
    try:
        with urllib.request.urlopen(f"{plain}/subjects", timeout=10) as answer:
            raise TestFailure(f"a request that is not encrypted was answered with HTTP status {answer.status}")
    except urllib.error.HTTPError as error:
        require(error.code == 400, f"a request that is not encrypted was answered with HTTP status {error.code}")


def recorder_confirms_its_schema(deployment: Deployment) -> None:
    """The deployed configuration is complete, and its number is the right one."""
    result = run_recorder(deployment)
    expect_started(result, "INFO", f"{CONFIRMED} {configured_number(deployment)}")
    require(PASSWORDS["PUBSUB_OAR_KAFKA_REGISTRY_PASSWORD"] not in result[1], "the recorder logged its password")


def wrong_number(deployment: Deployment) -> None:
    """The number belongs to another schema, so every event would be misread, and the recorder refuses to start."""
    other = registry_of(deployment).register("other-value", 1, OTHER_SCHEMA)
    status, log = run_recorder(deployment, {f"registry_id = {configured_number(deployment)}": f"registry_id = {other}"})
    require(status == 1, f"the recorder did not refuse to start: {log[-1000:]}")
    require(f"schema number {other} is not version 1 of OrderEvent" in log, f"the recorder said: {log[-1000:]}")


def number_not_held(deployment: Deployment) -> None:
    """The recorder asks for as long as its limit, reports an error, and starts."""
    before = time.monotonic()
    result = run_recorder(deployment, {f"registry_id = {configured_number(deployment)}": "registry_id = 999999"})
    require(time.monotonic() - before >= 4.5, "the recorder did not go on asking until its limit of 5 seconds")
    expect_started(result, "ERROR", "it holds no schema with number 999999")


def recorder_password_refused(deployment: Deployment) -> None:
    """The recorder says that its password is not accepted, and starts."""
    expect_started(run_recorder(deployment, password="wrong"), "WARNING", "does not accept the user name and password")


@contextlib.contextmanager
def false_registry(deployment: Deployment, host_in_certificate: str) -> Iterator[tuple[str, list[str]]]:
    """A web server that answers every request with the right schema, and has a certificate for a host, signed by the authority the recorder
    trusts. Gives its address, and the list of the requests it receives."""
    directory = deployment.install_dir / "run" / f"false_registry_{host_in_certificate}"
    directory.mkdir(exist_ok=True)
    authority = deployment.install_dir / "etc" / "kafka" / "authority.crt"
    certificate = directory / "server.crt"
    certificates.generate_signed_certificate(certificate, directory / "server.key", host_in_certificate, [f"subjectAltName=DNS:{host_in_certificate}"],
                                             authority, authority_key=authority.with_suffix(".key"))
    schema = declared_schema(deployment).read_bytes()
    received: list[str] = []

    def answer(request: http.server.BaseHTTPRequestHandler) -> None:
        received.append(request.headers.get("Authorization", ""))
        request.send_response(200)
        request.send_header("Content-Length", str(len(schema)))
        request.end_headers()
        request.wfile.write(schema)

    # http.server calls the method do_GET for a request, and log_message for each line it would otherwise print.
    handler = type("Handler", (http.server.BaseHTTPRequestHandler,), {"do_GET": answer, "log_message": lambda *_: None})
    context = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
    context.load_cert_chain(certificate, directory / "server.key")
    with http.server.ThreadingHTTPServer(("127.0.0.1", 0), handler) as server:
        server.handle_error = lambda request, client_address: None
        server.socket = context.wrap_socket(server.socket, server_side=True)
        thread = threading.Thread(target=server.serve_forever, daemon=True)
        thread.start()
        try:
            yield f"https://localhost:{server.server_address[1]}", received
        finally:
            server.shutdown()
            thread.join()


def certificate_for_another_host(deployment: Deployment) -> None:
    """The authority is right and the host is not, so the recorder does not send its password. With the right host, it does."""
    address = deployment.env["oar"]["kafka"]["registry"]["url"].removesuffix(CONFLUENT)
    with false_registry(deployment, "localhost") as (url, received):
        expect_started(run_recorder(deployment, {address: url}), "INFO", CONFIRMED)
        require(len(received) == 1 and received[0].startswith("Basic "), f"the server with the right certificate received {received}")
    with false_registry(deployment, "elsewhere") as (url, received):
        expect_started(run_recorder(deployment, {address: url}), "WARNING", "could not be asked", "host name")
        require(not received, "the recorder sent its password to a server whose certificate is for another host")


def certificate_from_another_authority(deployment: Deployment) -> None:
    """The recorder trusts a different authority, so it does not send its password."""
    authority = deployment.install_dir / "run" / "another_authority.crt"
    certificates.generate_certificate_authority(authority, authority.with_suffix(".key"), "another certificate authority")
    trusted = f'url = "{deployment.env["oar"]["kafka"]["registry"]["url"]}"\ntrusted_certificates_file = "'
    expect_started(run_recorder(deployment, {f"{trusted}{deployment.install_dir / 'etc' / 'kafka' / 'authority.crt'}": f"{trusted}{authority}"}), "WARNING",
                   "could not be asked", "certificate")


def unreleased_version(deployment: Deployment) -> None:
    """Any environment but a development one must not register a version that may still change."""
    deployment.change_environment({**deployment.ports, "register_unreleased_schemas = true": "register_unreleased_schemas = false"})
    try:
        expect_refusal(deployment, "version 1 of OrderEvent", "has not been released")
        # The same version is accepted once it has been released.
        released = deployment.install_dir / "schemas" / "released" / "OrderEvent" / "v1.avsc"
        released.parent.mkdir(parents=True)
        released.write_bytes(declared_schema(deployment).read_bytes())
        result = deployment.deploy()
        released.unlink()
        require(result.returncode == 0, f"the deployment refused a released version: {result.stdout[-1000:]}")
    finally:
        deployment.change_environment(deployment.ports)


# The end of the schema, and the same with one more field, which is a compatible change.
LAST_FIELD = "\n    }\n  ]\n}\n"
ANOTHER_FIELD = '\n    },\n    {"name": "one_more", "type": ["null", "string"], "default": null}\n  ]\n}\n'


def expect_schema_refused(deployment: Deployment, version: int, old: str, new: str, *expected: str) -> None:
    """Deploys a release whose schema has been changed, as a version, and checks that it is refused."""
    file = declared_schema(deployment)
    topics = file.with_name("external_topics.toml")
    released = deployment.install_dir / "schemas" / "released" / "OrderEvent" / "v1.avsc"
    originals = {path: path.read_text(encoding="utf-8") for path in (file, topics)}
    require(originals[file].count(old) >= 1, f"the schema does not contain {old!r}, which this test replaces")
    try:
        if version == 2:
            released.parent.mkdir(parents=True, exist_ok=True)
            released.write_text(originals[file], encoding="utf-8")
        file.write_text(originals[file].replace(old, new, 1), encoding="utf-8")
        topics.write_text(originals[topics].replace("version = 1", f"version = {version}"), encoding="utf-8")
        expect_refusal(deployment, *expected)
    finally:
        for path, text in originals.items():
            path.write_text(text, encoding="utf-8")
        released.unlink(missing_ok=True)


def schema_changed_without_a_new_version(deployment: Deployment) -> None:
    """The changes are compatible, but version 1 is already registered as something else. The registry itself would accept the added field, as
    version 2, and would take the changed description to be version 1."""
    expect_schema_refused(deployment, 1, LAST_FIELD, ANOTHER_FIELD, "does not hold this release's schema as version 1")
    expect_schema_refused(deployment, 1, "It is not taken from a clock", "Its description has changed",
                          f"does not hold this release's schema as version 1 for {SUBJECT}")


def incompatible_schema(deployment: Deployment) -> None:
    """Version 2 changes the type of a field. The compatibility rule the deployment set refuses it."""
    expect_schema_refused(deployment, 2, '"name": "seq_no",\n      "type": "long"', '"name": "seq_no",\n      "type": "string"',
                          f"refused version 2 of the schema for {SUBJECT}")


def export_cannot_be_saved(deployment: Deployment) -> None:
    """The deployment finds it out before it registers anything, so version 2, which the registry would accept, is not registered."""
    directory = deployment.install_dir / "var" / "schema_registry_exports"
    directory.chmod(0o500)
    try:
        expect_schema_refused(deployment, 2, LAST_FIELD, ANOTHER_FIELD, f"cannot be written to {directory}")
    finally:
        directory.chmod(0o755)


def administrator_password_refused(deployment: Deployment) -> None:
    """The environment says that somebody else runs the registry, so the deployment does not give its web server the password it has itself."""
    deployment.change_environment({**deployment.ports, "[schema_registry]\n": "[schema_registry_not_used]\n"})
    result = deployment.deploy(PUBSUB_SCHEMA_REGISTRY_ADMINISTRATOR_PASSWORD="wrong")
    deployment.change_environment(deployment.ports)
    require(result.returncode != 0 and "refuses the deployment's user, or its password" in result.stdout, f"the deployment said: {result.stdout[-1000:]}")


def registry_is_down(deployment: Deployment) -> None:
    """Neither server runs, and then only the web server does. The recorder starts."""
    expect_started(run_recorder(deployment), "WARNING", "could not be asked")
    with development_servers.started(development_schema_registry.WEB_SERVER_COMPONENT,
                                     development_schema_registry.server_command(development_schema_registry.WEB_SERVER_COMPONENT, deployment.install_dir), {},
                                     deployment.install_dir / "run", deployment.install_dir / "log" / "schema_registry" / "alone.out"):
        time.sleep(1)
        expect_started(run_recorder(deployment), "WARNING", "HTTP status 503")


def registry_has_lost_its_data(deployment: Deployment) -> None:
    """The deployment registers nothing in the empty registry, the recorder starts, and after the export has been loaded every schema has its
    old number."""
    number = configured_number(deployment)
    with development_schema_registry.running(deployment.env, deployment.install_dir, deployment.install_dir / "run"):
        registry = registry_of(deployment)
        # A schema that is registered and then deleted leaves its number unused. Without such a gap, a registry that numbered the schemas
        # afresh could give them the same numbers by chance.
        registry.register("deleted-value", 1, OTHER_SCHEMA.replace("Other", "Deleted"))
        other = registry.register("last-value", 1, OTHER_SCHEMA.replace("Other", "Last"))
        for path in ("/subjects/deleted-value", "/subjects/deleted-value?permanent=true"):
            require(registry.request("DELETE", CONFLUENT + path)[0] == 200, f"{path} could not be deleted")
        result = deployment.deploy()
        require(result.returncode == 0, f"the deployment failed: {result.stdout[-1000:]}")
    for topic in ("kafkasql-journal", "kafkasql-snapshots"):
        deployment.tool("kafka-topics.sh", "--delete", "--topic", topic)
    with development_schema_registry.running(deployment.env, deployment.install_dir, deployment.install_dir / "run"):
        registry = registry_of(deployment)
        require(not registry.versions(SUBJECT) and not registry.versions("last-value"), "the registry did not lose its data")
        expect_refusal(deployment, "has lost its data", str(exports(deployment)[-1]))
        expect_started(run_recorder(deployment), "ERROR", f"it holds no schema with number {number}", "has probably lost its data")

        registry.restore(exports(deployment)[-1].read_bytes())
        for wanted, schema in ((number, declared_schema(deployment).read_text(encoding="utf-8")), (other, OTHER_SCHEMA.replace("Other", "Last"))):
            status, text = registry.request("GET", f"{CONFLUENT}/schemas/ids/{wanted}/schema")
            require(status == 200 and text.decode() == schema, f"schema number {wanted} was not restored: HTTP status {status}")
        result = deployment.deploy()
        require(result.returncode == 0 and configured_number(deployment) == number, f"the deployment after the restoration said: {result.stdout[-1000:]}")
        expect_started(run_recorder(deployment), "INFO", f"{CONFIRMED} {number}")


WHILE_REGISTRY_RUNS: list[Callable[[Deployment], None]] = [
    recorder_confirms_its_schema, deploying_again_gives_the_same_number, only_the_deployment_may_change_the_registry, wrong_number, number_not_held,
    recorder_password_refused, certificate_for_another_host, certificate_from_another_authority, unreleased_version, schema_changed_without_a_new_version,
    incompatible_schema, export_cannot_be_saved, administrator_password_refused]
WHILE_REGISTRY_IS_STOPPED: list[Callable[[Deployment], None]] = [registry_is_down, registry_has_lost_its_data]


def run_tests(build: Path, names: list[str]) -> int:
    """Runs the tests named, or every test if none is, after the first deployment, which all of them need. Returns how many failed."""
    deployment = new_deployment("schema_registry_test", build)
    if not run_test(first_deployment, deployment):
        return 1
    run_dir = deployment.install_dir / "run"
    results = [True]
    with development_kafka.running(deployment.env, deployment.install_dir, run_dir):
        with development_schema_registry.running(deployment.env, deployment.install_dir, run_dir):
            results += [run_test(test, deployment) for test in WHILE_REGISTRY_RUNS if not names or test.__name__ in names]
        results += [run_test(test, deployment) for test in WHILE_REGISTRY_IS_STOPPED if not names or test.__name__ in names]
    print(f"{results.count(True)} of {len(results)} tests passed")
    return results.count(False)


def main() -> int:
    """Reads the command line and runs the tests."""
    build, names = read_command_line(__doc__, [*WHILE_REGISTRY_RUNS, *WHILE_REGISTRY_IS_STOPPED])
    return 1 if run_tests(build, names) else 0


if __name__ == "__main__":
    sys.exit(main())

# Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
# SPDX-License-Identifier: Apache-2.0
"""What scripts/kafka_deployment_test.py and scripts/schema_registry_test.py share: an install directory that scripts/deploy.py deploys to,
for an environment like the development environment but with the order activity recorder switched on, and the running of the tests."""

from __future__ import annotations

import argparse
import os
import re
import shutil
import subprocess
import sys
from collections.abc import Callable
from pathlib import Path

import devenv
import development_schema_registry
import kafka_administration
from kafka_client_test import TestFailure, free_ports

PROJECT_ROOT = Path(__file__).resolve().parent.parent
RECORDER_PROGRAM = Path("applications") / "order_activity_recorder" / "order_activity_recorder"
TOPIC = "dev.venue.order_events"
PASSWORDS = {"PUBSUB_CHECKER_KAFKA_PASSWORD": 'the "checker\'s" pass\\word',
             "PUBSUB_CHECKER_REGISTRY_PASSWORD": "the checker's password for the registry: \\ \" $",
             "PUBSUB_KAFKA_ADMINISTRATOR_PASSWORD": 'the "administrator\'s" pass\\word', "PUBSUB_OAR_KAFKA_PASSWORD": "the recorder's password",
             "PUBSUB_OAR_KAFKA_REGISTRY_PASSWORD": "the recorder's password for the registry: \\ \" $",
             "PUBSUB_SCHEMA_REGISTRY_ADMINISTRATOR_PASSWORD": "the deployment's password",
             "PUBSUB_SCHEMA_REGISTRY_KAFKA_PASSWORD": 'the "registry\'s" pass\\word',
             "PUBSUB_VIEWER_KAFKA_PASSWORD": 'the "viewer\'s" pass\\word',
             "PUBSUB_VIEWER_REGISTRY_PASSWORD": "the viewer's password for the registry: \\ \" $"}


def require(condition: bool, what: str) -> None:
    """Fails the test, saying what was expected, unless condition holds."""
    if not condition:
        raise TestFailure(what)


class Deployment:
    """An install directory, the environment file it is deployed from, and the Kafka server of that environment."""

    def __init__(self, directory: Path, build: Path) -> None:
        self.install_dir = directory / "installed"
        self.build = build
        self._environment_file = directory / "environment.toml"
        self._stage_configurations()
        ports = free_ports(6)
        # What to replace in the development environment's file so that Kafka and the schema registry listen at ports that are free.
        self.ports = {"localhost:11310": f"localhost:{ports[0]}", "controller_port = 11311": f"controller_port = {ports[1]}",
                      "https://localhost:11312": f"https://localhost:{ports[2]}", "\nport = 11313": f"\nport = {ports[3]}",
                      "management_port = 11314": f"management_port = {ports[4]}", "= 8083": f"= {ports[5]}"}
        self.change_environment(self.ports)

    def _stage_configurations(self) -> None:
        """Copies each component's configuration, and the schemas, as scripts/release.py puts them in a release."""
        for source in (PROJECT_ROOT / "applications").rglob("*.toml"):
            destination = self.install_dir / "etc" / source.parent.name / source.name
            destination.parent.mkdir(parents=True, exist_ok=True)
            shutil.copy2(source, destination)
        for source in (PROJECT_ROOT / "java").glob("*/config/*.toml"):
            destination = self.install_dir / "etc" / source.parent.parent.name.replace("-", "_") / "config" / source.name
            destination.parent.mkdir(parents=True, exist_ok=True)
            shutil.copy2(source, destination)
        shutil.copytree(self.build / "generated_avro", self.install_dir / "schemas" / "declared")

    def change_environment(self, changes: dict[str, str]) -> None:
        """Writes the environment file: the development environment's, with the recorder switched on, the install directory this one, and each
        piece of text in changes replaced by the other."""
        text = (PROJECT_ROOT / "environments" / "dev.toml").read_text(encoding="utf-8")
        for old, new in {"deploy.py does nothing to Kafka or the schema registry, and devenv.py starts none of them.\nenabled = false":
                         "deploy.py sets up both.\nenabled = true",
                         '"installed': f'"{self.install_dir}', **changes}.items():
            require(old in text, f"environments/dev.toml does not contain {old!r}, which this test replaces")
            text = text.replace(old, new)
        self._environment_file.write_text(text, encoding="utf-8")

    @property
    def env(self) -> dict:
        """The environment, as the scripts read it."""
        return devenv.load_env(self._environment_file)

    def deploy(self, **variables: str) -> subprocess.CompletedProcess:
        """Runs scripts/deploy.py, with the given environment variables changed."""
        return subprocess.run([sys.executable, str(PROJECT_ROOT / "scripts" / "deploy.py"), "--env", str(self._environment_file), "--skip-db",
                               "--skip-certs", "--install-dir", str(self.install_dir)], env={**os.environ, **variables}, text=True,
                              stdout=subprocess.PIPE, stderr=subprocess.STDOUT, check=False)

    def administration(self) -> kafka_administration.KafkaAdministration:
        """Kafka, as its administrator sees it."""
        return kafka_administration.KafkaAdministration(self.env, self.install_dir)

    def _tool_environment(self, variable: str) -> dict[str, str]:
        return {**kafka_administration.tool_environment(self.install_dir / "log" / "kafka_tools"),
                "PUBSUB_KAFKA_TOOL_PASSWORD": kafka_administration.password_for_login(PASSWORDS[variable])}

    @property
    def _server(self) -> str:
        return self.env["oar"]["kafka"]["bootstrap_servers"][0]

    @property
    def _administrator_file(self) -> Path:
        return self.install_dir / "run" / "kafka_administrator.properties"

    def tool(self, script: str, *arguments: str) -> str:
        """Runs one of Kafka's tools as the administrator."""
        return kafka_administration.run_tool(kafka_administration.kafka_directory(), self._tool_environment("PUBSUB_KAFKA_ADMINISTRATOR_PASSWORD"), script,
                                             "--bootstrap-server", self._server, "--command-config", str(self._administrator_file), *arguments)

    def publish_as_recorder(self, events: str) -> None:
        """Publishes each line of some text, as the recorder's user."""
        settings = self._administrator_file.with_name("kafka_recorder.properties")
        settings.write_text(self._administrator_file.read_text(encoding="utf-8").replace('username="administrator"', 'username="oar"'), encoding="utf-8")
        result = subprocess.run([str(kafka_administration.kafka_directory() / "bin" / "kafka-console-producer.sh"), "--bootstrap-server", self._server,
                                 "--command-config", str(settings), "--topic", TOPIC], env=self._tool_environment("PUBSUB_OAR_KAFKA_PASSWORD"),
                                input=events, text=True, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, check=False, timeout=60)
        require(result.returncode == 0 and "ERROR" not in result.stdout, f"the recorder's user could not publish: {result.stdout[-1000:]}")

    def events_held(self) -> int:
        """How many events the topic holds."""
        return self.administration().events_held(TOPIC)

    def permissions(self) -> set[tuple[str, str, str]]:
        """Every permission there is: who has it, for what, and to do what."""
        found = set()
        resource = ""
        for line in self.tool("kafka-acls.sh", "--list").splitlines():
            named = re.search(r"resourceType=(\w+), name=([^,]+), patternType=(\w+)", line)
            if named is not None:
                resource = " ".join(named.groups())
            granted = re.search(r"principal=([^,]+), host=\*, operation=(\w+), permissionType=ALLOW", line)
            if granted is not None:
                found.add((granted.group(1), resource, granted.group(2)))
        return found

    def permissions_on_topic(self) -> set[tuple[str, str, str]]:
        """Every permission there is for the recorder's topic."""
        return {permission for permission in self.permissions() if permission[1] == f"TOPIC {TOPIC} LITERAL"}

    def replace_topic(self, partitions: int, *settings: str) -> None:
        """Deletes the topic and its permissions, and creates it as an administrator might have."""
        if self.administration().topic_exists(TOPIC):
            self.tool("kafka-topics.sh", "--delete", "--topic", TOPIC)
            self.tool("kafka-acls.sh", "--remove", "--force", "--topic", TOPIC)
        self.tool("kafka-topics.sh", "--create", "--topic", TOPIC, "--partitions", str(partitions),
                  *[argument for setting in settings for argument in ("--config", setting)])

    def expect_refusal(self, *expected: str) -> None:
        """Deploys, and checks that it is refused, with a message that names the topic and contains each text expected, and nothing is changed."""
        before = self.administration().describe_topic(TOPIC)
        result = self.deploy()
        require(result.returncode != 0, f"the deployment was accepted: {result.stdout[-1000:]}")
        refusal = result.stdout.partition("error: ")[2]
        for text in (TOPIC, *expected):
            require(text in refusal, f"the refusal does not say {text!r}: {refusal or result.stdout[-1000:]}")
        require(refusal.count("\n  - ") == 1, f"the refusal names more than the one thing that is wrong: {refusal}")
        require(self.administration().describe_topic(TOPIC) == before, "the deployment changed the topic")
        require(not self.permissions_on_topic(), "the deployment gave permission to use a topic it refused")


def run_test(test: Callable[[Deployment], None], deployment: Deployment) -> bool:
    """Runs one test and prints how it came out. Returns whether it passed."""
    try:
        test(deployment)
    except (TestFailure, kafka_administration.KafkaError) as failure:
        print(f"FAILED  {test.__name__}: {failure}", flush=True)
        return False
    print(f"passed  {test.__name__}", flush=True)
    return True


def read_command_line(description: str, tests: list[Callable[[Deployment], None]]) -> tuple[Path, list[str]]:
    """Reads the arguments both scripts take, and sets the environment variables that deploy.py needs. Returns the build tree, and the names
    of the tests to run, which are none when every test is wanted."""
    names = [test.__name__ for test in tests]
    parser = argparse.ArgumentParser(description=description, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--kafka", type=Path, required=True, help="directory of an unpacked Kafka release")
    parser.add_argument("--apicurio", type=Path, required=True, help="directory of an unpacked Apicurio Registry release")
    parser.add_argument("--build", type=Path, default=PROJECT_ROOT / "build", help="the build tree (default: build in the project)")
    parser.add_argument("tests", nargs="*", metavar="TEST", help="which tests to run (default: all): " + ", ".join(names))
    arguments = parser.parse_args()
    unknown = set(arguments.tests) - set(names)
    if unknown:
        parser.error(f"there is no test called {', '.join(sorted(unknown))}")
    kafka, apicurio, build = (path.expanduser().resolve() for path in (arguments.kafka, arguments.apicurio, arguments.build))
    if not (kafka / "bin" / "kafka-server-start.sh").is_file():
        parser.error(f"{kafka} is not an unpacked Kafka release")
    if not (apicurio / "quarkus-run.jar").is_file():
        parser.error(f"{apicurio} is not an unpacked Apicurio Registry release")
    if not (build / RECORDER_PROGRAM).is_file():
        parser.error(f"{build / RECORDER_PROGRAM} does not exist: build the project first")
    os.environ.update({kafka_administration.KAFKA_DIRECTORY_VARIABLE: str(kafka), development_schema_registry.APICURIO_DIRECTORY_VARIABLE: str(apicurio),
                       **PASSWORDS})
    # The install directory must hold everything the tests write.
    os.environ.pop("PUBSUB_WAL_ROOT", None)
    return build, arguments.tests


def new_deployment(name: str, build: Path) -> Deployment:
    """A deployment in a directory of its own under tmp, which is emptied first."""
    directory = Path.cwd() / "tmp" / name
    if directory.exists():
        shutil.rmtree(directory)
    return Deployment(directory, build)

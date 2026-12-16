#!/usr/bin/env python3
# Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
# SPDX-License-Identifier: Apache-2.0
"""
kafka_deployment_test.py -- test what a deployment does to a real Kafka.

What it does
------------
It runs scripts/deploy.py, for an environment like the development environment but with the order activity recorder switched on,
into an install directory of its own. That makes and starts a Kafka server. It then checks that:

  - the topic is created with one partition, and the recorder's user may write to it and read it, and may do nothing else;
  - deploying again changes nothing;
  - the deployment is refused, with a message that names the topic and the setting, for each setting that could lose events or stop
    the recorder publishing, whether it was set on the topic or for the whole server; and that it then changes no setting and gives
    no permission;
  - the deployment is refused if Kafka does not accept the administrator's password, or cannot be reached;
  - clearing the WALs empties the topic, and leaves its settings and permissions as they were;
  - the recorder accepts the configuration that was deployed for it, except that the schema's number is missing from it, because
    the deployment does not register schemas.

What it needs
-------------
An unpacked Kafka release and Java 17 or later to run it, openssl, and a finished build. It is not part of the build, because it
needs a Kafka release. It downloads nothing. It takes free ports, so it does not disturb a Kafka already running. It writes only to
tmp/kafka_deployment_test under the directory it is run from, which it empties first. It takes about four minutes.

The exit status is 0 only if every test passed.

Usage:
    ./scripts/kafka_deployment_test.py --kafka ~/kafka_2.13-4.3.1
    ./scripts/kafka_deployment_test.py --kafka ~/kafka_2.13-4.3.1 two_partitions compaction
"""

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
import development_kafka
import kafka_administration
from kafka_client_test import TestFailure, free_ports

PROJECT_ROOT = Path(__file__).resolve().parent.parent
RECORDER_PROGRAM = Path("applications") / "order_activity_recorder" / "order_activity_recorder"
TOPIC = "dev.venue.order_events"
PASSWORDS = {"PUBSUB_KAFKA_ADMINISTRATOR_PASSWORD": 'the "administrator\'s" pass\\word', "PUBSUB_OAR_KAFKA_PASSWORD": "the recorder's password",
             "PUBSUB_OAR_KAFKA_REGISTRY_PASSWORD": "not used"}


def require(condition: bool, what: str) -> None:
    """Fails the test, saying what was expected, unless condition holds."""
    if not condition:
        raise TestFailure(what)


class Deployment:
    """An install directory, the environment file it is deployed from, and the Kafka server of that environment."""

    def __init__(self, directory: Path, build: Path) -> None:
        self.install_dir = directory / "installed"
        self._build = build
        self._environment_file = directory / "environment.toml"
        self._stage_configurations()
        ports = free_ports(2)
        # What to replace in the development environment's file so that Kafka listens at ports that are free.
        self.ports = {"localhost:11310": f"localhost:{ports[0]}", "controller_port = 11311": f"controller_port = {ports[1]}"}
        self.change_environment(self.ports)

    def _stage_configurations(self) -> None:
        """Copies each component's configuration, as scripts/release.py puts them in a release."""
        for source in (PROJECT_ROOT / "applications").rglob("*.toml"):
            destination = self.install_dir / "etc" / source.parent.name / source.name
            destination.parent.mkdir(parents=True, exist_ok=True)
            shutil.copy2(source, destination)

    def change_environment(self, changes: dict[str, str]) -> None:
        """Writes the environment file: the development environment's, with the recorder switched on, the install directory this one, and each
        piece of text in changes replaced by the other."""
        text = (PROJECT_ROOT / "environments" / "dev.toml").read_text(encoding="utf-8")
        for old, new in {"deploy.py does nothing to Kafka, and devenv.py starts neither the recorder nor Kafka.\nenabled = false":
                         "deploy.py sets up Kafka.\nenabled = true",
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
        offsets = [int(self.tool("kafka-get-offsets.sh", "--topic", TOPIC, "--time", time).strip().rsplit(":", 1)[1]) for time in ("earliest", "latest")]
        return offsets[1] - offsets[0]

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
        require(not self.permissions(), "the deployment gave permission to use a topic it refused")

    def recorder_refusal(self) -> str:
        """What the recorder says is wrong with the configuration deployed for it."""
        program = self._build / RECORDER_PROGRAM
        configuration = self.install_dir / "etc" / "order_activity_recorder" / "order_activity_recorder_primary.toml"
        log = self.install_dir / "log" / "recorder.log"
        result = subprocess.run([str(program), str(log), str(configuration), "--trading-day", "20260105"], check=False, timeout=30)
        require(result.returncode != 0, "the recorder ran, although its configuration has no schema number")
        return log.read_text(encoding="utf-8").partition("configuration error: ")[2]


def first_deployment(deployment: Deployment) -> None:
    """The first deployment makes a Kafka server, creates the topic, and stops the server again."""
    result = deployment.deploy()
    require(result.returncode == 0 and f"topic {TOPIC}: created" in result.stdout, f"the deployment failed: {result.stdout[-1500:]}")
    require("stopped Kafka" in result.stdout, "the deployment left Kafka running")


def topic_was_created(deployment: Deployment) -> None:
    """It has one partition, and the recorder has exactly the permissions it needs."""
    require(deployment.administration().describe_topic(TOPIC).partitions == 1, "the topic does not have one partition")
    expected = {("User:oar", f"TOPIC {TOPIC} LITERAL", operation) for operation in ("READ", "WRITE")}
    require(deployment.permissions() == expected, f"the permissions are {deployment.permissions()}")


def deploying_again_changes_nothing(deployment: Deployment) -> None:
    """The topic is the same one, with the same settings and permissions."""
    before = (deployment.tool("kafka-topics.sh", "--describe", "--topic", TOPIC), deployment.permissions())
    result = deployment.deploy()
    require(result.returncode == 0 and f"topic {TOPIC}: already exists" in result.stdout, f"the deployment failed: {result.stdout[-1500:]}")
    require((deployment.tool("kafka-topics.sh", "--describe", "--topic", TOPIC), deployment.permissions()) == before, "the topic changed")


def recorder_accepts_its_configuration(deployment: Deployment) -> None:
    """The recorder finds one thing missing, the number the registry gives its schema, and nothing else."""
    refusal = deployment.recorder_refusal()
    require("external_messaging.kafka.schemas: there is no entry for 'OrderEvent'" in refusal, f"the recorder said: {refusal}")
    require(len(re.findall(r"external_messaging[\w.]*: ", refusal)) == 1, f"the recorder found something else wrong: {refusal}")


def clearing_the_wals_empties_the_topic(deployment: Deployment) -> None:
    """Events the recorder's user has published are gone, and the topic is otherwise the same."""
    deployment.publish_as_recorder("first\nsecond\nthird\n")
    before = (deployment.administration().describe_topic(TOPIC), deployment.permissions())
    require(deployment.events_held() == 3, f"the topic holds {deployment.events_held()} events, not the 3 published")
    devenv.clear_durable_state(deployment.env, deployment.install_dir, fresh_book=False, fresh_wal=True)
    require(deployment.events_held() == 0, f"the topic still holds {deployment.events_held()} events")
    require((deployment.administration().describe_topic(TOPIC), deployment.permissions()) == before, "the topic changed")


def two_partitions(deployment: Deployment) -> None:
    """Events would not stay in order."""
    deployment.replace_topic(2)
    deployment.expect_refusal("2 partitions")


def batch_limit_of_the_topic(deployment: Deployment) -> None:
    """One byte less than the deployment requires."""
    deployment.replace_topic(1, "max.message.bytes=1048587")
    deployment.expect_refusal("max.message.bytes is 1048587", "at least 1048588")


def batch_limit_of_the_server(deployment: Deployment) -> None:
    """The limit in force comes from the server's own setting, and nothing was set on the topic."""
    deployment.replace_topic(1)
    server = ("--alter", "--entity-type", "brokers", "--entity-default")
    deployment.tool("kafka-configs.sh", *server, "--add-config", "message.max.bytes=500000")
    try:
        deployment.expect_refusal("max.message.bytes is 500000")
    finally:
        deployment.tool("kafka-configs.sh", *server, "--delete-config", "message.max.bytes")


def unsafe_choice_of_leader(deployment: Deployment) -> None:
    """A machine that lacks events could take over."""
    deployment.replace_topic(1, "unclean.leader.election.enable=true")
    deployment.expect_refusal("unclean.leader.election.enable is true")


def compaction(deployment: Deployment) -> None:
    """Kafka would keep only the latest event of each key."""
    deployment.replace_topic(1, "cleanup.policy=compact")
    deployment.expect_refusal("cleanup.policy is compact")


def more_copies_required_than_exist(deployment: Deployment) -> None:
    """The topic could accept no event."""
    deployment.replace_topic(1, "min.insync.replicas=2")
    deployment.expect_refusal("min.insync.replicas is 2", "replication factor is 1")


def one_copy_where_there_should_be_more(deployment: Deployment) -> None:
    """The environment does not say that its Kafka is a single machine, so one copy is not enough to confirm an event."""
    deployment.replace_topic(1)
    deployment.change_environment({**deployment.ports, "single_machine = true": "single_machine = false"})
    result = deployment.deploy()
    deployment.change_environment(deployment.ports)
    refusal = result.stdout.partition("error: ")[2]
    require(result.returncode != 0 and TOPIC in refusal and "min.insync.replicas is 1," in refusal, f"the deployment said: {result.stdout[-1000:]}")
    require(not deployment.permissions(), "the deployment gave permission to use a topic it refused")


def topic_put_right(deployment: Deployment) -> None:
    """Once the administrator has corrected a topic, the deployment accepts it and gives the recorder its permissions."""
    deployment.replace_topic(1, "max.message.bytes=1000")
    deployment.expect_refusal("max.message.bytes is 1000")
    deployment.tool("kafka-configs.sh", "--alter", "--topic", TOPIC, "--delete-config", "max.message.bytes")
    result = deployment.deploy()
    require(result.returncode == 0, f"the deployment failed: {result.stdout[-1500:]}")
    require(len(deployment.permissions()) == 2, f"the permissions are {deployment.permissions()}")


def wrong_password(deployment: Deployment) -> None:
    """Kafka refuses the administrator, and the deployment says so."""
    result = deployment.deploy(PUBSUB_KAFKA_ADMINISTRATOR_PASSWORD="wrong")
    require(result.returncode != 0 and "Authentication failed" in result.stdout, f"the deployment said: {result.stdout[-1000:]}")


def unreachable(deployment: Deployment) -> None:
    """With Kafka stopped, and the environment saying that somebody else runs it, the deployment fails and so does clearing the WALs,
    before it removes any."""
    deployment.change_environment({**deployment.ports, "[kafka_server]": "[kafka_server_not_used]"})
    result = deployment.deploy()
    require(result.returncode != 0 and "error: kafka-topics.sh failed" in result.stdout, f"the deployment said: {result.stdout[-1000:]}")
    wal = deployment.install_dir / "var" / "sequencer_primary_wal" / "segment"
    wal.parent.mkdir(parents=True, exist_ok=True)
    wal.touch()
    try:
        devenv.clear_durable_state(deployment.env, deployment.install_dir, fresh_book=False, fresh_wal=True)
    except SystemExit:
        require(wal.exists(), "the WAL was removed although the topic was not emptied")
    else:
        raise TestFailure("clearing the WALs succeeded although the topic could not be emptied")
    finally:
        deployment.change_environment(deployment.ports)


WHILE_KAFKA_RUNS: list[Callable[[Deployment], None]] = [
    topic_was_created, deploying_again_changes_nothing, recorder_accepts_its_configuration, clearing_the_wals_empties_the_topic, two_partitions,
    batch_limit_of_the_topic, batch_limit_of_the_server, unsafe_choice_of_leader, compaction, more_copies_required_than_exist,
    one_copy_where_there_should_be_more, topic_put_right, wrong_password]


def run_test(test: Callable[[Deployment], None], deployment: Deployment) -> bool:
    """Runs one test and prints how it came out. Returns whether it passed."""
    try:
        test(deployment)
    except (TestFailure, kafka_administration.KafkaError) as failure:
        print(f"FAILED  {test.__name__}: {failure}", flush=True)
        return False
    print(f"passed  {test.__name__}", flush=True)
    return True


def run_tests(build: Path, names: list[str]) -> int:
    """Runs the tests named, or every test if none is, after the first deployment, which all of them need. Returns how many failed."""
    directory = Path.cwd() / "tmp" / "kafka_deployment_test"
    if directory.exists():
        shutil.rmtree(directory)
    deployment = Deployment(directory, build)
    # The first deployment makes the server, and starts and stops it. The tests after it share one that is left running.
    if not run_test(first_deployment, deployment):
        return 1
    with development_kafka.running(deployment.env, deployment.install_dir, deployment.install_dir / "run"):
        results = [run_test(test, deployment) for test in WHILE_KAFKA_RUNS if not names or test.__name__ in names]
    if not names or unreachable.__name__ in names:
        results.append(run_test(unreachable, deployment))
    failures = results.count(False)
    print(f"{len(results) + 1 - failures} of {len(results) + 1} tests passed")
    return failures


def main() -> int:
    """Reads the command line and runs the tests."""
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--kafka", type=Path, required=True, help="directory of an unpacked Kafka release")
    parser.add_argument("--build", type=Path, default=PROJECT_ROOT / "build", help="the build tree (default: build in the project)")
    parser.add_argument("tests", nargs="*", metavar="TEST", help="which tests to run (default: all): " +
                        ", ".join(test.__name__ for test in [*WHILE_KAFKA_RUNS, unreachable]))
    arguments = parser.parse_args()
    unknown = set(arguments.tests) - {test.__name__ for test in [*WHILE_KAFKA_RUNS, unreachable]}
    if unknown:
        parser.error(f"there is no test called {', '.join(sorted(unknown))}")
    kafka = arguments.kafka.expanduser().resolve()
    build = arguments.build.resolve()
    if not (kafka / "bin" / "kafka-server-start.sh").is_file():
        parser.error(f"{kafka} is not an unpacked Kafka release")
    if not (build / RECORDER_PROGRAM).is_file():
        parser.error(f"{build / RECORDER_PROGRAM} does not exist: build the project first")
    os.environ.update({kafka_administration.KAFKA_DIRECTORY_VARIABLE: str(kafka), **PASSWORDS})
    # The install directory must hold everything the tests write.
    os.environ.pop("PUBSUB_WAL_ROOT", None)
    return 1 if run_tests(build, arguments.tests) else 0


if __name__ == "__main__":
    sys.exit(main())

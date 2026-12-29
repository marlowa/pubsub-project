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
  - clearing the WALs empties the topic, and leaves its settings and permissions as they were.

What a deployment does to the schema registry is tested by scripts/schema_registry_test.py.

What it needs
-------------
An unpacked Kafka release and an unpacked Apicurio Registry release, Java 21 to run them, Apache httpd, openssl, and a finished build.
It is not part of the build, because it needs those releases. It downloads nothing. It takes free ports, so it does not disturb a Kafka
already running. It writes only to tmp/kafka_deployment_test under the directory it is run from, which it empties first. It takes
about four minutes.

The exit status is 0 only if every test passed.

Usage:
    ./scripts/kafka_deployment_test.py --kafka ~/kafka_2.13-4.3.2 --apicurio ~/apicurio-registry-app-3.4.0
    ./scripts/kafka_deployment_test.py --kafka ~/kafka_2.13-4.3.2 --apicurio ~/apicurio-registry-app-3.4.0 two_partitions compaction
"""

from __future__ import annotations

import sys
from collections.abc import Callable
from pathlib import Path

import devenv
import development_kafka
import development_schema_registry
from deployment_under_test import TOPIC, Deployment, new_deployment, read_command_line, require, run_test
from kafka_client_test import TestFailure

CHECKER = "oar_output_checker"
DEAD_LETTER_TOPIC = f"{TOPIC}.{CHECKER}.dead_letter"
# A day that has ended may be published again to the recovery topic, so the recorder uses that as it uses the topic itself.
RECORDER_PERMISSIONS = {("User:oar", f"TOPIC {topic} LITERAL", operation) for topic in (TOPIC, f"recovery.{TOPIC}") for operation in ("READ", "WRITE")}
CHECKER_PERMISSIONS = {(f"User:{CHECKER}", f"TOPIC {TOPIC} LITERAL", "READ"), (f"User:{CHECKER}", f"TOPIC {DEAD_LETTER_TOPIC} LITERAL", "WRITE"),
                       (f"User:{CHECKER}", f"GROUP {CHECKER} LITERAL", "READ")}
VIEWER_PERMISSIONS = {("User:oar_order_viewer", f"TOPIC {TOPIC} LITERAL", "READ")}
# What the schema registry needs, and why, is in docs/operations/schema_registry.md.
REGISTRY_OPERATIONS = {
    "TOPIC kafkasql-journal LITERAL": ("CREATE", "DESCRIBE", "DESCRIBE_CONFIGS", "READ", "WRITE"),
    "TOPIC kafkasql-snapshots LITERAL": ("CREATE", "DESCRIBE", "DESCRIBE_CONFIGS", "READ", "WRITE"),
    "TOPIC registry-events LITERAL": ("CREATE", "DESCRIBE", "DESCRIBE_CONFIGS", "WRITE"),
    "GROUP apicurio- PREFIXED": ("READ", "DESCRIBE"),
}
REGISTRY_PERMISSIONS = {("User:schema_registry", resource, operation) for resource, operations in REGISTRY_OPERATIONS.items() for operation in operations}
ALL_PERMISSIONS = RECORDER_PERMISSIONS | CHECKER_PERMISSIONS | VIEWER_PERMISSIONS | REGISTRY_PERMISSIONS


def first_deployment(deployment: Deployment) -> None:
    """The first deployment makes a Kafka server, creates the topic, and stops the server again."""
    result = deployment.deploy()
    require(result.returncode == 0 and f"topic {TOPIC}: created" in result.stdout, f"the deployment failed: {result.stdout[-1500:]}")
    require("stopped kafka" in result.stdout, "the deployment left Kafka running")


def topic_was_created(deployment: Deployment) -> None:
    """It has one partition, and so has the topic for events the checker cannot process. The recorder, the checker, the order
    viewer and the schema registry have exactly the permissions they need."""
    require(deployment.administration().describe_topic(TOPIC).partitions == 1, "the topic does not have one partition")
    require(deployment.administration().describe_topic(DEAD_LETTER_TOPIC).partitions == 1, "the topic for events set aside does not have one partition")
    require(deployment.permissions() == ALL_PERMISSIONS, f"the permissions are {deployment.permissions()}")


def deploying_again_changes_nothing(deployment: Deployment) -> None:
    """The topic is the same one, with the same settings and permissions."""
    before = (deployment.tool("kafka-topics.sh", "--describe", "--topic", TOPIC), deployment.permissions())
    result = deployment.deploy()
    require(result.returncode == 0 and f"topic {TOPIC}: already exists" in result.stdout, f"the deployment failed: {result.stdout[-1500:]}")
    require((deployment.tool("kafka-topics.sh", "--describe", "--topic", TOPIC), deployment.permissions()) == before, "the topic changed")


def clearing_the_wals_empties_the_topic(deployment: Deployment) -> None:
    """Events the recorder's user has published are gone, and the topic is otherwise the same."""
    deployment.publish_as_recorder("first\nsecond\nthird\n")
    deployment.tool("kafka-consumer-groups.sh", "--group", CHECKER, "--topic", f"{TOPIC}:0", "--reset-offsets", "--to-latest", "--execute")
    require(CHECKER in deployment.tool("kafka-consumer-groups.sh", "--list").split(), "the checker's position was not saved")
    before = (deployment.administration().describe_topic(TOPIC), deployment.permissions())
    require(deployment.events_held() == 3, f"the topic holds {deployment.events_held()} events, not the 3 published")
    devenv.clear_durable_state(deployment.env, deployment.install_dir, fresh_book=False, fresh_wal=True)
    require(deployment.events_held() == 0, f"the topic still holds {deployment.events_held()} events")
    require(CHECKER not in deployment.tool("kafka-consumer-groups.sh", "--list").split(), "the checker's position was not deleted")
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
    require(not deployment.permissions_on_topic(), "the deployment gave permission to use a topic it refused")


def topic_put_right(deployment: Deployment) -> None:
    """Once the administrator has corrected a topic, the deployment accepts it and gives the recorder its permissions."""
    deployment.replace_topic(1, "max.message.bytes=1000")
    deployment.expect_refusal("max.message.bytes is 1000")
    deployment.tool("kafka-configs.sh", "--alter", "--topic", TOPIC, "--delete-config", "max.message.bytes")
    result = deployment.deploy()
    require(result.returncode == 0, f"the deployment failed: {result.stdout[-1500:]}")
    require(deployment.permissions() == ALL_PERMISSIONS, f"the permissions are {deployment.permissions()}")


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
    topic_was_created, deploying_again_changes_nothing, clearing_the_wals_empties_the_topic, two_partitions,
    batch_limit_of_the_topic, batch_limit_of_the_server, unsafe_choice_of_leader, compaction, more_copies_required_than_exist,
    one_copy_where_there_should_be_more, topic_put_right, wrong_password]


def run_tests(build: Path, names: list[str]) -> int:
    """Runs the tests named, or every test if none is, after the first deployment, which all of them need. Returns how many failed."""
    deployment = new_deployment("kafka_deployment_test", build)
    # The first deployment makes Kafka and the schema registry, and starts and stops them. The tests after it share those left running.
    if not run_test(first_deployment, deployment):
        return 1
    run_dir = deployment.install_dir / "run"
    with development_kafka.running(deployment.env, deployment.install_dir, run_dir), \
         development_schema_registry.running(deployment.env, deployment.install_dir, run_dir):
        results = [run_test(test, deployment) for test in WHILE_KAFKA_RUNS if not names or test.__name__ in names]
    if not names or unreachable.__name__ in names:
        results.append(run_test(unreachable, deployment))
    failures = results.count(False)
    print(f"{len(results) + 1 - failures} of {len(results) + 1} tests passed")
    return failures


def main() -> int:
    """Reads the command line and runs the tests."""
    build, names = read_command_line(__doc__, [*WHILE_KAFKA_RUNS, unreachable])
    return 1 if run_tests(build, names) else 0


if __name__ == "__main__":
    sys.exit(main())

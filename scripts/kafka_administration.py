# Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
# SPDX-License-Identifier: Apache-2.0
"""What the venue's scripts do to Kafka on behalf of the programs that publish to it (docs/pubsub/oar_external_stream.md, section 10.5).

scripts/deploy.py calls set_up_topics(). For each topic a deployed program publishes to, it creates the topic if it is missing, refuses
one whose settings could lose events or stop the program publishing, and gives the program permission to write to it and read it.
scripts/devenv.py calls empty_topics() when it clears the WALs, because the sequence numbers then start again at 1 (section 12.1).

Both use the command-line tools of a Kafka release, which the environment variable PUBSUB_KAFKA_DIRECTORY names. The tools need
Java 17 or later."""

from __future__ import annotations

import dataclasses
import json
import os
import re
import subprocess
from pathlib import Path

import environment_components
from toml_parser import read_toml

KAFKA_DIRECTORY_VARIABLE = "PUBSUB_KAFKA_DIRECTORY"
# The password reaches Kafka's tools in this environment variable, so that it is neither in a file nor in a command line, which any user
# of the machine could read.
_TOOL_PASSWORD_VARIABLE = "PUBSUB_KAFKA_TOOL_PASSWORD"

# The order activity recorder's batches are up to 1,000,000 bytes (batch.size in KafkaProperties.cpp). This is Kafka's own default
# limit, and leaves room above them.
SMALLEST_BATCH_LIMIT = 1_048_588


class KafkaError(Exception):
    """Something Kafka or one of its tools refused to do, or a topic that must not be used as it is. The text is for the operator."""


@dataclasses.dataclass(frozen=True)
class Topic:
    """A topic as Kafka describes it. settings holds every setting in force for it, wherever each was set."""
    name: str
    partitions: int
    copies: int
    settings: dict[str, str]


@dataclasses.dataclass(frozen=True)
class Publisher:
    """A program that publishes to Kafka: the component it is deployed as, the user it connects as, the environment variable it takes that
    user's password from, its deployed configuration, what comes before each topic's declared name in its full name, the full names of its
    topics, and the full name of each topic it publishes a day that has ended to again, with the topic whose events that one copies."""
    component: str
    username: str
    password_environment_variable: str
    config_file: Path
    topic_prefix: str
    topics: list[str]
    replay_topics: dict[str, str] = dataclasses.field(default_factory=dict)


@dataclasses.dataclass(frozen=True)
class Consumer:
    """A program that reads events from Kafka: the user it connects as, the environment variable it takes that user's password from, the
    user it connects to the schema registry as, with that one's password variable, the name Kafka keeps its position under, or None if it
    saves no position, and the full names of its topics."""
    username: str
    password_environment_variable: str
    registry_username: str
    registry_password_environment_variable: str
    name: str | None
    topics: list[str]

    def dead_letter_topics(self) -> list[str]:
        """The topic beside each of its topics that it copies events to when it cannot process them. One that saves no position has none."""
        return [f"{topic}.{self.name}.dead_letter" for topic in self.topics if self.name is not None]


# The topics Apicurio keeps its data in and announces its changes on, and the start of the name of each consumer group it reads them
# through. These are Apicurio's own defaults, which the venue does not change.
SCHEMA_REGISTRY_TOPICS = ("kafkasql-journal", "kafkasql-snapshots", "registry-events")
SCHEMA_REGISTRY_GROUP_PREFIX = "apicurio-"


def kafka_directory() -> Path:
    """The unpacked Kafka release whose tools are used."""
    configured = os.environ.get(KAFKA_DIRECTORY_VARIABLE, "")
    directory = Path(configured).expanduser()
    if not configured or not (directory / "bin" / "kafka-topics.sh").is_file():
        raise KafkaError(f"the environment variable {KAFKA_DIRECTORY_VARIABLE} must name the directory of an unpacked Kafka release, "
                         f"whose tools are needed to set up its topics. It is {configured or 'not set'}")
    return directory


def tool_environment(log_directory: Path) -> dict[str, str]:
    """The environment to run Kafka and its tools in, so that what they log goes under a directory."""
    return {**os.environ, "LOG_DIR": str(log_directory), "KAFKA_HEAP_OPTS": "-Xmx512m"}


def run_tool(kafka: Path, environment: dict[str, str], script: str, *arguments: str) -> str:
    """Runs one of Kafka's own command-line tools and returns what it printed."""
    try:
        result = subprocess.run([str(kafka / "bin" / script), *arguments], env=environment, text=True,
                                stdout=subprocess.PIPE, stderr=subprocess.STDOUT, check=False, timeout=120)
    except subprocess.TimeoutExpired as expired:
        raise KafkaError(f"{script} did not finish within 120 seconds") from expired
    if result.returncode != 0:
        raise KafkaError(f"{script} failed: {result.stdout.strip()[-1500:]}")
    return result.stdout


def required_password(env: dict, variable: str) -> str:
    """The password for a server the development environment runs, from where environment_components.password() finds it."""
    password = environment_components.password(env, variable)
    if password is None:
        raise KafkaError(f"the environment variable {variable} must hold a password for a server of the development environment, or "
                         "[development_passwords] must give one")
    return password


def password_for_login(password: str) -> str:
    """A password as login()'s environment variable must hold it. Kafka puts the variable's value between quotation marks, where a backslash
    changes the meaning of the character after it."""
    return password.replace("\\", "\\\\").replace('"', '\\"')


def login(username: str, password_variable: str) -> str:
    """Kafka's setting for logging on with a user name and a password that Kafka is to read from an environment variable, which
    holds what password_for_login() returns."""
    return f'org.apache.kafka.common.security.scram.ScramLoginModule required username="{username}" password="${{env:{password_variable}}}";'


# Lets a value in a file of Kafka's settings name an environment variable, as login() does.
READ_ENVIRONMENT_VARIABLES = {
    "config.providers": "env",
    "config.providers.env.class": "org.apache.kafka.common.config.provider.EnvVarConfigProvider",
}


def write_settings(file: Path, settings: dict[str, str]) -> None:
    """Writes a file of Kafka's settings."""
    file.parent.mkdir(parents=True, exist_ok=True)
    file.write_text("".join(f"{name}={value}\n" for name, value in settings.items()), encoding="utf-8")


class KafkaAdministration:
    """Kafka, as its administrator's user sees it."""

    def __init__(self, env: dict, install_dir: Path) -> None:
        """The environment file says where Kafka is, in [oar.kafka], and which user may administer it, in [kafka_administrator]."""
        self._kafka = kafka_directory()
        administrator = env["kafka_administrator"]
        variable = administrator["password_environment_variable"]
        password = environment_components.password(env, variable)
        if password is None:
            raise KafkaError(f"the environment variable {variable} must hold the password of Kafka's user {administrator['username']}")
        self._servers = ",".join(env["oar"]["kafka"]["bootstrap_servers"])
        self._settings_file = install_dir / "run" / "kafka_administrator.properties"
        self._environment = {
            **tool_environment(install_dir / "log" / "kafka_tools"),
            _TOOL_PASSWORD_VARIABLE: password_for_login(password),
        }
        write_settings(self._settings_file, {
            "security.protocol": "SASL_SSL",
            "sasl.mechanism": "SCRAM-SHA-512",
            "sasl.jaas.config": login(administrator["username"], _TOOL_PASSWORD_VARIABLE),
            "ssl.truststore.type": "PEM",
            "ssl.truststore.location": str(install_dir / env["oar"]["kafka"]["trusted_certificates_file"]),
            # Without these, a tool goes on trying for a minute when Kafka cannot be reached.
            "default.api.timeout.ms": "20000",
            "request.timeout.ms": "10000",
            **READ_ENVIRONMENT_VARIABLES,
        })

    def check_connection(self) -> None:
        """Raises KafkaError unless Kafka answers, and accepts the administrator's password."""
        self._tool("kafka-broker-api-versions.sh")

    def topic_exists(self, name: str) -> bool:
        """Whether there is a topic of this name."""
        return name in self._tool("kafka-topics.sh", "--list").split()

    def create_topic(self, name: str) -> None:
        """Creates a topic with one partition. Everything else about it is as the brokers' defaults say, which their administrator sets."""
        self._tool("kafka-topics.sh", "--create", "--topic", name, "--partitions", "1")

    def describe_topic(self, name: str) -> Topic:
        """A topic's partitions, copies and settings."""
        description = self._tool("kafka-topics.sh", "--describe", "--topic", name)
        counts = re.search(r"PartitionCount:\s*(\d+)\s+ReplicationFactor:\s*(\d+)", description)
        settings = self._tool("kafka-configs.sh", "--describe", "--all", "--entity-type", "topics", "--entity-name", name)
        found = dict(re.findall(r"^\s*([a-z][a-z.]+)=(.*?) sensitive=", settings, re.MULTILINE))
        if counts is None or not found:
            raise KafkaError(f"Kafka's description of topic {name} could not be understood: {description.strip()[-500:]}")
        return Topic(name, int(counts.group(1)), int(counts.group(2)), found)

    def allow_publishing(self, username: str, topic: str) -> None:
        """Lets a user write to a topic, and read it, which a publisher does to find the last event it stored. Doing it again changes
        nothing."""
        self._tool("kafka-acls.sh", "--add", "--allow-principal", f"User:{username}", "--operation", "Write", "--operation", "Read", "--topic", topic)

    def allow_schema_registry(self, username: str) -> None:
        """Gives Apicurio's user the permissions it needs and no others: its three topics, and every consumer group named with its prefix,
        because it reads its topics back through a new group with a random name each time it starts. docs/operations/schema_registry.md
        says what each is for, and how the list was found. Doing it again changes nothing."""
        principal = ("--add", "--allow-principal", f"User:{username}")
        for topic in SCHEMA_REGISTRY_TOPICS:
            self._tool("kafka-acls.sh", *principal, "--operation", "Create", "--operation", "Describe", "--operation", "DescribeConfigs", "--topic", topic)
        for topic in ("kafkasql-journal", "kafkasql-snapshots"):
            self._tool("kafka-acls.sh", *principal, "--operation", "Read", "--operation", "Write", "--topic", topic)
        self._tool("kafka-acls.sh", *principal, "--operation", "Write", "--topic", "registry-events")
        self._tool("kafka-acls.sh", *principal, "--operation", "Read", "--operation", "Describe", "--group", SCHEMA_REGISTRY_GROUP_PREFIX,
                   "--resource-pattern-type", "prefixed")

    def allow_consuming(self, consumer: Consumer) -> None:
        """Lets a consumer read its topics and, if it saves its position, do that and write to its topics for events it cannot process. Doing
        it again changes nothing."""
        principal = ("--add", "--allow-principal", f"User:{consumer.username}")
        for topic in consumer.topics:
            self._tool("kafka-acls.sh", *principal, "--operation", "Read", "--topic", topic)
        for topic in consumer.dead_letter_topics():
            self._tool("kafka-acls.sh", *principal, "--operation", "Write", "--topic", topic)
        if consumer.name is not None:
            self._tool("kafka-acls.sh", *principal, "--operation", "Read", "--group", consumer.name)

    def events_held(self, topic: str) -> int:
        """How many events a topic of one partition holds."""
        return self.next_offset(topic) - self.first_offset(topic)

    def first_offset(self, topic: str) -> int:
        """The offset of the first event a topic of one partition holds, or, if it holds none, the offset the next event will have."""
        return self._offset(topic, "earliest")

    def next_offset(self, topic: str) -> int:
        """The offset the next event published to a topic of one partition will have."""
        return self._offset(topic, "latest")

    def _offset(self, topic: str, time: str) -> int:
        return int(self._tool("kafka-get-offsets.sh", "--topic", topic, "--time", time).strip().rsplit(":", 1)[1])

    def forget_position(self, consumer: Consumer) -> None:
        """Deletes what Kafka remembers of how far a consumer has read, if it remembers anything. The consumer must not be running."""
        if consumer.name is not None and consumer.name in self._tool("kafka-consumer-groups.sh", "--list").split():
            self._tool("kafka-consumer-groups.sh", "--delete", "--group", consumer.name)

    def empty_topic(self, name: str) -> None:
        """Deletes every event in a topic. The topic itself stays, with its settings and permissions."""
        request = self._settings_file.with_name("kafka_delete_records.json")
        request.write_text(json.dumps({"partitions": [{"topic": name, "partition": 0, "offset": -1}], "version": 1}), encoding="utf-8")
        answer = self._tool("kafka-delete-records.sh", "--offset-json-file", str(request))
        if re.search(r"low_watermark:\s*\d+", answer) is None:
            raise KafkaError(f"topic {name} could not be emptied: {answer.strip()[-500:]}")

    def _tool(self, script: str, *arguments: str) -> str:
        return run_tool(self._kafka, self._environment, script, "--bootstrap-server", self._servers, "--command-config", str(self._settings_file), *arguments)


def problems_with(topic: Topic, single_machine: bool) -> list[str]:
    """Everything about a topic that could lose events or put them out of order, or stop a program publishing to it. Each says what the
    topic's administrator must change. A Kafka of a single machine, which only a development environment may have, can keep only one
    copy of each event, so there one copy is enough."""
    problems = []
    if topic.partitions != 1:
        problems.append(f"it has {topic.partitions} partitions, and must have one, because Kafka keeps events in order only within a partition. The "
                        "number cannot be reduced: the topic must be deleted, once nothing needs its events, and the deployment run again")
    confirming = int(topic.settings["min.insync.replicas"])
    if not single_machine:
        if confirming < 2:
            problems.append(f"min.insync.replicas is {confirming}, so Kafka would confirm an event that only one machine holds, and lose it if that "
                            "machine failed. It must be at least 2")
        if topic.copies <= confirming:
            problems.append(f"its replication factor is {topic.copies} and min.insync.replicas is {confirming}, so the failure of one machine would "
                            "stop it accepting events. The replication factor must be the larger")
    elif topic.copies < confirming:
        problems.append(f"its replication factor is {topic.copies} and min.insync.replicas is {confirming}, so it can accept no event. "
                        "min.insync.replicas must be no larger than the replication factor")
    if topic.settings["unclean.leader.election.enable"] != "false":
        problems.append("unclean.leader.election.enable is true, so a machine that lacks confirmed events could take over, and they would be lost. "
                        "It must be false")
    if topic.settings["cleanup.policy"] != "delete":
        problems.append(f"cleanup.policy is {topic.settings['cleanup.policy']}, so Kafka would remove every event but the latest for each key. "
                        "It must be delete")
    batch_limit = int(topic.settings["max.message.bytes"])
    if batch_limit < SMALLEST_BATCH_LIMIT:
        problems.append(f"max.message.bytes is {batch_limit}, so Kafka would refuse a large batch of events however often it was sent, and publishing "
                        f"would stop. It must be at least {SMALLEST_BATCH_LIMIT}")
    return problems


def publishers(env: dict, install_dir: Path) -> list[Publisher]:
    """The programs the environment runs that publish to Kafka, from their deployed configurations."""
    found = []
    for name, component in env.get("components", {}).items():
        if "binary" not in component or not environment_components.is_switched_on(env, name):
            continue
        config_file = install_dir / component["config"]
        messaging = read_toml(config_file).get("external_messaging", {}) if config_file.is_file() else {}
        if messaging.get("system") != "kafka" or not messaging.get("producer_topics"):
            continue
        connection = messaging["kafka"]
        if connection["authentication"] != "scram_sha_512":
            raise KafkaError(f"{config_file}: the deployment can give permissions only to a program that connects with a user name and password, and "
                             f"authentication is {connection['authentication']}")
        topics = [connection["topic_prefix"] + topic for topic in messaging["producer_topics"]]
        found.append(Publisher(name, connection["username"], connection["password_environment_variable"], config_file, connection["topic_prefix"],
                               topics, {prefix + topic: topic for prefix in replay_topic_prefixes(env) for topic in topics}))
    return found


# The prefix of the topic to which a trading day that has ended is published again, to complete its record when the day ended with it
# incomplete (docs/pubsub/oar_external_stream.md, section 13.8).
RECOVERY_TOPIC_PREFIX = "recovery."


def replay_topic_prefixes(env: dict) -> list[str]:
    """The prefixes of the topics to which a day that has ended may be published again: recovery., and any that the environment file lists
    in [external_messaging] kafka_investigation_topic_prefixes, for investigating a problem in a development environment. Raises
    KafkaError for a prefix Kafka would not accept in a topic's name."""
    listed = env.get("external_messaging", {}).get("kafka_investigation_topic_prefixes", [])
    for prefix in listed:
        if not isinstance(prefix, str) or not re.fullmatch(r"[A-Za-z0-9_-][A-Za-z0-9._-]*\.", prefix):
            raise KafkaError(f"[external_messaging] kafka_investigation_topic_prefixes: {prefix!r} cannot begin a topic's name. A prefix is "
                             "letters, digits, '.', '_' and '-', and ends with a '.'")
    return list(dict.fromkeys([RECOVERY_TOPIC_PREFIX, *listed]))


def consumers(env: dict, install_dir: Path) -> list[Consumer]:
    """The programs of the environment that read events from Kafka, from their deployed configurations: the order event checker
    and the order viewer, if it has them, and only where the environment runs the order activity recorder."""
    if not env.get("oar", {}).get("enabled", False):
        return []
    programs = (env.get("order_event_checker"), env["components"].get("order_viewer"))
    return [consumer_from_configuration(install_dir / settings["config"]) for settings in programs if settings is not None]


def consumer_from_configuration(config_file: Path) -> Consumer:
    """The consumer that a deployed configuration describes."""
    messaging = read_toml(config_file)["external_messaging"]
    connection = messaging["kafka"]
    registry = connection["registry"]
    return Consumer(connection["username"], connection["password_environment_variable"], registry["username"], registry["password_environment_variable"],
                    messaging.get("consumer_name"), [connection["topic_prefix"] + topic for topic in messaging["consumer_topics"]])


def _prepare_topic(administration: KafkaAdministration, env: dict, name: str) -> None:
    """Creates a topic if it is missing, and checks its settings."""
    if administration.topic_exists(name):
        print(f"  topic {name}: already exists")
    else:
        administration.create_topic(name)
        print(f"  topic {name}: created")
    problems = problems_with(administration.describe_topic(name), env["kafka_administrator"].get("single_machine", False))
    if problems:
        raise KafkaError(f"topic {name} must not be used as it is:\n" + "\n".join(f"  - {problem}." for problem in problems) +
                         "\nThe deployment has not changed these settings. Kafka's administrator must put this right, and the venue be deployed again")


def set_up_topics(env: dict, install_dir: Path) -> None:
    """Creates each topic that a program of the environment publishes to, if it is missing, checks its settings and gives the program its
    permissions. Then it does the same for each consumer's topics for events it cannot process, and gives the consumer its permissions.
    Raises KafkaError, naming the topic and each setting that is wrong, before it gives permission to use such a topic."""
    administration = KafkaAdministration(env, install_dir)
    for publisher in publishers(env, install_dir):
        for name in publisher.topics:
            _prepare_topic(administration, env, name)
            administration.allow_publishing(publisher.username, name)
            print(f"  topic {name}: its settings are right, and {publisher.component} may write to it and read it, as user {publisher.username}")
        # Made now, so that publishing a day again when it is found incomplete needs nothing from Kafka's administrator on that day.
        for name, everyday in publisher.replay_topics.items():
            _prepare_topic(administration, env, name)
            administration.allow_publishing(publisher.username, name)
            print(f"  topic {name}, for publishing a day of {everyday} again: its settings are right, and {publisher.component} may write to "
                  "it and read it")
    for consumer in consumers(env, install_dir):
        for name in consumer.dead_letter_topics():
            _prepare_topic(administration, env, name)
        administration.allow_consuming(consumer)
        print(f"  user {consumer.username} may read {', '.join(consumer.topics)}")


def empty_topics(env: dict, install_dir: Path) -> None:
    """Deletes every event in each topic that a program of the environment publishes to, and in each consumer's topics for events it could
    not process. Each consumer's position is deleted too, because it holds the sequence number of the last event read, and a consumer that
    kept it would take new events with lower numbers for repeats."""
    administration = KafkaAdministration(env, install_dir)
    readers = consumers(env, install_dir)
    # Two instances of one program publish to the same topic, which is emptied once.
    for name in dict.fromkeys([topic for publisher in publishers(env, install_dir) for topic in [*publisher.topics, *publisher.replay_topics]] +
                              [topic for consumer in readers for topic in consumer.dead_letter_topics()]):
        if administration.topic_exists(name):
            administration.empty_topic(name)
            print(f"  emptied {name}")
        else:
            print(f"  {name} (absent already)")
    for consumer in readers:
        if consumer.name is not None:
            administration.forget_position(consumer)
            print(f"  deleted the position of {consumer.name}")

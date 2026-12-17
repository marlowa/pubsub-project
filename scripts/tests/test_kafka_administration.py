# Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
# SPDX-License-Identifier: Apache-2.0
"""Tests for the parts of setting up Kafka that need no Kafka. scripts/kafka_deployment_test.py tests the rest with a real one."""

import dataclasses
import string
from pathlib import Path

import pytest

import deploy
import devenv
import environment_components
import kafka_administration
from kafka_administration import Topic

ENVIRONMENTS = Path(__file__).resolve().parent.parent.parent / "environments"
RECORDER = "order_activity_recorder_primary"
SECOND_RECORDER = "order_activity_recorder_secondary"

PRODUCTION_TOPIC = Topic("prod.venue.order_events", 1, 3, {"min.insync.replicas": "2", "unclean.leader.election.enable": "false",
                                                           "cleanup.policy": "delete", "max.message.bytes": "1048588"})
DEVELOPMENT_TOPIC = dataclasses.replace(PRODUCTION_TOPIC, copies=1, settings={**PRODUCTION_TOPIC.settings, "min.insync.replicas": "1"})


def environment_with_recorder(enabled):
    """The development environment, with the order activity recorder switched on or off."""
    environment = deploy.load_env(ENVIRONMENTS / "dev.toml")
    environment["oar"]["enabled"] = enabled
    return environment


def test_the_topic_production_needs_is_accepted():
    """One partition, three copies of which two confirm an event, and Kafka's default batch limit: nothing is wrong."""
    assert not kafka_administration.problems_with(PRODUCTION_TOPIC, single_machine=False)


def test_one_copy_is_accepted_only_of_a_single_machine():
    """A development environment has one machine, so one copy of each event is all it can keep. Anywhere else that could lose events."""
    assert not kafka_administration.problems_with(DEVELOPMENT_TOPIC, single_machine=True)
    assert any("min.insync.replicas is 1," in problem for problem in kafka_administration.problems_with(DEVELOPMENT_TOPIC, single_machine=False))


@pytest.mark.parametrize("setting, value", [("min.insync.replicas", "1"), ("min.insync.replicas", "3"), ("unclean.leader.election.enable", "true"),
                                            ("cleanup.policy", "compact"), ("cleanup.policy", "compact,delete"), ("max.message.bytes", "1048587")])
def test_a_setting_that_could_lose_events_or_stop_publishing_is_a_problem(setting, value):
    """Each is refused by itself, with a message that names the setting."""
    topic = dataclasses.replace(PRODUCTION_TOPIC, settings={**PRODUCTION_TOPIC.settings, setting: value})
    problems = kafka_administration.problems_with(topic, single_machine=False)
    assert len(problems) == 1 and setting in problems[0]


def test_any_number_of_partitions_but_one_is_a_problem():
    """With more than one partition, events would not stay in order."""
    problems = kafka_administration.problems_with(dataclasses.replace(PRODUCTION_TOPIC, partitions=2), single_machine=False)
    assert len(problems) == 1 and "2 partitions" in problems[0]


def test_a_single_machine_cannot_be_asked_for_two_copies():
    """It could accept no event at all."""
    topic = dataclasses.replace(PRODUCTION_TOPIC, copies=1)
    problems = kafka_administration.problems_with(topic, single_machine=True)
    assert len(problems) == 1 and "it can accept no event" in problems[0]


def test_every_problem_is_reported_at_once():
    """The administrator is told everything that is wrong, not one thing for each deployment."""
    topic = Topic("t", 2, 1, {"min.insync.replicas": "1", "unclean.leader.election.enable": "true", "cleanup.policy": "compact", "max.message.bytes": "10"})
    assert len(kafka_administration.problems_with(topic, single_machine=False)) == 6


def test_the_recorder_and_its_servers_are_started_only_when_the_recorder_is_switched_on():
    """None is in the order of starting while [oar] enabled is false. When it is true, the recorder is started after
    the servers, and the order viewer after the recorder."""
    started = ["kafka", "schema_registry", "schema_registry_web_server", RECORDER, SECOND_RECORDER, "order_viewer"]
    switched_off = devenv.startup_order(environment_with_recorder(False), ha_enabled=True)
    assert not set(started) & set(switched_off)
    switched_on = devenv.startup_order(environment_with_recorder(True), ha_enabled=True)
    assert [name for name in switched_on if name in started] == started
    assert [name for name in switched_on if name not in started] == switched_off


def test_with_high_availability_off_only_the_first_recorder_is_started():
    """A second instance of any component runs only with high availability on."""
    started = devenv.startup_order(environment_with_recorder(True), ha_enabled=False)
    assert RECORDER in started and SECOND_RECORDER not in started


def test_the_two_recorders_connect_to_each_other_and_to_the_same_arbiters():
    """Each one's address for the other is where the other listens. Both publish as the same user, and have a metrics port of their own."""
    environment = environment_with_recorder(True)
    first, second = environment[RECORDER], environment[SECOND_RECORDER]
    for one, other in ((first, second), (second, first)):
        assert (one["ha_peer_host"], one["ha_peer_port"]) == (other["ha_peer_listen_host"], other["ha_peer_listen_port"])
    assert first["ha_peer_listen_port"] != second["ha_peer_listen_port"] and first["metrics_listen_port"] != second["metrics_listen_port"]
    for which in ("primary", "secondary"):
        assert first[f"ha_arbiter_{which}_port"] == second[f"ha_arbiter_{which}_port"] == environment[f"arbiter_{which}"]["network_listen_port"]
    assert environment["components"][RECORDER]["passwords"] == environment["components"][SECOND_RECORDER]["passwords"]


def test_the_development_environment_runs_the_recorder():
    """The development environment runs the recorder, so that every venue started by devenv.py publishes its orders to Kafka."""
    assert deploy.load_env(ENVIRONMENTS / "dev.toml")["oar"]["enabled"] is True


def test_a_component_is_given_the_password_the_environment_holds_unless_one_is_set_already(monkeypatch, tmp_path):
    """[development_passwords] is used only for a variable that is not set."""
    environment = environment_with_recorder(True)
    monkeypatch.delenv("PUBSUB_OAR_KAFKA_PASSWORD", raising=False)
    monkeypatch.setenv("PUBSUB_OAR_KAFKA_REGISTRY_PASSWORD", "set already")
    given = devenv.component_environment(environment, RECORDER, environment["components"][RECORDER], tmp_path)
    assert given == {"PUBSUB_OAR_KAFKA_PASSWORD": environment["development_passwords"]["PUBSUB_OAR_KAFKA_PASSWORD"],
                     "PUBSUB_OAR_KAFKA_REGISTRY_PASSWORD": "set already"}
    assert environment_components.password({}, "PUBSUB_A_VARIABLE_NOBODY_SETS") is None


def test_prometheus_does_not_read_metrics_from_a_recorder_that_is_switched_off(tmp_path):
    """Its configuration is deployed all the same, and would otherwise be taken for a program that has died."""
    environment = environment_with_recorder(False)
    configuration = tmp_path / environment["components"][RECORDER]["config"]
    configuration.parent.mkdir(parents=True)
    configuration.write_text(f'[metrics]\nenabled = true\ncomponent = "{RECORDER}"\nlisten_host = "127.0.0.1"\nlisten_port = 9217\n', encoding="utf-8")
    assert not devenv.discover_scrape_targets(environment, tmp_path)
    assert devenv.discover_scrape_targets(environment_with_recorder(True), tmp_path) == [(RECORDER, "127.0.0.1", 9217)]


def test_the_programs_that_publish_to_kafka_are_found_in_their_deployed_configurations(tmp_path):
    """The topics' full names are made from the prefix and the declared names. A program that is switched off is not among them."""
    environment = environment_with_recorder(True)
    configuration = tmp_path / environment["components"][RECORDER]["config"]
    configuration.parent.mkdir(parents=True)
    configuration.write_text('[external_messaging]\nsystem = "kafka"\nproducer_topics = ["order_events"]\n[external_messaging.kafka]\n'
                             'topic_prefix = "dev.venue."\nauthentication = "scram_sha_512"\nusername = "oar"\n'
                             'password_environment_variable = "PUBSUB_OAR_KAFKA_PASSWORD"\n', encoding="utf-8")
    found = kafka_administration.publishers(environment, tmp_path)
    assert found == [kafka_administration.Publisher(RECORDER, "oar", "PUBSUB_OAR_KAFKA_PASSWORD", configuration, "dev.venue.",
                                                    ["dev.venue.order_events"], {"recovery.dev.venue.order_events": "dev.venue.order_events"})]
    assert not kafka_administration.publishers(environment_with_recorder(False), tmp_path)


def test_each_topic_has_a_recovery_topic_and_one_for_each_investigation_prefix_listed(tmp_path):
    """recovery. is always there, once, whatever else the environment file lists."""
    environment = environment_with_recorder(True)
    environment["external_messaging"] = {"kafka_investigation_topic_prefixes": ["replay.", "recovery.", "andrew-1."]}
    configuration = tmp_path / environment["components"][RECORDER]["config"]
    configuration.parent.mkdir(parents=True)
    configuration.write_text('[external_messaging]\nsystem = "kafka"\nproducer_topics = ["order_events"]\n[external_messaging.kafka]\n'
                             'topic_prefix = "dev.venue."\nauthentication = "scram_sha_512"\nusername = "oar"\n'
                             'password_environment_variable = "PUBSUB_OAR_KAFKA_PASSWORD"\n', encoding="utf-8")
    found = kafka_administration.publishers(environment, tmp_path)
    assert len(found) == 1
    assert found[0].replay_topics == {"recovery.dev.venue.order_events": "dev.venue.order_events", "replay.dev.venue.order_events": "dev.venue.order_events",
                                   "andrew-1.dev.venue.order_events": "dev.venue.order_events"}


@pytest.mark.parametrize("prefix", ["", "replay", "re play.", ".replay.", "replay/x.", 7])
def test_an_investigation_prefix_kafka_would_not_accept_is_refused(prefix):
    """A prefix is letters, digits, '.', '_' and '-', does not begin with '.', and ends with one."""
    with pytest.raises(kafka_administration.KafkaError, match="cannot begin a topic's name"):
        kafka_administration.replay_topic_prefixes({"external_messaging": {"kafka_investigation_topic_prefixes": [prefix]}})


def test_the_order_event_checker_and_the_order_viewer_are_the_consumers_and_only_with_the_recorder(tmp_path):
    """Their topics come from the configurations this project deploys for them. Only the checker saves a position and has a topic for
    events it cannot process."""
    environment = environment_with_recorder(True)
    programs = (environment["order_event_checker"], environment["components"]["order_viewer"])
    for program in programs:
        configuration = tmp_path / program["config"]
        configuration.parent.mkdir(parents=True, exist_ok=True)
        template = (Path(__file__).resolve().parents[2] / "java" / "order-event-checker" / "config" / configuration.name).read_text(encoding="utf-8")
        configuration.write_text(string.Template(template).substitute(
            paths_install_dir=str(tmp_path), order_viewer_listen_host="127.0.0.1", order_viewer_listen_port="1", order_viewer_orders_kept="1",
            order_viewer_events_read_at_start="1",
            oar_kafka_bootstrap_servers='["localhost:1"]', external_messaging_kafka_topic_prefix="dev.venue.", oar_kafka_trusted_certificates_file="a",
            oar_kafka_registry_url="https://localhost:2", oar_kafka_registry_trusted_certificates_file="b"), encoding="utf-8")
    checker, viewer = kafka_administration.consumers(environment, tmp_path)
    assert checker == kafka_administration.Consumer("oar_output_checker", "PUBSUB_CHECKER_KAFKA_PASSWORD", "oar_output_checker",
                                                    "PUBSUB_CHECKER_REGISTRY_PASSWORD", "oar_output_checker", ["dev.venue.order_events"])
    assert checker.dead_letter_topics() == ["dev.venue.order_events.oar_output_checker.dead_letter"]
    assert viewer == kafka_administration.Consumer("oar_order_viewer", "PUBSUB_VIEWER_KAFKA_PASSWORD", "oar_order_viewer",
                                                   "PUBSUB_VIEWER_REGISTRY_PASSWORD", None, ["dev.venue.order_events"])
    assert not viewer.dead_letter_topics()
    for program, consumer in zip(programs, (checker, viewer)):
        assert set(program["passwords"]) == {consumer.password_environment_variable, consumer.registry_password_environment_variable}
    assert not kafka_administration.consumers(environment_with_recorder(False), tmp_path)


def test_a_component_in_a_jar_of_several_programs_is_started_by_the_name_of_its_main_class(tmp_path):
    """One whose entry names no main class is started as the jar's own program. Each is told which file to log to."""
    (tmp_path / "trading_day").write_text("20261216\n", encoding="utf-8")
    components = environment_with_recorder(True)["components"]
    command, _ = devenv.build_command("order_viewer", components["order_viewer"], tmp_path, tmp_path, tmp_path)
    assert command == ["java", f"-Dlog.file={tmp_path}/order_viewer.20261216.log", "-cp", str(tmp_path / "lib" / "order-event-checker.jar"),
                       "com.pubsub.orderevents.OrderViewer", str(tmp_path / components["order_viewer"]["config"])]
    command, _ = devenv.build_command("fix_test_client", components["fix_test_client"], tmp_path, tmp_path, tmp_path)
    assert command[:4] == ["java", f"-Dlog.file={tmp_path}/fix_test_client.20261216.log", "-jar", str(tmp_path / "lib" / "fix-test-client.jar")]


def test_without_a_kafka_release_the_message_says_what_to_set(monkeypatch):
    """The environment variable is named whether it is not set or names something else."""
    for value in (None, "/nowhere"):
        monkeypatch.delenv(kafka_administration.KAFKA_DIRECTORY_VARIABLE, raising=False)
        if value is not None:
            monkeypatch.setenv(kafka_administration.KAFKA_DIRECTORY_VARIABLE, value)
        with pytest.raises(kafka_administration.KafkaError, match="PUBSUB_KAFKA_DIRECTORY"):
            kafka_administration.kafka_directory()

# Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
# SPDX-License-Identifier: Apache-2.0
"""Tests of environment_file.py: how an environment's file is combined with the one it starts from, and which machine each program must be on."""

import copy
from pathlib import Path
import shutil

import pytest

import deploy
import environment_file
from environment_file import EnvironmentFileError
from toml_parser import read_toml


PROJECT_ROOT = Path(__file__).resolve().parents[2]
ENVIRONMENTS = PROJECT_ROOT / "environments"

EVERY_ENVIRONMENT = sorted(ENVIRONMENTS.glob("*.toml"))

# A small file to start from, with one of each kind of thing that another environment can change.
FIRST_FILE = """
password = "development"

[each_environment_gives_its_own]
settings = ["password", "*_host", "machines.*"]

[startup_order]
components = ["server", "test_client"]

[machines.localhost]
components = ["server", "test_client"]

[components.server]
binary = "bin/server"
config = "etc/server.toml"

[components.test_client]
jar    = "lib/client.jar"
config = "etc/client.toml"

[tls.test_client]
cert = "client.crt"

[server]
peer_host = "127.0.0.1"
size      = 10
buckets   = [1, 2, 3]

[test_client]
server_host = "127.0.0.1"
"""

# What another environment must give, and nothing more.
OTHER_FILE = """
starts_from = "first.toml"
leaves_out  = ["test_client"]
password    = "its own"

[machines.far_away]
components = ["server"]

[server]
peer_host = "peer.example"
"""


def combine(directory: Path, other: str) -> environment_file.Environment:
    """The environment described by the text other, which starts from FIRST_FILE."""
    (directory / "first.toml").write_text(FIRST_FILE, encoding="utf-8")
    (directory / "other.toml").write_text(other, encoding="utf-8")
    return environment_file.read_environment(directory / "other.toml")


def fault(directory: Path, other: str) -> str:
    """What the refusal of the environment described by the text other says."""
    with pytest.raises(EnvironmentFileError) as refusal:
        combine(directory, other)
    return str(refusal.value)


def test_a_table_changes_only_the_settings_it_names(tmp_path):
    """The other settings of the same table keep the values of the file it starts from."""
    environment = combine(tmp_path, OTHER_FILE)
    assert environment.settings["server"] == {"peer_host": "peer.example", "size": 10, "buckets": [1, 2, 3]}
    assert environment.sources["server.peer_host"] == "other.toml"
    assert environment.sources["server.size"] == "first.toml"


def test_a_list_is_replaced_whole(tmp_path):
    """The two lists are not joined."""
    assert combine(tmp_path, OTHER_FILE + "buckets = [9]\n").settings["server"]["buckets"] == [9]


def test_the_machines_are_replaced_whole(tmp_path):
    """The development machine is not among another environment's machines."""
    assert list(combine(tmp_path, OTHER_FILE).settings["machines"]) == ["far_away"]


def test_a_program_left_out_is_gone_from_everywhere(tmp_path):
    """Its component, its settings, its certificate and its place in the order of starting, and its configuration is named."""
    environment = combine(tmp_path, OTHER_FILE)
    assert "test_client" not in environment.settings
    assert "test_client" not in environment.settings["components"]
    assert "test_client" not in environment.settings["tls"]
    assert environment.settings["startup_order"]["components"] == ["server"]
    assert environment.configurations_left_out == ["etc/client.toml"]


def test_how_the_file_is_read_is_not_among_the_settings(tmp_path):
    """Otherwise it would become placeholders."""
    assert not {"starts_from", "leaves_out", "each_environment_gives_its_own"} & combine(tmp_path, OTHER_FILE).settings.keys()
    assert "each_environment_gives_its_own" not in environment_file.read_environment(tmp_path / "first.toml").settings


def test_leaving_out_something_that_is_not_there_is_refused(tmp_path):
    """It is probably a spelling mistake, and the program would be run."""
    assert "leaves_out names tset_client" in fault(tmp_path, OTHER_FILE.replace('["test_client"]', '["test_client", "tset_client"]'))


def test_a_setting_that_the_first_file_does_not_have_is_refused(tmp_path):
    """It is probably a spelling mistake, and the setting meant would keep its development value."""
    assert "server.sise is not in the file it starts from" in fault(tmp_path, OTHER_FILE + "sise = 20\n")


def test_a_value_of_another_kind_is_refused(tmp_path):
    """A number written as text would reach the program's configuration in quotes."""
    assert "server.size is not the same kind of value" in fault(tmp_path, OTHER_FILE + 'size = "20"\n')


@pytest.mark.parametrize("given, name", [('password    = "its own"\n', "password"), ('peer_host = "peer.example"\n', "server.peer_host"),
                                         ('[machines.far_away]\ncomponents = ["server"]\n', "machines.localhost.components")])
def test_a_development_value_that_was_not_replaced_is_refused(tmp_path, given, name):
    """A password, an address and the machines: each is refused, by name, when the environment has not given its own."""
    assert given in OTHER_FILE
    assert f"{name} must be given for this environment" in fault(tmp_path, OTHER_FILE.replace(given, ""))


def test_a_file_that_is_not_there_and_a_chain_of_files_are_refused(tmp_path):
    """There is one file to start from, and it is complete."""
    assert "there is no such file" in fault(tmp_path, OTHER_FILE.replace("first.toml", "missing.toml"))
    (tmp_path / "third.toml").write_text('starts_from = "other.toml"\n', encoding="utf-8")
    with pytest.raises(EnvironmentFileError, match="itself starts from another"):
        environment_file.read_environment(tmp_path / "third.toml")


def test_the_record_of_a_deployment_shows_no_password():
    """It says where every setting came from, and names a password without showing it."""
    environment = environment_file.read_environment(ENVIRONMENTS / "dev.toml")
    text = environment_file.settings_with_sources(environment)
    assert "sequencer_primary.peer_port = 11004   # dev.toml" in text
    passwords = [entry["password"] for entry in environment.settings["fix_credentials"]] + list(environment.settings["development_passwords"].values())
    assert passwords
    assert not [password for password in passwords if f'"{password}"' in text]


def test_every_other_environment_starts_from_development():
    """One that did not would be a copy, and would fall behind as settings are added to dev.toml."""
    others = [path for path in EVERY_ENVIRONMENT if path.stem != "dev"]
    assert {"prod", "preprod", "test-1"} <= {path.stem for path in others}
    assert [path.name for path in others if read_toml(path).get("starts_from") != "dev.toml"] == []


@pytest.mark.parametrize("path", EVERY_ENVIRONMENT, ids=lambda path: path.stem)
def test_every_programs_configuration_can_be_filled_in(path, tmp_path):
    """Each environment has every setting that the configurations of its programs need, and what results is TOML."""
    for source in (PROJECT_ROOT / "applications").rglob("*.toml"):
        if source.name != "credentials.toml":
            destination = tmp_path / "etc" / source.parent.name / source.name
            destination.parent.mkdir(parents=True, exist_ok=True)
            shutil.copy2(source, destination)
    for source in (PROJECT_ROOT / "java").glob("*/config/*.toml"):
        destination = tmp_path / "etc" / source.parent.parent.name.replace("-", "_") / "config" / source.name
        destination.parent.mkdir(parents=True, exist_ok=True)
        shutil.copy2(source, destination)
    environment = environment_file.read_environment(path)
    deploy.remove_configurations_left_out(tmp_path, environment.configurations_left_out)
    deploy.expand_templates(tmp_path, deploy.placeholder_values(environment.settings, tmp_path, tmp_path / "run"),
                            deploy.map_config_files_to_components(environment.settings, tmp_path))
    configurations = [tmp_path / component["config"] for component in environment.settings["components"].values() if "config" in component]
    assert configurations
    for configuration in configurations:
        read_toml(configuration)


@pytest.mark.parametrize("path", EVERY_ENVIRONMENT, ids=lambda path: path.stem)
def test_every_environment_keeps_the_layout(path):
    """Every program is on the machine it should be on."""
    assert not environment_file.layout_faults(environment_file.read_environment(path).settings)


@pytest.fixture(name="settings")
def fixture_settings() -> dict:
    """The settings of an environment that has several machines, to be changed by the test."""
    return copy.deepcopy(environment_file.read_environment(ENVIRONMENTS / "preprod.toml").settings)


def move(settings: dict, program: str, machine: str | None) -> None:
    """Takes the program off its machine, and puts it on the one whose name starts with machine, if one is given."""
    for name, entry in settings["machines"].items():
        entry["components"] = [other for other in entry["components"] if other != program]
        if machine is not None and name.startswith(machine):
            entry["components"].append(program)


@pytest.mark.parametrize("program, machine, rule", [
    ("matching_engine_primary", "admin", "sequencer_primary is on venue-1.* and matching_engine_primary is on admin.*must be on the same machine"),
    ("matching_engine_secondary", "admin", "sequencer_secondary is on venue-2.* and matching_engine_secondary is on admin.*must be on the same machine"),
    ("arbiter_secondary", "venue-1", "arbiter_primary and arbiter_secondary are both on venue-1.*must be on different machines"),
    ("fix_order_gateway_b", "gateway-1", "fix_order_gateway_a and fix_order_gateway_b are both on gateway-1.*must be on different machines"),
    ("witness", "venue-1", "witness and arbiter_primary are both on venue-1.*must not share a machine with an arbiter"),
    ("witness", "venue-2", "witness and arbiter_secondary are both on venue-2.*must not share a machine with an arbiter"),
    ("admin_service", None, "admin_service is on no machine.*must be on exactly one machine")])
def test_each_rule_of_the_layout_is_enforced(settings, program, machine, rule):
    """Moving one program breaks one rule, and the refusal names the program, the machine and the rule."""
    move(settings, program, machine)
    with pytest.raises(EnvironmentFileError, match=rule):
        environment_file.check_layout(settings, Path("changed.toml"))


def test_a_program_on_two_machines_is_refused(settings):
    """It would be started twice."""
    next(entry for name, entry in settings["machines"].items() if name.startswith("admin"))["components"].append("witness")
    assert [text for text in environment_file.layout_faults(settings) if text.startswith("witness is on witness") and "exactly one machine" in text]


def test_a_machine_that_lists_a_program_the_environment_lacks_is_refused(settings):
    """It is a spelling mistake, or a program that the environment leaves out."""
    next(iter(settings["machines"].values()))["components"].append("fix_test_client")
    assert [text for text in environment_file.layout_faults(settings) if "the environment has no such program" in text]

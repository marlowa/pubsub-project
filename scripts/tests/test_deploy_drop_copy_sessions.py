# Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
# SPDX-License-Identifier: Apache-2.0
"""Tests for deploy.py's file of drop copy sessions, written from the environment's [[drop_copy_session]] entries."""

from pathlib import Path
import tomllib

import pytest

import deploy


ENVIRONMENTS = Path(__file__).resolve().parent.parent.parent / "environments"


def test_each_session_is_written_with_its_firms_and_comp_ids():
    """Each entry becomes a [[session]] table the drop copy service can read, with both lists, an absent one empty."""
    text = deploy.drop_copy_sessions_text([{"comp_id": "DROPCOPY1", "firms": ["TEST", "APM"]}, {"comp_id": "DESK", "comp_ids": ["CLIENT"]}])
    sessions = tomllib.loads(text)["session"]
    assert sessions == [{"comp_id": "DROPCOPY1", "firms": ["TEST", "APM"], "comp_ids": []},
                        {"comp_id": "DESK", "firms": [], "comp_ids": ["CLIENT"]}]


def test_no_sessions_gives_a_file_that_says_it_has_none():
    """An environment with no [[drop_copy_session]] entry gives a file that says, with an empty list, that it has no
    session, since the service refuses a file that leaves the list out."""
    assert tomllib.loads(deploy.drop_copy_sessions_text([]))["session"] == []


@pytest.mark.parametrize("session", [{"firms": ["TEST"]}, {"comp_id": "DROPCOPY1"}, {"comp_id": "DROPCOPY1", "firms": [], "comp_ids": []}])
def test_a_session_without_a_comp_id_or_with_nothing_to_receive_stops_the_deployment(session):
    """The service would refuse such a session, so the deployment stops before writing it."""
    with pytest.raises(SystemExit):
        deploy.drop_copy_sessions_text([session])


def test_the_development_environment_gives_dropcopy1_firms_test_and_apm(tmp_path):
    """The development environment's one session is written to the file named in the service's configuration."""
    environment = deploy.load_env(ENVIRONMENTS / "dev.toml")
    namespace = deploy.drop_copy_namespace(environment, tmp_path)
    written = Path(namespace["drop_copy_gateway_sessions_file"])
    assert written == tmp_path / "etc" / "drop_copy_gateway" / "drop_copy_sessions.toml"
    assert tomllib.loads(written.read_text(encoding="utf-8"))["session"] == [{"comp_id": "DROPCOPY1", "firms": ["TEST", "APM"], "comp_ids": []}]


def test_each_instance_has_its_own_directory_of_numbers(tmp_path):
    """The development environment's two instances each get a directory of numbers of their own, made under the install
    directory."""
    environment = deploy.load_env(ENVIRONMENTS / "dev.toml")
    namespace = deploy.drop_copy_namespace(environment, tmp_path)
    assert namespace["drop_copy_gateway_a_numbering_directory"] == str(tmp_path / "var" / "drop_copy_gateway_a")
    assert namespace["drop_copy_gateway_b_numbering_directory"] == str(tmp_path / "var" / "drop_copy_gateway_b")
    assert (tmp_path / "var" / "drop_copy_gateway_a").is_dir() and (tmp_path / "var" / "drop_copy_gateway_b").is_dir()


def test_two_instances_sharing_a_directory_of_numbers_stop_the_deployment(tmp_path):
    """Each instance keeps its own record of what it sent, so two instances naming one directory would overwrite each
    other's files; the deployment stops instead."""
    environment = {"drop_copy_gateway_a": {"numbering_directory": "var/shared"}, "drop_copy_gateway_b": {"numbering_directory": "var/shared"}}
    with pytest.raises(SystemExit):
        deploy.drop_copy_namespace(environment, tmp_path)

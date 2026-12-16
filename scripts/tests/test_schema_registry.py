# Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
# SPDX-License-Identifier: Apache-2.0
"""Tests of the parts of the schema registry's deployment that need no registry. scripts/schema_registry_test.py tests the rest with a real one."""

import zipfile

import pytest

import schema_registry
from kafka_administration import KafkaError
from toml_parser import read_toml


@pytest.fixture(name="install_dir")
def install_dir_fixture(tmp_path):
    """A release whose program writes version 3 of Event, of which versions 1 and 2 have been released."""
    declared = tmp_path / "schemas" / "declared"
    released = tmp_path / "schemas" / "released" / "Event"
    declared.mkdir(parents=True)
    released.mkdir(parents=True)
    (declared / "external_topics.toml").write_text('[[topics]]\nname = "events"\nmessage = "Event"\nversion = 3\n')
    (declared / "Event.avsc").write_text("three")
    (released / "v1.avsc").write_text("one")
    (released / "v2.avsc").write_text("two")
    return tmp_path


def test_an_unreleased_version_is_registered_only_where_that_is_allowed(install_dir):
    """The last version comes from the declared schema, which may still change."""
    assert schema_registry.schema_versions(install_dir, "events", True) == ("Event", ["one", "two", "three"])
    with pytest.raises(KafkaError, match="version 3 of Event, which this release writes, has not been released"):
        schema_registry.schema_versions(install_dir, "events", False)


def test_a_released_version_is_registered_everywhere(install_dir):
    """The text is the released file's. Versions released after the one this release writes are not registered."""
    released = install_dir / "schemas" / "released" / "Event"
    (released / "v3.avsc").write_text("released three")
    (released / "v4.avsc").write_text("four")
    assert schema_registry.schema_versions(install_dir, "events", False) == ("Event", ["one", "two", "released three"])


def test_a_missing_released_version_is_refused(install_dir):
    """Without it, the registry would give version 3 the number of version 2."""
    (install_dir / "schemas" / "released" / "Event" / "v1.avsc").unlink()
    with pytest.raises(KafkaError, match="does not hold every released version"):
        schema_registry.schema_versions(install_dir, "events", True)


def test_a_topic_the_release_does_not_declare_is_refused(install_dir, tmp_path_factory):
    """Whether the list lacks it or there is no list."""
    with pytest.raises(KafkaError, match="holds no schema for the topic trades"):
        schema_registry.schema_versions(install_dir, "trades", True)
    with pytest.raises(KafkaError, match="holds no schema for the topic events"):
        schema_registry.schema_versions(tmp_path_factory.mktemp("empty"), "events", True)


def test_the_numbers_replace_those_of_an_earlier_deployment(tmp_path):
    """The rest of the configuration stays as it was."""
    config_file = tmp_path / "program.toml"
    config_file.write_text("[external_messaging.kafka]\nname = 1\n")
    schema_registry.write_schema_numbers(config_file, [("Event", 2, 17)])
    schema_registry.write_schema_numbers(config_file, [("Event", 3, 18), ("Trade", 1, 19)])
    assert read_toml(config_file) == {"external_messaging": {"kafka": {"name": 1, "schemas": [
        {"message": "Event", "version": 3, "registry_id": 18}, {"message": "Trade", "version": 1, "registry_id": 19}]}}}


def test_only_an_export_that_holds_the_schema_shows_that_it_was_registered(tmp_path):
    """Another topic's export does not, and a file that is not complete is refused."""
    registry = {"oldest.zip": "events-value", "other.zip": "trades-value", "recent.zip": "events-value"}
    for name, subject in registry.items():
        with zipfile.ZipFile(tmp_path / name, "w") as export:
            export.writestr(f"groups/default/artifacts/{subject}/MetaData.Artifact.json", "{}")
    assert [file.name for file in schema_registry.exports_holding(tmp_path, "events-value")] == ["oldest.zip", "recent.zip"]
    (tmp_path / "broken.zip").write_text("not a zip file")
    with pytest.raises(KafkaError, match="broken.zip is not a complete export"):
        schema_registry.exports_holding(tmp_path, "events-value")


def test_an_address_without_confluents_path_is_refused(tmp_path):
    """Apicurio's own addresses could not be worked out from it."""
    environment = {"oar": {"kafka": {"registry": {"url": "https://registry:8443"}}}}
    with pytest.raises(KafkaError, match="must end with /apis/ccompat/v7"):
        schema_registry.SchemaRegistry(environment, tmp_path)

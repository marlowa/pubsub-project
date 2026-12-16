# Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
# SPDX-License-Identifier: Apache-2.0
"""Tests for the rules on changing a released Avro schema: each rule is broken in turn, and the check must say so."""

import json
from pathlib import Path

import pytest

from dsl.generator_avro import AvroSchemaGenerator
from dsl.parser import Parser
from dsl.released_schemas import DIGESTS_FILE, DeclaredSchema, check_declared_schema, check_released_files, release

PROJECT_ROOT = Path(__file__).resolve().parents[2]

VERSION_1 = """
external_topic events { Event }
enum Kind : i32 { Unknown = 0 Added = 1 Cancelled = 2 }
enum Role : i32 { Unknown = 0 Broker = 1 }
message Party string party_id optional Role role end
message Event (version=1) string order_id Kind kind optional string text optional Role role list<Party> parties end
"""


def schema_of(dsl_text: str) -> str:
    """The Avro schema of Event as the generator writes it."""
    return AvroSchemaGenerator(avro_namespace="test", source="events.dsl").emit(Parser(dsl_text).parse())["Event"]


@pytest.fixture(name="released_dir")
def released_dir_fixture(tmp_path):
    """A directory in which version 1 of Event has been released."""
    release(DeclaredSchema("Event", 1, schema_of(VERSION_1)), tmp_path)
    return tmp_path


def problems_with_version_2(released_dir, *replacements):
    """What the check says of a version 2 made from version 1 by the replacements."""
    text = VERSION_1
    for old, new in replacements:
        assert text.count(old) == 1, old
        text = text.replace(old, new)
    return check_declared_schema(DeclaredSchema("Event", 2, schema_of(text)), released_dir)


def test_the_first_version_passes_when_nothing_is_released(tmp_path):
    """Version 1 has nothing to be compared with."""
    assert not check_declared_schema(DeclaredSchema("Event", 1, schema_of(VERSION_1)), tmp_path)
    assert not check_released_files(tmp_path / "absent")


def test_a_released_version_passes_while_it_is_unchanged(released_dir):
    """The usual case: the DSL file declares the version last released."""
    assert not check_declared_schema(DeclaredSchema("Event", 1, schema_of(VERSION_1)), released_dir)
    assert not check_released_files(released_dir)


def test_changing_a_released_version_without_a_new_number_fails(released_dir):
    """Even a change that would be allowed in version 2."""
    changed = schema_of(VERSION_1.replace("list<Party> parties", "list<Party> parties optional i64 day"))
    found = check_declared_schema(DeclaredSchema("Event", 1, changed), released_dir)
    assert found == ["Event: version 1 has been released and its schema has changed since; a change needs version 2"]


def test_a_version_number_may_not_be_skipped_or_reused(released_dir):
    """The version declared is the highest released, or one more."""
    text = schema_of(VERSION_1)
    assert check_declared_schema(DeclaredSchema("Event", 3, text), released_dir) == ["Event: declares version 3; the next version is 2"]
    release(DeclaredSchema("Event", 2, text), released_dir)
    assert check_declared_schema(DeclaredSchema("Event", 1, text), released_dir) == ["Event: declares version 1, and version 2 has been released"]


def test_additions_at_the_end_pass(released_dir):
    """A field at the end of the event and of a record inside it, a symbol at the end of an enum, and a new enum."""
    assert not problems_with_version_2(
        released_dir,
        ("list<Party> parties", "list<Party> parties optional Reason reason list<Party> others"),
        ("string party_id optional Role role", "string party_id optional Role role optional Reason why"),
        ("Cancelled = 2", "Cancelled = 2 Filled = 3"),
        ("enum Role", "enum Reason : i32 { Unknown = 0 Close = 1 }\nenum Role"))


@pytest.mark.parametrize("old, new, expected", [
    ("optional string text", "", "the record Event had text in place 3 and now has role there;"),
    ("optional string text", "optional string remark", "the record Event had text in place 3 and now has remark there;"),
    ("optional string text", "optional i64 day optional string text", "the record Event had text in place 3 and now has day there;"),
    ("optional string text optional Role role", "optional Role role optional string text", "the record Event had text in place 3 and now has role there;"),
    ("string order_id", "i64 order_id", "the type of Event.order_id has changed from string to long"),
    ("optional string text", "string text", "the type of Event.text has changed from a choice of null or string to string"),
    ("list<Party> parties", "list<string> parties", "the type of an entry of Event.parties has changed from Party to string"),
    ("list<Party> parties", "list<Party> parties string added", "the new field Event.added has no default"),
    ("string party_id", "optional i32 number string party_id", "the record Party had party_id in place 1 and now has number there;"),
    ("Added = 1 Cancelled = 2", "Added = 1", "the enum Kind had Cancelled in place 3 and now has nothing there;"),
    ("Added = 1 Cancelled = 2", "Cancelled = 1 Added = 2", "the enum Kind had Added in place 2 and now has Cancelled there;"),
    ("Broker = 1", "Trader = 1", "the enum Role had Broker in place 2 and now has Trader there;"),
])
def test_every_other_change_fails(released_dir, old, new, expected):
    """A field or symbol removed, renamed, inserted or moved, a type changed, and a field added with no default."""
    found = problems_with_version_2(released_dir, (old, new))
    assert any(problem.startswith(f"Event: version 2 compared with version 1: {expected}") for problem in found), found


def test_a_version_that_changes_only_descriptions_fails(released_dir):
    """The schema registry takes it to be the version before it, so it could not be deployed. With a field added as well, it passes."""
    schema = json.loads(schema_of(VERSION_1))
    schema["fields"][0]["doc"] = "Another description"
    found = check_declared_schema(DeclaredSchema("Event", 2, json.dumps(schema)), released_dir)
    assert len(found) == 1 and "differs from version 1 only in its descriptions" in found[0]
    schema["fields"].append({"name": "day", "type": ["null", "long"], "default": None})
    assert not check_declared_schema(DeclaredSchema("Event", 2, json.dumps(schema)), released_dir)


def test_a_changed_default_fails(released_dir):
    """The generator gives every default itself, so this schema is changed by hand."""
    schema = json.loads(schema_of(VERSION_1))
    for field in schema["fields"]:
        if field["name"] == "parties":
            del field["default"]
        if field["name"] == "kind":
            field["type"]["default"] = "Added"
    found = check_declared_schema(DeclaredSchema("Event", 2, json.dumps(schema)), released_dir)
    assert found == ["Event: version 2 compared with version 1: the default of the enum Kind has changed",
                     "Event: version 2 compared with version 1: the default of Event.parties has changed"]


def test_a_released_file_that_is_edited_removed_or_copied_in_is_found(released_dir):
    """Released files are put there only by a release."""
    version_1 = released_dir / "Event" / "v1.avsc"
    original = version_1.read_text(encoding="utf-8")
    version_1.write_text(original.replace("text", "note"), encoding="utf-8")
    assert check_released_files(released_dir) == ["Event/v1.avsc: has been changed since it was released; a released schema never changes"]
    version_1.unlink()
    assert check_released_files(released_dir) == [f"Event/v1.avsc: is recorded in {DIGESTS_FILE} and is missing"]
    version_1.write_text(original, encoding="utf-8")
    (released_dir / "Event" / "v2.avsc").write_text(original, encoding="utf-8")
    (released_dir / "Event" / "draft.avsc").write_text(original, encoding="utf-8")
    found = check_released_files(released_dir)
    assert len(found) == 2
    assert found[0] == "Event/draft.avsc: a released schema is named <message>/v<version>.avsc"
    assert found[1].startswith(f"Event/v2.avsc: {DIGESTS_FILE} has no digest for it")


def test_a_missing_version_among_the_released_files_is_found(released_dir):
    """Versions are numbered from 1 with none left out."""
    release(DeclaredSchema("Event", 3, schema_of(VERSION_1)), released_dir)
    assert check_declared_schema(DeclaredSchema("Event", 4, schema_of(VERSION_1)), released_dir) == [
        "Event: the released versions are [1, 3]; they should be numbered from 1 with none left out"]


def test_the_check_uses_the_namespace_the_build_generates_the_schema_in():
    """The namespace is written in the check and in CMakeLists.txt, and the two must agree."""
    tool = (PROJECT_ROOT / "python" / "tools" / "schema_checks" / "check_released_schemas.py").read_text(encoding="utf-8")
    build_files = (PROJECT_ROOT / "CMakeLists.txt").read_text(encoding="utf-8")
    assert '"com.pubsub.order_events"' in tool
    assert "--avro-namespace com.pubsub.order_events\n" in build_files

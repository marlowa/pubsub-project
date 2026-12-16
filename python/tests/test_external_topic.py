# Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
# SPDX-License-Identifier: Apache-2.0
"""Tests of the external_topic declaration, of the rules for the messages of external topics, and of the generators that
write their Avro schemas and their encoder.

What the generated encoder writes is checked in C++, against Avro's own library, by
libraries/external_messaging/tests/GeneratedAvroEncoderTest.cpp and applications/order_activity_recorder/tests/OrderEventTest.cpp.
"""

import json
import os
import subprocess
import sys
from pathlib import Path
import tomllib

import pytest

from dsl.ast import ExternalTopicDecl
from dsl.errors import ParseError, ValidationError
from dsl.generator_avro import AvroEncoderGenerator, AvroSchemaGenerator
from dsl.parser import Parser
from dsl.validator import Validator

_PYTHON_DIRECTORY = Path(__file__).resolve().parent.parent
_GENERATOR = _PYTHON_DIRECTORY / "tools" / "code_generators" / "generate_cpp_from_dsl.py"

VALID = """
external_topic trades { Trade }

enum Direction : i32 {
    Unknown = 0
    Up = 1
}

message Leg
    Direction direction
end

message Trade (version=3)
    i64 quantity
    optional string note
    Direction direction
    list<Leg> legs
end
"""

VENUE_MESSAGE = "message Order (id=1)\n    i64 quantity\nend\n"


def _checked(text):
    """The syntax tree of @p text, after the validator has checked it."""
    tree = Parser(text).parse()
    Validator(tree).validate()
    return tree


def _refused(old, new, reason):
    """Check that VALID is refused for @p reason once @p old has been replaced by @p new."""
    assert old in VALID
    with pytest.raises(ValidationError, match=reason):
        _checked(VALID.replace(old, new))


def test_the_declaration_gives_the_topic_and_its_message():
    """An external topic becomes an ExternalTopicDecl holding its name and the name of its one message."""
    topics = [declaration for declaration in _checked(VALID).declarations if isinstance(declaration, ExternalTopicDecl)]
    assert [(topic.name, topic.message) for topic in topics] == [("trades", "Trade")]


def test_a_topic_with_two_messages_is_refused():
    """An external topic carries exactly one message type."""
    with pytest.raises(ParseError, match="exactly one message type"):
        Parser("external_topic trades { Trade, Order }").parse()


def test_a_message_of_the_venues_own_still_needs_an_id():
    """Leaving out the parentheses after a message's name does not let one of the venue's own messages go without an id."""
    with pytest.raises(ValidationError, match="missing required metadata 'id'"):
        _checked("message Order\n    i64 quantity\nend\n")


def test_a_topic_that_names_no_message_of_the_file_is_refused():
    """The message must be declared, and an enum is not a message."""
    _refused("{ Trade }", "{ Nothing }", "not a message declared in this file")
    _refused("{ Trade }", "{ Direction }", "not a message declared in this file")


def test_the_same_topic_declared_twice_is_refused():
    """Each external topic has a name of its own."""
    _refused("external_topic trades { Trade }", "external_topic trades { Trade }\nexternal_topic trades { Trade }", "duplicate external topic")


@pytest.mark.parametrize("metadata", ["", "(id=3)", "(version=0)", "(version=3, id=3)"])
def test_a_topics_message_must_give_its_version_and_nothing_else(metadata):
    """The version says which released schema the message is; an id would mean the message is sent as a PDU."""
    _refused("(version=3)", metadata, "must say which version")


def test_a_message_inside_another_has_no_version_of_its_own():
    """The version belongs to the whole of what a topic carries."""
    _refused("message Leg", "message Leg (version=1)", "carried only inside another message")


def test_a_message_that_nothing_carries_is_refused():
    """A message left out of every topic would otherwise be silently left out of the schema."""
    _refused("list<Leg> legs", "i32 legs", "no external topic carries message 'Leg'")


def test_the_venues_own_topics_cannot_share_the_file():
    """A file describes either the venue's own messages or external ones."""
    _refused("external_topic trades { Trade }", "external_topic trades { Trade }\ntopic inner { Trade }", "one of the venue's own topics")


def test_an_enum_must_begin_with_unknown():
    """Unknown is what an older program is given in place of an entry it does not know."""
    _refused("Unknown = 0", "Nothing = 0", "must have 'Unknown' as its first entry")


def test_an_enums_entries_must_be_numbered_in_order():
    """Avro numbers an enum's symbols by their place in the list."""
    _refused("Up = 1", "Up = 2", "must have the value 1")


@pytest.mark.parametrize("declared, reason", [("char mark", "no type for a single character"), ("list<char> mark", "no type for a single character"),
                                              ("i32[4] mark", "fixed-length array")])
def test_types_avro_cannot_express_are_refused(declared, reason):
    """Wherever it is, including inside a list or inside a message that is itself carried by another."""
    _refused("i64 quantity", declared, reason)
    _refused("message Leg", f"message Leg\n    {declared}", reason)


def test_the_schema_is_exactly_this():
    """The whole schema: null first in a union, defaults for optional fields and lists, and an enum defined where it is
    first used and named after that."""
    schemas = AvroSchemaGenerator(avro_namespace="com.example", source="trades.dsl").emit(_checked(VALID))
    assert list(schemas) == ["Trade"]
    assert json.loads(schemas["Trade"]) == {
        "type": "record",
        "name": "Trade",
        "namespace": "com.example",
        "doc": "Generated from trades.dsl; do not edit.",
        "fields": [
            {"name": "quantity", "type": "long"},
            {"name": "note", "type": ["null", "string"], "default": None},
            {"name": "direction", "type": {"type": "enum", "name": "Direction", "symbols": ["Unknown", "Up"], "default": "Unknown"}},
            {"name": "legs", "type": {"type": "array", "items": {"type": "record", "name": "Leg", "fields": [{"name": "direction", "type": "Direction"}]}},
             "default": []},
        ],
    }


def test_descriptions_go_into_the_schema():
    """The text after a message's heading or a field's name becomes Avro's doc attribute, on an inner message too."""
    text = VALID
    for old, new in [("message Leg", 'message Leg "One leg."'), ("Trade (version=3)", 'Trade (version=3) "A trade."'),
                     ("i64 quantity", 'i64 quantity "How many"'), ("string note", 'string note "Anything"'), ("list<Leg> legs", 'list<Leg> legs "The legs"')]:
        assert text.count(old) == 1, old
        text = text.replace(old, new)
    schema = json.loads(AvroSchemaGenerator(avro_namespace="com.example", source="trades.dsl").emit(_checked(text))["Trade"])
    assert schema["doc"] == "A trade. Generated from trades.dsl; do not edit."
    assert [field.get("doc") for field in schema["fields"]] == ["How many", "Anything", None, "The legs"]
    assert schema["fields"][3]["type"]["items"]["doc"] == "One leg."


@pytest.mark.parametrize("described", ['message Order (id=1) "An order."\n    i64 quantity\nend\n', 'message Order (id=1)\n    i64 quantity "How many"\nend\n'])
def test_a_message_of_the_venues_own_has_no_descriptions(described):
    """Nothing would come of one, so it is refused rather than lost."""
    with pytest.raises(ValidationError, match="has a description"):
        _checked(described)


def test_the_schema_is_the_same_text_every_time():
    """A released schema is compared with the generated one as text, so nothing in it may change by itself."""
    generator = AvroSchemaGenerator(avro_namespace="com.example", source="trades.dsl")
    assert generator.emit(_checked(VALID)) == generator.emit(_checked(VALID))


def test_the_encoder_gives_the_topic_and_the_version():
    """The topics are an enum, so that a mistyped one does not compile, and the message says which version it is."""
    header = AvroEncoderGenerator(namespace="trades", schemas={"Trade": "the schema"}).emit(_checked(VALID))
    assert "    trades = 0, ///< Carries Trade." in header
    assert "static constexpr int32_t schema_version = 3;" in header
    assert header.count("avro_schema") == 1 and 'avro_schema = R"avro(the schema)avro";' in header
    assert header.index("struct Leg {") < header.index("struct Trade {")


def _run_generator(tmp_path, text, *options):
    """Run the code generator on a file holding @p text and return the finished process."""
    schema_path = tmp_path / "schema.dsl"
    schema_path.write_text(text)
    environment = dict(os.environ, PYTHONPATH=str(_PYTHON_DIRECTORY))
    return subprocess.run([sys.executable, str(_GENERATOR), str(schema_path), *options], capture_output=True, text=True, check=False, env=environment)


def test_the_command_line_writes_both_outputs(tmp_path):
    """One run writes the encoder and a schema file named after the message."""
    finished = _run_generator(tmp_path, VALID, "--namespace", "trades", "--avro-encoder", str(tmp_path / "trades.hpp"),
                              "--avro-namespace", "com.example", "--avro-schema-dir", str(tmp_path / "schemas"))
    assert finished.returncode == 0, finished.stderr
    assert "append_avro" in (tmp_path / "trades.hpp").read_text()
    assert json.loads((tmp_path / "schemas" / "Trade.avsc").read_text())["name"] == "Trade"
    # What a program checks the schema registry with must be the schema that is registered.
    assert f'R"avro({(tmp_path / "schemas" / "Trade.avsc").read_text()})avro"' in (tmp_path / "trades.hpp").read_text()
    topics = tomllib.loads((tmp_path / "schemas" / "external_topics.toml").read_text())
    assert topics == {"topics": [{"name": "trades", "message": "Trade", "version": 3}]}


def test_the_command_line_refuses_outputs_that_do_not_suit_the_file(tmp_path):
    """The venue's own encoder cannot be made from external messages, nor an Avro schema from the venue's own."""
    finished = _run_generator(tmp_path, VALID, "--namespace", "trades", "--cpp", str(tmp_path / "trades.hpp"))
    assert finished.returncode == 1 and "only --avro-encoder and --avro-schema-dir" in finished.stderr
    finished = _run_generator(tmp_path, VENUE_MESSAGE, "--avro-namespace", "com.example", "--avro-schema-dir", str(tmp_path))
    assert finished.returncode == 1 and "no 'external_topic' declaration found" in finished.stderr

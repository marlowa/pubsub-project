# Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
# SPDX-License-Identifier: Apache-2.0
"""Tests of the DSL parser: the syntax tree it makes of each kind of declaration and field, and what it refuses.

The parser checks only the grammar. Whether the names a schema uses are declared, and the other checks that need
the whole schema, are the validator's work, tested in test_validator.py.
"""

import pytest

from dsl.ast import ArrayType, DslFile, EnumDecl, ListType, MessageDecl, PrimitiveType, ReferenceType, StringType
from dsl.errors import ParseError
from tests.schemas import parse


def test_an_enum_becomes_an_enum_declaration_with_its_entries_in_order() -> None:
    """An enum becomes an EnumDecl holding its name, its underlying type, and its entries with their values, in the
    order written."""
    tree = parse("enum Venue : i16 { lse = 1 chix = 2 }")
    assert isinstance(tree, DslFile)
    assert len(tree.declarations) == 1
    enum = tree.declarations[0]
    assert isinstance(enum, EnumDecl)
    assert enum.name == "Venue"
    assert enum.underlying_type == "i16"
    assert [entry.name for entry in enum.entries] == ["lse", "chix"]
    assert [entry.value for entry in enum.entries] == [1, 2]


def test_a_message_becomes_a_message_declaration_with_its_metadata_and_fields() -> None:
    """A message becomes a MessageDecl holding its name, the values in brackets after the name, and its fields."""
    tree = parse("""
        message Trade (id=1, version=1)
            i64 price
            i32 quantity
        end
    """)
    message = tree.declarations[0]
    assert isinstance(message, MessageDecl)
    assert message.name == "Trade"
    assert message.metadata == {"id": 1, "version": 1}
    assert len(message.fields) == 2
    assert message.fields[0].name == "price"
    assert isinstance(message.fields[0].type, PrimitiveType)


def test_a_string_field_and_a_list_field_get_their_own_types() -> None:
    """A string field has the type StringType, and a list of i32 has the type ListType with i32 as its element."""
    message = parse("""
        message Foo (id=10)
            string name
            list<i32> values
        end
    """).declarations[0]
    assert isinstance(message.fields[0].type, StringType)
    list_type = message.fields[1].type
    assert isinstance(list_type, ListType)
    assert isinstance(list_type.element_type, PrimitiveType)
    assert list_type.element_type.name == "i32"


def test_an_array_has_its_length_and_element_type_and_a_declared_name_is_a_reference() -> None:
    """i8[16] becomes an ArrayType of sixteen i8. A field whose type is a name, here the enum status, becomes a
    ReferenceType to that name, which the validator later looks up."""
    message = parse("""
        enum status : i32 { ok = 0 }
        message Bar (id=5)
            i8[16] hash
            status code
        end
    """).declarations[1]
    hash_field, code_field = message.fields
    assert isinstance(hash_field.type, ArrayType)
    assert hash_field.type.length == 16
    assert hash_field.type.element_type.name == "i8"
    assert isinstance(code_field.type, ReferenceType)
    assert code_field.type.name == "status"


def test_optional_fields_are_marked_optional_and_keep_their_types() -> None:
    """A field written with optional in front is marked optional, and its type is unchanged."""
    message = parse("""
        message Foo (id=1)
            optional string comment
            optional i64 seq
        end
    """).declarations[0]
    assert message.fields[0].optional is True
    assert isinstance(message.fields[0].type, StringType)
    assert message.fields[1].optional is True
    assert isinstance(message.fields[1].type, PrimitiveType)


def test_a_field_of_another_message_is_a_reference_to_that_message() -> None:
    """A field whose type is another message becomes a ReferenceType naming that message."""
    outer = parse("""
        message Inner (id=1)
            i32 x
        end
        message Outer (id=2)
            Inner child
        end
    """).declarations[1]
    assert isinstance(outer.fields[0].type, ReferenceType)
    assert outer.fields[0].type.name == "Inner"


def test_a_message_whose_metadata_has_no_brackets_is_refused() -> None:
    """The values after a message's name must be in brackets."""
    with pytest.raises(ParseError):
        parse("message Foo id=1 end")


def test_a_message_with_no_end_is_refused() -> None:
    """A message must finish with end; a schema that stops before it is refused."""
    with pytest.raises(ParseError):
        parse("message Foo (id=1)\n    i32 x\n")


def test_a_word_that_does_not_begin_a_declaration_is_refused() -> None:
    """A declaration must begin with a keyword such as enum or message."""
    with pytest.raises(ParseError):
        parse("nonsense")

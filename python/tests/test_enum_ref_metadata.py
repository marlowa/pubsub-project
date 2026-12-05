# Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
# SPDX-License-Identifier: Apache-2.0
"""Tests of using an enum entry, written EnumName.EntryName, as a value in a message's metadata, such as its id.

The parser keeps such a value as an EnumRef naming the enum and the entry. The validator then looks the entry up and
puts its integer value in place of the EnumRef, so that everything after validation sees plain integers.
"""

import pytest

from dsl.ast import EnumRef, MessageDecl
from dsl.errors import ParseError
from tests.schemas import MESSAGE_ID_FROM_AN_ENUM_ENTRY, assert_refused, parse, parse_and_validate


def test_a_plain_integer_in_the_metadata_stays_an_integer() -> None:
    """An id written as a number is kept as that number."""
    tree = parse("""
        message Foo (id=42)
            i32 value
        end
    """)
    assert tree.declarations[0].metadata["id"] == 42


def test_an_enum_entry_as_the_id_becomes_an_enum_ref_naming_the_enum_and_the_entry() -> None:
    """id=MsgId.Foo is kept by the parser as an EnumRef whose enum is MsgId and whose entry is Foo, with the line it
    was written on, for error messages."""
    message = parse(MESSAGE_ID_FROM_AN_ENUM_ENTRY).declarations[1]
    assert isinstance(message, MessageDecl)
    reference = message.metadata["id"]
    assert isinstance(reference, EnumRef)
    assert reference.enum_name == "MsgId"
    assert reference.entry_name == "Foo"
    assert reference.line > 0


def test_an_enum_entry_may_be_used_for_metadata_other_than_the_id() -> None:
    """An enum entry may give any metadata value, here the version, not only the id."""
    tree = parse("""
        enum Ver : i8 {
            V1 = 1
        }
        message Bar (id=1, version=Ver.V1)
            i32 value
        end
    """)
    reference = tree.declarations[1].metadata["version"]
    assert isinstance(reference, EnumRef)
    assert reference.enum_name == "Ver"
    assert reference.entry_name == "V1"


def test_a_name_without_a_dot_is_refused_as_a_metadata_value() -> None:
    """A metadata value that is a name must be an enum entry, written with a dot; a name alone is refused."""
    with pytest.raises(ParseError, match="Expected '\\.'"):
        parse("""
            message Foo (id=SomeName)
                i32 value
            end
        """)


def test_an_enum_name_and_a_dot_with_no_entry_after_it_is_refused() -> None:
    """MsgId. with nothing after the dot is refused."""
    with pytest.raises(ParseError):
        parse("""
            message Foo (id=MsgId.)
                i32 value
            end
        """)


def test_the_validator_puts_the_entry_s_value_in_place_of_the_enum_ref() -> None:
    """After validation, id=MsgId.Foo has become 10, the value of the entry Foo."""
    tree = parse_and_validate(MESSAGE_ID_FROM_AN_ENUM_ENTRY)
    assert tree.declarations[1].metadata["id"] == 10


def test_every_enum_entry_used_as_a_value_is_replaced() -> None:
    """When two messages each take their id from an entry of the same enum, both become the entries' values."""
    tree = parse_and_validate("""
        enum MsgId : i16 {
            Foo = 10
            Bar = 11
        }
        message Foo (id=MsgId.Foo)
            i32 value
        end
        message Bar (id=MsgId.Bar)
            i32 value
        end
    """)
    assert tree.declarations[1].metadata["id"] == 10
    assert tree.declarations[2].metadata["id"] == 11


def test_numbers_and_enum_entries_may_be_mixed_in_one_schema() -> None:
    """One message may give its id as a number and another as an enum entry."""
    tree = parse_and_validate("""
        enum MsgId : i16 {
            Bar = 20
        }
        message Foo (id=10)
            i32 value
        end
        message Bar (id=MsgId.Bar)
            i32 value
        end
    """)
    assert tree.declarations[1].metadata["id"] == 10
    assert tree.declarations[2].metadata["id"] == 20


def test_an_id_from_an_enum_entry_that_equals_a_numeric_id_is_a_duplicate() -> None:
    """The check that no two messages share an id is made after enum entries are replaced by their values, so an id
    given as MsgId.Foo, which is 10, clashes with an id given as the number 10."""
    assert_refused(MESSAGE_ID_FROM_AN_ENUM_ENTRY + """
        message Bar (id=10)
            i32 value
        end
    """, "duplicate message id")


def test_an_enum_that_is_not_declared_is_refused_naming_the_message_the_key_and_the_enum() -> None:
    """A metadata value naming an enum that the schema does not declare is refused, and the error names the message,
    the metadata key and the enum."""
    assert_refused("""
        message Foo (id=NoSuchEnum.Entry)
            i32 value
        end
    """, "Foo", "id", "NoSuchEnum")


def test_an_entry_the_enum_does_not_have_is_refused_naming_the_enum_and_the_entry() -> None:
    """A metadata value naming an entry that the enum does not have is refused, and the error names both."""
    assert_refused("""
        enum MsgId : i16 {
            Foo = 10
        }
        message Bar (id=MsgId.NoSuchEntry)
            i32 value
        end
    """, "MsgId", "NoSuchEntry")

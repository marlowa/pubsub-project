# Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
# SPDX-License-Identifier: Apache-2.0
"""Tests of the DSL validator: which schemas it accepts, and which it refuses and with what error message.

The validator runs after the parser. It checks what the grammar cannot: that every type a field names is declared,
that names and message ids are not used twice, that arrays have a sensible length, that every message has a field,
and that no message contains itself, directly or through others. A schema it refuses is refused with an error
message naming the declaration and, where there is one, the field and the line.
"""

import pytest

from dsl.errors import ParseError
from tests.schemas import (LIST_OF_MESSAGES, THREE_MESSAGES_IN_A_RING, TWO_MESSAGES_CONTAINING_EACH_OTHER, assert_refused,
                           parse_and_validate)


def test_an_enum_and_a_message_using_it_are_accepted() -> None:
    """A message with an integer field and a field of a declared enum is a valid schema."""
    tree = parse_and_validate("""
        enum Venue : i16 {
            lse = 1
            chix = 2
        }
        message Trade (id=1)
            i64 price
            Venue venue
        end
    """)
    assert len(tree.declarations) == 2


def test_a_list_of_messages_and_an_optional_enum_field_are_accepted() -> None:
    """A message may hold a list of another message, and an optional field of an enum."""
    tree = parse_and_validate("""
        enum status_code : i32 {
            ok = 0
            warning = 1
        }
        message CpuSample (id=10)
            i64 timestamp_ns
            i32 core
        end
        message Telemetry (id=11)
            list<CpuSample> samples
            optional status_code status
        end
    """)
    assert len(tree.declarations) == 3


def test_optional_fields_are_accepted_and_marked_optional() -> None:
    """Fields declared optional, of a string and of an integer, are accepted and keep their optional marking."""
    tree = parse_and_validate("""
        message Foo (id=1)
            optional string comment
            optional i64 seq
        end
    """)
    message = tree.declarations[0]
    assert message.fields[0].optional is True
    assert message.fields[1].optional is True


def test_a_list_of_a_declared_message_is_accepted() -> None:
    """A list whose elements are a message declared in the same schema is valid, and its element type is that message."""
    tree = parse_and_validate(LIST_OF_MESSAGES)
    parent = tree.declarations[1]
    assert parent.fields[0].type.element_type.name == "Child"


def test_a_chain_of_messages_each_containing_the_next_is_not_a_cycle() -> None:
    """Root contains Branch, which contains Leaf, which contains nothing: a chain that ends is valid."""
    tree = parse_and_validate("""
        message Leaf (id=1)
            i32 value
        end
        message Branch (id=2)
            Leaf leaf
        end
        message Root (id=3)
            Branch branch
        end
    """)
    assert len(tree.declarations) == 3


def test_two_messages_containing_the_same_third_is_not_a_cycle() -> None:
    """Two messages may both contain a third message; containing the same thing twice does not make a cycle."""
    tree = parse_and_validate("""
        message Shared (id=1)
            i32 x
        end
        message A (id=2)
            Shared s
        end
        message B (id=3)
            Shared s
        end
    """)
    assert len(tree.declarations) == 3


def test_a_message_whose_only_field_is_an_enum_of_one_value_is_accepted() -> None:
    """A message with one field, of an enum that has only one value, still has a field, and so is accepted.

    Such a message carries no information beyond the fact that it was sent, which is a legitimate thing to send.
    """
    tree = parse_and_validate("""
        enum Signal : i8 {
            sent = 1
        }
        message OnlyThatItWasSent (id=1)
            Signal signal
        end
    """)
    assert len(tree.declarations) == 2


def test_a_name_declared_twice_is_refused() -> None:
    """An enum and a message may not share a name; the error names the name declared twice."""
    assert_refused("""
        enum Foo : i16 { a = 1 }
        message Foo (id=1)
            i32 x
        end
    """, "duplicate declaration name", "Foo")


def test_two_enum_entries_with_the_same_value_are_refused() -> None:
    """Two entries of one enum may not have the same value; the error names the enum and the value."""
    assert_refused("""
        enum Status : i32 {
            ok = 0
            also_ok = 0
        }
    """, "duplicate value", "0", "Status")


def test_two_messages_with_the_same_id_are_refused() -> None:
    """Two messages may not have the same id, because a receiver tells messages apart by their id."""
    assert_refused("""
        message A (id=1)
            i32 x
        end
        message B (id=1)
            i32 y
        end
    """, "duplicate message id", "1")


def test_a_field_of_an_undeclared_type_is_refused() -> None:
    """A field whose type is not declared is refused; the error gives the line, the message, the field and the type."""
    assert_refused("""
        message Foo (id=1)
            Bar x
        end
    """, "line 3", "Foo", "x", "Bar")


def test_a_list_of_an_undeclared_type_is_refused() -> None:
    """A list whose element type is not declared is refused; the error gives the line, the message, the field and the
    type."""
    assert_refused("""
        message Foo (id=1)
            list<Nonexistent> items
        end
    """, "line 3", "Foo", "items", "Nonexistent")


def test_an_array_of_messages_is_refused() -> None:
    """A fixed-length array may hold only a primitive type, such as i8, and not a message."""
    assert_refused("""
        message Foo (id=1)
            Foo[4] bad
        end
    """, "line 3", "Foo", "bad", "array element type must be primitive")


@pytest.mark.parametrize("length", ["0", "-1"])
def test_an_array_whose_length_is_not_positive_is_refused(length: str) -> None:
    """An array's length must be one or more; a length of zero or less is refused."""
    assert_refused(f"""
        message Foo (id=1)
            i8[{length}] bad
        end
    """, "Foo", "bad", "array length must be greater than zero")


@pytest.mark.parametrize("underlying_type", ["string", "bool"])
def test_an_enum_whose_underlying_type_is_not_an_integer_or_char_is_refused(underlying_type: str) -> None:
    """An enum's underlying type must be i8, i16, i32, i64 or char; any other type is refused by the parser, which the
    validator runs after."""
    with pytest.raises(ParseError, match="expected i8, i16, i32, i64, or char"):
        parse_and_validate(f"""
            enum Flags : {underlying_type} {{
                on = 1
            }}
        """)


def test_a_message_with_no_fields_is_refused() -> None:
    """A message must have at least one field; the error names the message."""
    assert_refused("""
        message Nothing (id=1)
        end
    """, "'Nothing' has no fields")


def test_a_message_that_contains_itself_is_refused() -> None:
    """A message with a field of its own type could never be written out in full, so it is refused as a cycle."""
    assert_refused("""
        message Node (id=1)
            Node child
        end
    """, "cyclic", "Node")


def test_a_message_that_holds_a_list_of_itself_is_refused() -> None:
    """A message holding a list of its own type is refused as a cycle, as a field of its own type is."""
    assert_refused("""
        message Tree (id=1)
            list<Tree> children
        end
    """, "cyclic", "Tree")


def test_two_messages_that_contain_each_other_are_refused() -> None:
    """A contains B and B contains A: a cycle of two messages is refused."""
    assert_refused(TWO_MESSAGES_CONTAINING_EACH_OTHER, "cyclic")


def test_a_cycle_through_a_list_is_refused() -> None:
    """A holds a list of B, and B contains A: a cycle that passes through a list is refused."""
    assert_refused("""
        message A (id=1)
            list<B> items
        end
        message B (id=2)
            A parent
        end
    """, "cyclic")


def test_three_messages_in_a_ring_are_refused() -> None:
    """A contains B, B contains C, and C contains A: a cycle of three messages is refused."""
    assert_refused(THREE_MESSAGES_IN_A_RING, "cyclic")


def test_the_error_for_a_cycle_names_the_messages_in_it() -> None:
    """The error message for a cycle names each message in it, so that the reader can find the cycle."""
    assert_refused("""
        message Alpha (id=1)
            Beta b
        end
        message Beta (id=2)
            Alpha a
        end
    """, "Alpha", "Beta")

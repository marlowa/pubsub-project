# Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
# SPDX-License-Identifier: Apache-2.0
"""Tests of enums whose underlying type is char, as FIX uses for fields such as the side of an order.

The entries of such an enum are written as character literals, such as '1'. The lexer turns each literal into its
ASCII value, the parser accepts char as an underlying type, the validator checks the values as it does for any
enum, and the C++ generator writes an enum class whose underlying type is char.
"""

import pytest

from dsl.errors import LexError, ParseError
from dsl.lexer import Lexer
from tests.schemas import CHAR_SIDE_ENUM, assert_refused, generate_cpp, parse, parse_and_validate


@pytest.mark.parametrize("literal, ascii_value", [("'1'", "49"), ("'B'", "66")])
def test_a_character_literal_is_read_as_its_ascii_value(literal: str, ascii_value: str) -> None:
    """A character in single quotes is a character literal token whose value is the character's ASCII code."""
    token = Lexer(literal).next_token()
    assert token.kind == "CHAR_LIT"
    assert token.value == ascii_value


def test_a_quote_with_nothing_after_it_is_refused() -> None:
    """A single quote at the end of the text begins a character literal that never ends."""
    with pytest.raises(LexError, match="Unterminated"):
        Lexer("'").next_token()


def test_a_character_literal_of_two_characters_is_refused() -> None:
    """A character literal holds exactly one character, so a second character where the closing quote should be is
    refused."""
    with pytest.raises(LexError, match="closing quote"):
        Lexer("'12'").next_token()


def test_the_parser_accepts_char_as_the_underlying_type_and_keeps_ascii_values() -> None:
    """enum Side : char is accepted, and its entries '1' and '2' hold the ASCII values 49 and 50."""
    enum = parse(CHAR_SIDE_ENUM).declarations[0]
    assert enum.underlying_type == "char"
    assert [(entry.name, entry.value) for entry in enum.entries] == [("Buy", ord("1")), ("Sell", ord("2"))]


def test_a_char_enum_may_give_a_value_as_a_number_among_its_character_literals() -> None:
    """An entry of a char enum may be given as a number instead of a character literal; '1' and 50 are both kept as
    the ASCII values they stand for."""
    enum = parse("enum OrdType : char { Market = '1' Limit = 50 }").declarations[0]
    assert [(entry.name, entry.value) for entry in enum.entries] == [("Market", 49), ("Limit", 50)]


def test_an_underlying_type_the_dsl_does_not_have_is_refused() -> None:
    """float is not one of the DSL's types, so an enum may not have it as its underlying type."""
    with pytest.raises(ParseError):
        parse("""
            enum E : float {
                x = '1'
            }
        """)


def test_enum_entries_separated_by_commas_are_refused_with_an_explanation() -> None:
    """Enum entries are separated only by white space. Commas between them are refused, with an error that says not to
    use commas, since writers used to C or Java commonly put them in."""
    with pytest.raises(ParseError, match="do not use commas as separators"):
        parse("""
            enum Side : char {
                Buy  = '1',
                Sell = '2',
            }
        """)


def test_the_validator_accepts_a_char_enum_and_a_message_with_a_field_of_it() -> None:
    """A char enum is valid, and so is a message with a field of that enum."""
    tree = parse_and_validate(CHAR_SIDE_ENUM + """
        message Order (id=1)
            Side side
            i64  quantity
        end
    """)
    assert tree.declarations[0].underlying_type == "char"
    assert tree.declarations[1].fields[0].type.name == "Side"


def test_two_entries_with_the_same_character_are_refused() -> None:
    """Two entries of a char enum may not have the same character, as two entries of any enum may not share a value."""
    assert_refused("""
        enum E : char {
            A = '1'
            B = '1'
        }
    """, "duplicate value")


def test_the_generated_enum_class_has_char_as_its_type_and_ascii_values() -> None:
    """The C++ enum class has char as its underlying type, each entry has its ASCII value, and to_string gives each
    entry's name."""
    code = generate_cpp(CHAR_SIDE_ENUM)
    assert "enum class Side : char" in code
    assert f"Buy = {ord('1')}" in code
    assert f"Sell = {ord('2')}" in code
    assert 'return std::string_view("Buy")' in code
    assert 'return std::string_view("Sell")' in code


def test_the_whole_fix_side_enum_is_generated() -> None:
    """All nine values of FIX's Side field, '1' to '9', generate an enum class with each value in place."""
    code = generate_cpp("""
        enum Side : char {
            Buy             = '1'
            Sell            = '2'
            BuyMinus        = '3'
            SellPlus        = '4'
            SellShort       = '5'
            SellShortExempt = '6'
            Undisclosed     = '7'
            Cross           = '8'
            CrossShort      = '9'
        }
    """)
    assert "enum class Side : char" in code
    assert f"Buy = {ord('1')}" in code
    assert f"Cross = {ord('8')}" in code
    assert f"CrossShort = {ord('9')}" in code

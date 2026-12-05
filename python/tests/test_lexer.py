# Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
# SPDX-License-Identifier: Apache-2.0
"""Tests of the DSL lexer, which splits the text of a schema into tokens for the parser.

A token is a keyword, a name, an integer, or one of the punctuation characters the grammar uses, and each token
records the line it is on. Comments, from # to the end of the line, and white space are skipped.
"""

import pytest

from dsl.errors import LexError
from dsl.lexer import Lexer, Token


def lex_all(text: str) -> list[Token]:
    """Every token the lexer makes of @p text, up to and including the token that marks the end of the text."""
    lexer = Lexer(text)
    tokens = []
    while True:
        token = lexer.next_token()
        tokens.append(token)
        if token.kind == "EOF":
            return tokens


def test_keywords_and_names_are_told_apart() -> None:
    """The DSL's keywords, such as enum and i32, are keyword tokens; any other word is a name."""
    tokens = lex_all("enum message optional list string i32 foo_bar")
    assert [token.value for token in tokens[:6]] == ["enum", "message", "optional", "list", "string", "i32"]
    assert [token.kind for token in tokens[:6]] == ["KEYWORD"] * 6
    assert tokens[6].value == "foo_bar"
    assert tokens[6].kind == "IDENT"


def test_integers_including_negative_ones_are_integer_tokens() -> None:
    """Whole numbers, with or without a minus sign, are integer tokens holding the digits as written."""
    assert [token.value for token in lex_all("123 -42 0") if token.kind == "INT"] == ["123", "-42", "0"]


def test_each_punctuation_character_is_a_token_of_its_own_kind() -> None:
    """Brackets of each kind, angle brackets, the comma, the equals sign and the colon each make a token of their own."""
    kinds = [token.kind for token in lex_all("(){}<>,=:[ ]") if token.kind != "EOF"]
    assert kinds == ["LPAREN", "RPAREN", "LBRACE", "RBRACE", "LT", "GT", "COMMA", "EQUAL", "COLON", "LBRACKET", "RBRACKET"]


def test_comments_are_skipped() -> None:
    """Text from # to the end of the line is skipped, whether the line holds nothing else or follows a token."""
    tokens = lex_all("""
        # a line that is only a comment
        message   Foo   # a comment after a token
        end
    """)
    assert [token.value for token in tokens if token.kind != "EOF"] == ["message", "Foo", "end"]


def test_each_token_records_the_line_it_is_on() -> None:
    """Each token holds the number of the line it was found on, counting from one."""
    tokens = lex_all("enum\nmessage\nfoo")
    assert [token.line for token in tokens[:3]] == [1, 2, 3]


def test_an_enum_declaration_is_split_into_the_tokens_the_parser_expects() -> None:
    """A whole enum declaration is split into keyword, name, colon, keyword, brace, then a name, equals sign and integer
    for each entry, and a closing brace."""
    tokens = lex_all("""
        enum Venue : i16 {
            lse = 1
            chix = 2
        }
    """)
    assert [token.kind for token in tokens] == ["KEYWORD", "IDENT", "COLON", "KEYWORD", "LBRACE", "IDENT", "EQUAL", "INT",
                                                "IDENT", "EQUAL", "INT", "RBRACE", "EOF"]


@pytest.mark.parametrize("text", ["@", "@bad"])
def test_a_character_the_grammar_does_not_use_is_refused(text: str) -> None:
    """A character that is not part of any token, such as @, is refused."""
    with pytest.raises(LexError):
        lex_all(text)

# Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
# SPDX-License-Identifier: Apache-2.0
"""Parser for the pubsub_itc_fw DSL code generator."""

from __future__ import annotations
from typing import List

from .lexer import Lexer, Token
from .errors import ParseError
from .ast import (
    DslFile,
    Declaration,
    IncludeDecl,
    TopicDecl,
    EnumDecl,
    EnumEntry,
    EnumRef,
    ExternalTopicDecl,
    FramingDecl,
    MessageDecl,
    Field,
    PrimitiveType,
    StringType,
    BytesType,
    ListType,
    ArrayType,
    ReferenceType,
)


class Parser:
    """Recursive-descent parser that converts DSL source text into an AST."""

    def __init__(self, text: str):
        self.lexer = Lexer(text)
        self.current = self.lexer.next_token()

    # -----------------------------
    # Token helpers
    # -----------------------------

    def _eat(self, kind: str) -> Token:
        if self.current.kind != kind:
            raise ParseError(
                f"Expected {kind}, got {self.current.kind} at "
                f"{self.current.line}:{self.current.column}"
            )
        tok = self.current
        self.current = self.lexer.next_token()
        return tok

    def _accept(self, kind: str) -> bool:
        if self.current.kind == kind:
            self.current = self.lexer.next_token()
            return True
        return False

    def _expect_keyword(self, value: str) -> int:
        """Consume the named keyword token and return its line number."""
        if self.current.kind != "KEYWORD" or self.current.value != value:
            raise ParseError(
                f"Expected keyword '{value}', got {self.current.value} "
                f"at {self.current.line}:{self.current.column}"
            )
        line = self.current.line
        self.current = self.lexer.next_token()
        return line

    # -----------------------------
    # Entry point
    # -----------------------------

    def parse(self) -> DslFile:
        """Parse the full DSL source and return a DslFile AST node."""
        declarations: List[Declaration] = []

        while self.current.kind != "EOF":
            declarations.append(self._parse_declaration())

        return DslFile(declarations)

    # -----------------------------
    # Declarations
    # -----------------------------

    def _parse_declaration(self) -> Declaration:
        if self.current.kind == "KEYWORD" and self.current.value == "include":
            return self._parse_include()

        if self.current.kind == "KEYWORD" and self.current.value == "enum":
            return self._parse_enum()

        if self.current.kind == "KEYWORD" and self.current.value == "framing":
            return self._parse_framing()

        if self.current.kind == "KEYWORD" and self.current.value == "message":
            return self._parse_message()

        if self.current.kind == "KEYWORD" and self.current.value == "topic":
            return self._parse_topic()

        if self.current.kind == "KEYWORD" and self.current.value == "external_topic":
            return self._parse_external_topic()

        raise ParseError(
            f"Unexpected token '{self.current.value}' at "
            f"{self.current.line}:{self.current.column}"
        )

    # -----------------------------
    # Include
    # -----------------------------

    def _parse_include(self) -> IncludeDecl:
        line = self._expect_keyword("include")
        path_tok = self._eat("STRING")
        if not path_tok.value:
            raise ParseError(
                f"Empty include path at {path_tok.line}:{path_tok.column}"
            )
        return IncludeDecl(path=path_tok.value, line=line)

    # -----------------------------
    # Topic
    # -----------------------------

    def _parse_topic(self) -> TopicDecl:
        line = self._expect_keyword("topic")
        name_tok = self._eat("IDENT")
        self._eat("LBRACE")

        members: List[str] = []
        while self.current.kind == "IDENT":
            members.append(self._eat("IDENT").value)
            if not self._accept("COMMA"):
                break  # no separator -> members list ends (trailing comma tolerated)

        self._eat("RBRACE")

        if not members:
            raise ParseError(
                f"topic '{name_tok.value}' at line {line} has no members; "
                f"a topic must list at least one message"
            )

        return TopicDecl(name=name_tok.value, members=members, line=line)

    # -----------------------------
    # External topic
    # -----------------------------

    def _parse_external_topic(self) -> ExternalTopicDecl:
        line = self._expect_keyword("external_topic")
        name_tok = self._eat("IDENT")
        self._eat("LBRACE")
        message_tok = self._eat("IDENT")
        self._accept("COMMA")
        if self.current.kind == "IDENT":
            raise ParseError(
                f"external_topic '{name_tok.value}' at line {line} lists more than one message; "
                f"an external topic carries exactly one message type"
            )
        self._eat("RBRACE")
        return ExternalTopicDecl(name=name_tok.value, message=message_tok.value, line=line)

    # -----------------------------
    # Framing
    # -----------------------------

    def _parse_framing(self) -> FramingDecl:
        line = self._expect_keyword("framing")
        self._eat("LBRACE")
        constants = {}
        while self.current.kind == "IDENT":
            key_tok = self._eat("IDENT")
            self._eat("EQUAL")
            constants[key_tok.value] = int(self._eat("INT").value, 0)
        self._eat("RBRACE")
        return FramingDecl(constants=constants, line=line)

    # -----------------------------
    # Enum
    # -----------------------------

    def _parse_enum(self) -> EnumDecl:
        enum_line = self._expect_keyword("enum")

        name_tok = self._eat("IDENT")
        self._eat("COLON")

        if self.current.kind != "KEYWORD":
            raise ParseError(
                f"Expected type after ':', got {self.current.value} "
                f"at {self.current.line}:{self.current.column}"
            )
        underlying = self.current.value
        if underlying not in {"i8", "i16", "i32", "i64", "char"}:
            raise ParseError(
                f"Invalid enum underlying type '{underlying}' "
                f"at {self.current.line}:{self.current.column}; "
                f"expected i8, i16, i32, i64, or char"
            )
        self.current = self.lexer.next_token()

        self._eat("LBRACE")

        entries: List[EnumEntry] = []
        while self.current.kind == "IDENT":
            entry_tok = self._eat("IDENT")
            self._eat("EQUAL")
            if self.current.kind not in ("INT", "CHAR_LIT"):
                raise ParseError(
                    f"Expected integer or character literal for enum entry value, "
                    f"got {self.current.kind} at {self.current.line}:{self.current.column}"
                )
            value = int(self._eat(self.current.kind).value, 0)
            entries.append(EnumEntry(
                name=entry_tok.value,
                value=value,
                line=entry_tok.line,
            ))

        if self.current.kind == "COMMA":
            raise ParseError(
                f"Unexpected ',' in enum '{name_tok.value}' at "
                f"{self.current.line}:{self.current.column} -- "
                f"enum entries do not use commas as separators"
            )
        self._eat("RBRACE")

        return EnumDecl(
            name=name_tok.value,
            underlying_type=underlying,
            entries=entries,
            line=enum_line,
        )

    # -----------------------------
    # Message
    # -----------------------------

    def _parse_message(self) -> MessageDecl:
        message_line = self._expect_keyword("message")

        name_tok = self._eat("IDENT")

        # A record carried inside an external topic's message has nothing to say here, so the parentheses may be left
        # out. The validator refuses a message of the venue's own that has no id.
        metadata = {}
        if self._accept("LPAREN"):
            metadata = self._parse_metadata()
            self._eat("RPAREN")
        description = self._parse_description()

        fields: List[Field] = []

        while not (self.current.kind == "KEYWORD" and self.current.value == "end"):
            if self.current.kind == "EOF":
                raise ParseError(
                    f"Unexpected EOF while parsing fields for message '{name_tok.value}'"
                )
            fields.append(self._parse_field())

        self._expect_keyword("end")

        return MessageDecl(
            name=name_tok.value,
            metadata=metadata,
            fields=fields,
            line=message_line,
            description=description,
        )

    def _parse_description(self) -> str:
        """The quoted text that may follow a message's heading or a field's name, or nothing."""
        return self._eat("STRING").value if self.current.kind == "STRING" else ""

    # -----------------------------
    # Metadata
    # -----------------------------

    def _parse_metadata_value(self):
        """Parse a metadata value: either an integer literal or EnumName.EntryName."""
        if self.current.kind == "INT":
            return int(self._eat("INT").value, 0)

        if self.current.kind == "IDENT":
            enum_tok = self._eat("IDENT")
            if self.current.kind == "DOT":
                self._eat("DOT")
                entry_tok = self._eat("IDENT")
                return EnumRef(
                    enum_name=enum_tok.value,
                    entry_name=entry_tok.value,
                    line=enum_tok.line,
                )
            raise ParseError(
                f"Expected '.' after enum name '{enum_tok.value}' in metadata "
                f"at {enum_tok.line}:{enum_tok.column}"
            )

        raise ParseError(
            f"Expected integer or EnumName.EntryName in metadata, "
            f"got {self.current.kind} at {self.current.line}:{self.current.column}"
        )

    def _parse_metadata(self) -> dict:
        metadata = {}

        key = self._eat("IDENT").value
        self._eat("EQUAL")
        metadata[key] = self._parse_metadata_value()

        while self._accept("COMMA"):
            key = self._eat("IDENT").value
            self._eat("EQUAL")
            metadata[key] = self._parse_metadata_value()

        return metadata

    # -----------------------------
    # Field
    # -----------------------------

    def _parse_field(self) -> Field:
        optional = False

        if self.current.kind == "KEYWORD" and self.current.value == "optional":
            optional = True
            self.current = self.lexer.next_token()

        field_type = self._parse_type()
        name_tok = self._eat("IDENT")

        return Field(
            name=name_tok.value,
            type=field_type,
            optional=optional,
            line=name_tok.line,
            description=self._parse_description(),
        )

    # -----------------------------
    # Type
    # -----------------------------

    def _parse_type(self):
        tok = self.current

        if tok.kind == "KEYWORD" and tok.value in {
            "i8", "char", "i16", "i32", "i64", "bool", "datetime_ns"
        }:
            self.current = self.lexer.next_token()
            base = PrimitiveType(tok.value)

        elif tok.kind == "KEYWORD" and tok.value == "string":
            self.current = self.lexer.next_token()
            base = StringType()

        elif tok.kind == "KEYWORD" and tok.value == "bytes":
            self.current = self.lexer.next_token()
            base = BytesType()

        elif tok.kind == "KEYWORD" and tok.value == "list":
            self.current = self.lexer.next_token()
            self._eat("LT")
            element_type = self._parse_type()
            self._eat("GT")
            base = ListType(element_type)

        elif tok.kind == "IDENT":
            self.current = self.lexer.next_token()
            base = ReferenceType(name=tok.value, line=tok.line)

        else:
            raise ParseError(
                f"Unexpected type token '{tok.value}' at "
                f"{tok.line}:{tok.column}"
            )

        if self.current.kind == "LBRACKET":
            bracket_line = self.current.line
            self.current = self.lexer.next_token()
            length = int(self._eat("INT").value, 0)
            self._eat("RBRACKET")
            base = ArrayType(element_type=base, length=length, line=bracket_line)

        return base

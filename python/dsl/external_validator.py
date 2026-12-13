# Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
# SPDX-License-Identifier: Apache-2.0
"""The extra rules for a DSL file that declares an external topic.

The messages of such a file are published outside the venue in Avro's encoding, under a schema that other people's
programs depend on (docs/pubsub/oar_external_stream.md, sections 4 to 6). So the file describes only those messages, and
nothing in it may be something Avro cannot express.
"""

from __future__ import annotations

from dataclasses import dataclass
from typing import Dict, Set

from .ast import ArrayType, EnumDecl, ExternalTopicDecl, ListType, MessageDecl, PrimitiveType, ReferenceType, TopicDecl
from .errors import ValidationError

# The entry every enum must begin with, and which the Avro schema names as the enum's default symbol. A program built
# with an older version of the schema is given this value in place of one it does not know.
DEFAULT_ENUM_ENTRY = "Unknown"


@dataclass
class ExternalTopicValidator:
    """Checks the declarations of a file that declares at least one external topic. The ordinary checks, such as that
    every type named is declared, have already been made."""

    external_topics: Dict[str, ExternalTopicDecl]
    topics: Dict[str, TopicDecl]
    messages: Dict[str, MessageDecl]
    enums: Dict[str, EnumDecl]

    def validate(self) -> None:
        """Raises ValidationError at the first rule that is broken."""
        for topic in self.topics.values():
            raise ValidationError(f"line {topic.line}: topic '{topic.name}' is one of the venue's own topics, and cannot be declared "
                                  f"in a file that declares an external topic")

        carried: Set[str] = set()
        for external_topic in self.external_topics.values():
            if external_topic.message not in self.messages:
                raise ValidationError(f"line {external_topic.line}: external topic '{external_topic.name}' carries '{external_topic.message}', "
                                      f"which is not a message declared in this file")
            carried.add(external_topic.message)

        used = set(carried)
        for name in carried:
            self._check_version(self.messages[name])
            self._check_fields(self.messages[name], used)

        for message in self.messages.values():
            if message.name not in used:
                raise ValidationError(f"line {message.line}: no external topic carries message '{message.name}', directly or inside another message")
            if message.name not in carried and message.metadata:
                raise ValidationError(f"line {message.line}: message '{message.name}' is carried only inside another message, so it has no "
                                      f"version or other metadata of its own: the version belongs to the message a topic carries")

        for enum in self.enums.values():
            self._check_enum(enum)

    def _check_version(self, message: MessageDecl) -> None:
        version = message.metadata.get("version")
        if list(message.metadata) != ["version"] or not isinstance(version, int) or version < 1:
            raise ValidationError(f"line {message.line}: message '{message.name}' is carried by an external topic, so it must say which version of "
                                  f"its schema this is, as version=N with N at least 1, and nothing else")

    def _check_fields(self, message: MessageDecl, used: Set[str]) -> None:
        """Check the types of @p message's fields, and of every message carried inside it, adding the names of those
        messages to @p used."""
        for field in message.fields:
            self._check_type(field.type, f"line {field.line}: in message '{message.name}', field '{field.name}'", used)

    def _check_type(self, type_node, where: str, used: Set[str]) -> None:
        if isinstance(type_node, ArrayType):
            raise ValidationError(f"{where}: an external message cannot hold a fixed-length array; use a list")
        if isinstance(type_node, PrimitiveType) and type_node.name == "char":
            raise ValidationError(f"{where}: Avro has no type for a single character; use a string or an enum")
        if isinstance(type_node, ListType):
            self._check_type(type_node.element_type, where, used)
        elif isinstance(type_node, ReferenceType) and type_node.name in self.messages and type_node.name not in used:
            used.add(type_node.name)
            self._check_fields(self.messages[type_node.name], used)

    def _check_enum(self, enum: EnumDecl) -> None:
        """An Avro event holds a symbol's place in the list of symbols, and not the value the DSL gives it. Requiring
        the two to be the same keeps the encoder from having to translate one into the other."""
        if not enum.entries or enum.entries[0].name != DEFAULT_ENUM_ENTRY:
            raise ValidationError(f"line {enum.line}: enum '{enum.name}' must have '{DEFAULT_ENUM_ENTRY}' as its first entry. A program built with "
                                  f"an older version of the schema is given that value in place of one it does not know")
        for position, entry in enumerate(enum.entries):
            if entry.value != position:
                raise ValidationError(f"line {entry.line}: entry '{entry.name}' of enum '{enum.name}' must have the value {position}: the entries of "
                                      f"an enum in an external message are numbered from 0 in order, as Avro numbers them")

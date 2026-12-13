# Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
# SPDX-License-Identifier: Apache-2.0
"""Semantic validation for the pubsub_itc_fw DSL code generator."""

from __future__ import annotations
from typing import Dict, Set, List

from .errors import ValidationError
from .ast import (
    DslFile,
    EnumDecl,
    EnumRef,
    ExternalTopicDecl,
    FramingDecl,
    MessageDecl,
    TopicDecl,
    Field,
    PrimitiveType,
    StringType,
    BytesType,
    ListType,
    ArrayType,
    ReferenceType,
)
from .external_validator import ExternalTopicValidator


class Validator:
    """Validates a parsed DSL AST for semantic correctness."""

    def __init__(self, ast: DslFile):
        self.ast = ast
        self.enums: Dict[str, EnumDecl] = {}
        self.messages: Dict[str, MessageDecl] = {}
        self.topics: Dict[str, TopicDecl] = {}
        self.external_topics: Dict[str, ExternalTopicDecl] = {}
        self._pdu_id_ref_messages: Set[str] = set()  # messages whose id was PduId.X

    # -----------------------------
    # Entry point
    # -----------------------------

    def validate(self, pdu_id_enum: bool = False):
        """Run all validation checks. Raises ValidationError on any violation."""
        self._collect_declarations()
        self._validate_enums()
        self._validate_messages()
        self._validate_no_cycles()
        self._validate_topics()
        if self.external_topics:
            ExternalTopicValidator(self.external_topics, self.topics, self.messages, self.enums).validate()
        if pdu_id_enum:
            self._validate_pdu_id_enum()

    # -----------------------------
    # Collect declarations
    # -----------------------------

    def _collect_declarations(self):
        for decl in self.ast.declarations:
            if isinstance(decl, EnumDecl):
                if decl.name in self.enums or decl.name in self.messages:
                    raise ValidationError(
                        f"line {decl.line}: duplicate declaration name '{decl.name}'"
                    )
                self.enums[decl.name] = decl

            elif isinstance(decl, FramingDecl):
                pass  # no name-collision checks needed for framing constants

            elif isinstance(decl, MessageDecl):
                if decl.name in self.enums or decl.name in self.messages:
                    raise ValidationError(
                        f"line {decl.line}: duplicate declaration name '{decl.name}'"
                    )
                self.messages[decl.name] = decl

            elif isinstance(decl, TopicDecl):
                # Topics live in their own namespace (a topic may legitimately share
                # a name with a message), so uniqueness is checked among topics only.
                if decl.name in self.topics:
                    raise ValidationError(
                        f"line {decl.line}: duplicate topic name '{decl.name}'"
                    )
                self.topics[decl.name] = decl

            elif isinstance(decl, ExternalTopicDecl):
                if decl.name in self.external_topics:
                    raise ValidationError(
                        f"line {decl.line}: duplicate external topic name '{decl.name}'"
                    )
                self.external_topics[decl.name] = decl

            else:
                raise ValidationError(f"Unknown declaration type: {decl}")

    # -----------------------------
    # Enum validation
    # -----------------------------

    def _validate_enums(self):
        for enum in self.enums.values():
            if enum.underlying_type not in {"i8", "i16", "i32", "i64", "char"}:
                raise ValidationError(
                    f"line {enum.line}: enum '{enum.name}' has invalid "
                    f"underlying type '{enum.underlying_type}' "
                    f"(must be i8, i16, i32, i64, or char)"
                )

            seen_values: Set[int] = set()
            for entry in enum.entries:
                if entry.value in seen_values:
                    raise ValidationError(
                        f"line {entry.line}: enum '{enum.name}' has duplicate "
                        f"value {entry.value} (on entry '{entry.name}')"
                    )
                seen_values.add(entry.value)

    # -----------------------------
    # Message validation
    # -----------------------------

    def _refuse_descriptions_outside_an_external_topic(self, msg: MessageDecl):
        """Only the Avro schema of an external topic's message carries descriptions, so anywhere else one would be lost."""
        if self.external_topics:
            return
        for described in [msg, *msg.fields]:
            if described.description:
                raise ValidationError(f"line {described.line}: '{described.name}' has a description. Only the Avro schema of an external "
                                      f"topic's message carries descriptions; use a comment")

    def _validate_messages(self):
        seen_ids: Set[int] = set()

        for msg in self.messages.values():
            self._refuse_descriptions_outside_an_external_topic(msg)
            # The messages of a file that declares an external topic have no id, which ExternalTopicValidator checks.
            if "id" not in msg.metadata and not self.external_topics:
                raise ValidationError(
                    f"line {msg.line}: message '{msg.name}' is missing "
                    f"required metadata 'id'"
                )

            # Resolve any EnumRef metadata values to integers.
            for key, value in msg.metadata.items():
                if isinstance(value, EnumRef):
                    ref = value
                    if ref.enum_name not in self.enums:
                        raise ValidationError(
                            f"line {ref.line}: in message '{msg.name}' metadata '{key}': "
                            f"unknown enum '{ref.enum_name}'"
                        )
                    enum_decl = self.enums[ref.enum_name]
                    entry = next(
                        (e for e in enum_decl.entries if e.name == ref.entry_name),
                        None
                    )
                    if entry is None:
                        raise ValidationError(
                            f"line {ref.line}: in message '{msg.name}' metadata '{key}': "
                            f"enum '{ref.enum_name}' has no entry '{ref.entry_name}'"
                        )
                    if key == "id" and ref.enum_name == "PduId":
                        self._pdu_id_ref_messages.add(msg.name)
                    msg.metadata[key] = entry.value

            message_id = msg.metadata.get("id")
            if message_id is not None:
                if message_id in seen_ids:
                    raise ValidationError(
                        f"line {msg.line}: message '{msg.name}' has duplicate "
                        f"message id {message_id}"
                    )
                seen_ids.add(message_id)

            # A message with no fields encodes as zero bytes, and the framework's PduParser refuses a PDU with an empty
            # payload and closes the connection it arrived on. A message that needs to say nothing more than that it was
            # sent can carry an enum with a single value.
            if not msg.fields:
                raise ValidationError(
                    f"line {msg.line}: message '{msg.name}' has no fields; a message must have at least one, "
                    f"because the framework refuses a PDU with an empty payload. If it needs to say nothing more "
                    f"than that it was sent, give it an enum with a single value"
                )

            for field in msg.fields:
                self._validate_field(field, msg.name)

    def _validate_field(self, field: Field, message_name: str):
        self._validate_type(field.type, field, message_name)

    # -----------------------------
    # Type validation
    # -----------------------------

    def _validate_type(self, type_node, field: Field, message_name: str):
        if isinstance(type_node, PrimitiveType):
            return

        if isinstance(type_node, StringType):
            return

        if isinstance(type_node, BytesType):
            return

        if isinstance(type_node, ListType):
            self._validate_type(type_node.element_type, field, message_name)
            return

        if isinstance(type_node, ArrayType):
            if not isinstance(type_node.element_type, PrimitiveType):
                raise ValidationError(
                    f"line {field.line}: in message '{message_name}', "
                    f"field '{field.name}': array element type must be primitive"
                )
            if type_node.length <= 0:
                raise ValidationError(
                    f"line {field.line}: in message '{message_name}', "
                    f"field '{field.name}': array length must be greater than zero"
                )
            return

        if isinstance(type_node, ReferenceType):
            if type_node.name not in self.messages and type_node.name not in self.enums:
                raise ValidationError(
                    f"line {field.line}: in message '{message_name}', "
                    f"field '{field.name}': unknown type '{type_node.name}'"
                )
            return

        raise ValidationError(
            f"line {field.line}: in message '{message_name}', "
            f"field '{field.name}': unknown type node {type_node}"
        )

    # -----------------------------
    # Topic validation
    # -----------------------------

    def _validate_topics(self):
        """Validate topic groupings.

        Each member must name a known message (not an enum). A message may belong
        to several topics, but must not be listed twice within the same topic.
        """
        for topic in self.topics.values():
            seen_members: Set[str] = set()
            for member in topic.members:
                if member in seen_members:
                    raise ValidationError(
                        f"line {topic.line}: topic '{topic.name}' lists member "
                        f"'{member}' more than once"
                    )
                seen_members.add(member)

                if member not in self.messages:
                    if member in self.enums:
                        raise ValidationError(
                            f"line {topic.line}: topic '{topic.name}' member "
                            f"'{member}' is an enum, not a message"
                        )
                    raise ValidationError(
                        f"line {topic.line}: topic '{topic.name}' references "
                        f"unknown message '{member}'"
                    )

    # -----------------------------
    # PduId-enum validation
    # -----------------------------

    def _validate_pdu_id_enum(self):
        """Validate PduId-registry constraints when --pdu-id-enum is active.

        Requires:
          - A 'PduId' enum must be present in the file.
          - Every message 'id' metadata value must be an EnumRef referencing
            the 'PduId' enum. Bare integers are rejected.
        """
        if "PduId" not in self.enums:
            raise ValidationError(
                "pdu-id-enum mode requires a 'PduId' enum declaration in the DSL file"
            )

        for msg in self.messages.values():
            if msg.name not in self._pdu_id_ref_messages:
                raise ValidationError(
                    f"line {msg.line}: in pdu-id-enum mode, message '{msg.name}' id "
                    f"must reference the PduId enum (e.g. id=PduId.{msg.name}); "
                    f"bare integers are not allowed"
                )

    # -----------------------------
    # Cycle detection
    # -----------------------------

    def _validate_no_cycles(self):
        graph: Dict[str, Set[str]] = {name: set() for name in self.messages}

        for msg in self.messages.values():
            for field in msg.fields:
                self._collect_message_refs(field.type, graph[msg.name])

        visited: Set[str] = set()
        path: List[str] = []

        def dfs(node: str):
            if node in path:
                cycle = " -> ".join(path[path.index(node):] + [node])
                raise ValidationError(
                    f"line {self.messages[node].line}: "
                    f"cyclic message reference detected: {cycle}"
                )
            if node in visited:
                return

            visited.add(node)
            path.append(node)

            for neighbour in graph[node]:
                dfs(neighbour)

            path.pop()

        for name in graph:
            dfs(name)

    def _collect_message_refs(self, type_node, out: Set[str]):
        if isinstance(type_node, ReferenceType) and type_node.name in self.messages:
            out.add(type_node.name)
        elif isinstance(type_node, ListType):
            self._collect_message_refs(type_node.element_type, out)

# Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
# SPDX-License-Identifier: Apache-2.0
"""AST node definitions for the pubsub_itc_fw DSL code generator."""

from __future__ import annotations
from dataclasses import dataclass
from typing import List, Dict, Union


@dataclass
class DslFile:
    """Top-level container holding all declarations in a DSL source file."""

    declarations: List[Declaration]


@dataclass
class Declaration:
    """Base class for all top-level DSL declarations (enums and messages). It has no fields; it is a dataclass, as each
    of its subclasses is, and exists so that a declaration of any kind can be recognised with isinstance."""


@dataclass
class IncludeDecl(Declaration):
    """An `include "path"` directive.

    Resolved (and removed) by the loader before validation: the loader replaces
    each IncludeDecl with the declarations of the included file. IncludeDecl nodes
    therefore never reach the validator or a generator.
    """

    path: str
    line: int = 0


@dataclass
class TopicDecl(Declaration):
    """A `topic NAME { Msg, ... }` grouping: a named set of member messages.

    Topics are the pub/sub catalog layer over the message schema. A message may
    belong to more than one topic; topic names are unique. Members are recorded
    as message names and resolved to their pdu ids by the topics generator (which
    runs after validation, so the referenced messages' ids are already integers).
    """

    name: str
    members: List[str]
    line: int = 0


@dataclass
class ExternalTopicDecl(Declaration):
    """An `external_topic NAME { Msg }` declaration: a topic of the external messaging system, and the one message type
    it carries.

    A file that declares an external topic describes messages that are published outside the venue in Avro's encoding.
    Its messages have no `id`, because they are never sent as PDUs (see external_validator.py).
    """

    name: str
    message: str
    line: int = 0


@dataclass
class EnumEntry:
    """A single name/value pair within an enum declaration."""

    name: str
    value: int
    line: int = 0


@dataclass
class EnumDecl(Declaration):
    """An enum declaration with an underlying integer type and a list of entries."""

    name: str
    underlying_type: str  # "i8", "i16", "i32", "i64"
    entries: List[EnumEntry]
    line: int = 0


@dataclass
class EnumRef:
    """An unresolved reference to an enum entry used as a metadata value.

    Produced by the parser when metadata contains EnumName.EntryName instead
    of a bare integer literal. Resolved to an integer by the validator.
    """

    enum_name: str
    entry_name: str
    line: int = 0


# A metadata value is either a resolved integer or an unresolved enum reference.
MetadataValue = Union[int, EnumRef]


@dataclass
class FramingDecl(Declaration):
    """A framing block declaring wire-level protocol constants (canary, header size, etc.)."""

    constants: Dict[str, int]
    line: int = 0


@dataclass
class MessageDecl(Declaration):
    """A message declaration with metadata (e.g. id, version) and a list of fields."""

    name: str
    metadata: Dict[str, MetadataValue]  # values resolved to int by validator
    fields: List[Field]
    line: int = 0
    description: str = ""  # for the people who read the Avro schema; only in a file that declares an external topic


@dataclass
class Field:
    """A single field within a message declaration."""

    name: str
    type: Type
    optional: bool = False
    line: int = 0
    description: str = ""  # as a message's


@dataclass
class Type:
    """Base class for all DSL type nodes. It has no fields; it is a dataclass, as each of its subclasses is, and exists
    so that a type of any kind can be recognised with isinstance."""


@dataclass
class PrimitiveType(Type):
    """A primitive scalar type: i8, i16, i32, i64, bool, or datetime_ns."""

    name: str


@dataclass
class StringType(Type):
    """A variable-length UTF-8 string type."""


@dataclass
class BytesType(Type):
    """A variable-length raw byte sequence."""


@dataclass
class ListType(Type):
    """A variable-length list of elements of a given type."""

    element_type: Type


@dataclass
class ArrayType(Type):
    """A fixed-length array of primitive elements."""

    element_type: PrimitiveType
    length: int
    line: int = 0


@dataclass
class ReferenceType(Type):
    """A reference to a named message or enum declaration."""

    name: str
    line: int = 0

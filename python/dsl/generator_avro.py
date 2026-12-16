# Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
# SPDX-License-Identifier: Apache-2.0
"""Generators for the messages of external topics: the Avro schema of each, and a C++ header that encodes them.

Both come from a validated DSL file that declares at least one external topic (docs/pubsub/oar_external_stream.md,
section 5). The encoder writes Avro's binary encoding through external_messaging::AvroBinaryWriter, so the venue does not
depend on the Avro C++ library.
"""

from __future__ import annotations

import json
from dataclasses import dataclass
from typing import Any, Dict, List, Set, Type as ClassOf, TypeVar

from .ast import BytesType, Declaration, DslFile, EnumDecl, ExternalTopicDecl, ListType, MessageDecl, PrimitiveType, ReferenceType, StringType
from .external_validator import DEFAULT_ENUM_ENTRY
from .file_header import emit_generated_file_notice, emit_include_guard_and_standard_headers
from .loop_nesting import LoopNesting
from .primitive_types import CPP_TYPE

# The Avro type of each DSL primitive. An Avro int is 32 bits and a long 64, and both have the same encoding.
AVRO_TYPE: Dict[str, str] = {
    "i8": "int",
    "i16": "int",
    "i32": "int",
    "i64": "long",
    "bool": "boolean",
    "datetime_ns": "long",
}

DeclarationKind = TypeVar("DeclarationKind", bound=Declaration)


def _declared(tree: DslFile, kind: ClassOf[DeclarationKind]) -> List[DeclarationKind]:
    """The declarations of @p kind in @p tree, in the order they were written."""
    return [declaration for declaration in tree.declarations if isinstance(declaration, kind)]


@dataclass
class AvroSchemaGenerator:
    """Writes the Avro schema of each message that an external topic carries."""

    avro_namespace: str
    source: str  # the DSL file's name, which the schema says it was made from. Not its path, which may change

    def _where_made_from(self) -> str:
        """What the schema says of itself, for someone who has only the schema."""
        return f"Generated from {self.source}; do not edit."

    def emit(self, tree: DslFile) -> Dict[str, str]:
        """The schema, as JSON text, of each message an external topic carries, by the message's name. The text holds
        no date and nothing else that changes from one build to the next, so it can be compared with a released
        schema."""
        definitions: Dict[str, Any] = {declaration.name: declaration for declaration in tree.declarations
                                       if isinstance(declaration, (EnumDecl, MessageDecl))}
        schemas: Dict[str, str] = {}
        for topic in _declared(tree, ExternalTopicDecl):
            record = self._named_type(definitions[topic.message], definitions, set())
            # The namespace is given once, on the outermost record, and applies to every type named inside it.
            schema = {"type": "record", "name": record["name"], "namespace": self.avro_namespace,
                      "doc": f"{record.get('doc', '')} {self._where_made_from()}".strip(), "fields": record["fields"]}
            schemas[topic.message] = json.dumps(schema, indent=2) + "\n"
        return schemas

    @staticmethod
    def emit_topics(tree: DslFile) -> str:
        """A TOML file that lists each external topic, with the message it carries and the version declared for that message. A deployment
        learns from it which schema belongs to a topic."""
        versions = {message.name: message.metadata["version"] for message in _declared(tree, MessageDecl) if "version" in message.metadata}
        lines = ["# The topics of the external messaging system. Generated; do not edit."]
        for topic in _declared(tree, ExternalTopicDecl):
            lines += ["", "[[topics]]", f'name = "{topic.name}"', f'message = "{topic.message}"', f"version = {versions[topic.message]}"]
        return "\n".join(lines) + "\n"

    def _named_type(self, declaration: Any, definitions: Dict[str, Any], defined: Set[str]) -> Any:
        """The schema of an enum or a message: its whole definition the first time it is met, and its name after that,
        because Avro allows a name to be defined only once in a schema."""
        if declaration.name in defined:
            return declaration.name
        defined.add(declaration.name)
        if isinstance(declaration, EnumDecl):
            return {"type": "enum", "name": declaration.name, "symbols": [entry.name for entry in declaration.entries],
                    "default": DEFAULT_ENUM_ENTRY}
        fields = []
        for field in declaration.fields:
            field_type = self._type(field.type, definitions, defined)
            if field.optional:
                # Avro requires a union's default to be of its first type, so null comes first.
                entry = {"name": field.name, "type": ["null", field_type], "default": None}
            elif isinstance(field.type, ListType):
                entry = {"name": field.name, "type": field_type, "default": []}
            else:
                entry = {"name": field.name, "type": field_type}
            # Avro's attribute for text that programs ignore and people read.
            fields.append({**entry, "doc": field.description} if field.description else entry)
        described = {"doc": declaration.description} if declaration.description else {}
        return {"type": "record", "name": declaration.name, **described, "fields": fields}

    def _type(self, type_node: Any, definitions: Dict[str, Any], defined: Set[str]) -> Any:
        if isinstance(type_node, PrimitiveType):
            return AVRO_TYPE[type_node.name]
        if isinstance(type_node, StringType):
            return "string"
        if isinstance(type_node, BytesType):
            return "bytes"
        if isinstance(type_node, ListType):
            return {"type": "array", "items": self._type(type_node.element_type, definitions, defined)}
        return self._named_type(definitions[type_node.name], definitions, defined)


class AvroEncoderGenerator:
    """Writes the C++ header that holds the external topics, a struct for each message, and the function that encodes
    each in Avro's binary encoding."""

    def __init__(self, namespace: str, schemas: Dict[str, str]):
        """schemas is what AvroSchemaGenerator.emit() returned for the same file. Each is put in the header, so that a program can check
        that a schema registry holds the one it was built with."""
        self._namespace = namespace
        self._schemas = schemas
        self._lines: List[str] = []
        self._enums: Set[str] = set()

    def emit(self, tree: DslFile) -> str:
        """The text of the header."""
        self._lines = []
        self._enums = {enum.name for enum in _declared(tree, EnumDecl)}
        write = self._lines.append

        emit_generated_file_notice(write)
        emit_include_guard_and_standard_headers(write, ("cstdint", "optional", "string_view", "vector"))
        write("#include <external_messaging/AvroBinaryWriter.hpp>")
        write("")
        write(f"namespace {self._namespace} {{")
        write("")
        self._emit_topics(_declared(tree, ExternalTopicDecl))
        for enum in _declared(tree, EnumDecl):
            self._emit_enum(enum)
        for message in self._inner_messages_first(_declared(tree, MessageDecl)):
            self._emit_struct(message)
            self._emit_append(message)
        write("} // namespaces")
        write("")
        return "\n".join(self._lines)

    def _emit_topics(self, topics: List[ExternalTopicDecl]) -> None:
        write = self._lines.append
        write("/// The topics of the external messaging system that the venue's programs may use.")
        write("enum class ExternalTopic : int32_t {")
        for position, topic in enumerate(topics):
            write(f"    {topic.name} = {position}, ///< Carries {topic.message}.")
        write("};")
        write("")
        write("[[nodiscard]] inline constexpr std::string_view to_string(ExternalTopic topic) {")
        write("    switch (topic) {")
        for topic in topics:
            write(f"        case ExternalTopic::{topic.name}:")
            write(f'            return "{topic.name}";')
        write("    }")
        write('    return "<unknown>";')
        write("}")
        write("")

    def _emit_enum(self, enum: EnumDecl) -> None:
        write = self._lines.append
        write(f"enum class {enum.name} : int32_t {{")
        for entry in enum.entries:
            write(f"    {entry.name} = {entry.value},")
        write("};")
        write("")

    def _inner_messages_first(self, messages: List[MessageDecl]) -> List[MessageDecl]:
        """@p messages with each one after every message it holds, because C++ needs a struct to be complete before
        another can hold it."""
        by_name = {message.name: message for message in messages}
        ordered: Dict[str, MessageDecl] = {}

        def add(message: MessageDecl) -> None:
            if message.name in ordered:
                return
            for field in message.fields:
                element = field.type
                while isinstance(element, ListType):
                    element = element.element_type
                if isinstance(element, ReferenceType) and element.name in by_name:
                    add(by_name[element.name])
            ordered[message.name] = message

        for message in messages:
            add(message)
        return list(ordered.values())

    def _emit_struct(self, message: MessageDecl) -> None:
        write = self._lines.append
        write("/// The text a string holds is not copied, so it must stay where it is until the message has been encoded.")
        write(f"struct {message.name} {{")
        if "version" in message.metadata:
            write(f'    static constexpr std::string_view schema_name = "{message.name}";')
            write(f"    static constexpr int32_t schema_version = {message.metadata['version']};")
            if message.name in self._schemas:
                write("    /// The message's Avro schema.")
                write(f'    static constexpr std::string_view avro_schema = R"avro({self._schemas[message.name]})avro";')
            write("")
        for field in message.fields:
            cpp_type = self._cpp_type(field.type)
            write(f"    std::optional<{cpp_type}> {field.name}{{}};" if field.optional else f"    {cpp_type} {field.name}{{}};")
        write("};")
        write("")

    def _cpp_type(self, type_node: Any) -> str:
        if isinstance(type_node, PrimitiveType):
            return CPP_TYPE[type_node.name]
        if isinstance(type_node, (StringType, BytesType)):
            return "std::string_view"
        if isinstance(type_node, ListType):
            return f"std::vector<{self._cpp_type(type_node.element_type)}>"
        return type_node.name

    def _emit_append(self, message: MessageDecl) -> None:
        write = self._lines.append
        write("/// Adds @p message, in Avro's binary encoding of its schema, to what @p writer writes to.")
        write(f"inline void append_avro(external_messaging::AvroBinaryWriter& writer, const {message.name}& message) {{")
        for field in message.fields:
            if not field.optional:
                self._emit_value(field.type, f"message.{field.name}", LoopNesting("    "))
                continue
            # A union is written as the position of the type it holds, null being 0, followed by the value.
            write(f"    if (message.{field.name}.has_value()) {{")
            write("        writer.append_integer(1);")
            # Calling a member function of the value needs brackets round the dereference, and only a list's is called.
            value = f"(*message.{field.name})" if isinstance(field.type, ListType) else f"*message.{field.name}"
            self._emit_value(field.type, value, LoopNesting("        "))
            write("    } else {")
            write("        writer.append_integer(0);")
            write("    }")
        write("}")
        write("")

    def _emit_value(self, type_node: Any, value: str, nesting: LoopNesting) -> None:
        """Write the statements that encode @p value, a C++ expression of the type @p type_node describes."""
        write = self._lines.append
        indent = nesting.indent
        if isinstance(type_node, (StringType, BytesType)):
            write(f"{indent}writer.append_text({value});")
        elif isinstance(type_node, ListType):
            # An array is written as blocks, each a count followed by that many elements, ending with a block of none.
            element = f"element_{nesting.loop_variable}"
            write(f"{indent}if (!{value}.empty()) {{")
            write(f"{indent}    writer.append_integer(static_cast<int64_t>({value}.size()));")
            write(f"{indent}    for (const auto& {element} : {value}) {{")
            self._emit_value(type_node.element_type, element, nesting.inner("        "))
            write(f"{indent}    }}")
            write(f"{indent}}}")
            write(f"{indent}writer.append_integer(0);")
        elif isinstance(type_node, ReferenceType):
            if type_node.name in self._enums:
                write(f"{indent}writer.append_integer(static_cast<int64_t>({value}));")
            else:
                write(f"{indent}append_avro(writer, {value});")
        elif type_node.name == "bool":
            write(f"{indent}writer.append_boolean({value});")
        else:
            write(f"{indent}writer.append_integer({value});")

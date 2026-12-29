# Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
# SPDX-License-Identifier: Apache-2.0
"""Java code generator for the pubsub_itc_fw DSL."""

from __future__ import annotations

from dataclasses import dataclass, field as dataclass_field
from typing import Dict, List, Set

from .ast import (
    ArrayType,
    BytesType,
    DslFile,
    EnumDecl,
    Field,
    FramingDecl,
    ListType,
    MessageDecl,
    PrimitiveType,
    ReferenceType,
    StringType,
)
from .file_header import emit_generated_file_notice
from .primitive_types import WIRE_SIZE_IN_BYTES


@dataclass
class JavaGenerator:
    """Generates a Java source file from a validated DSL AST.

    The generated file contains a single public final outer class acting as a
    namespace container for:
      - One public static final class per DSL enum declaration, with a constant for each entry.
        It is a class rather than a Java enum so that it can also hold a value the definition
        does not list, as the C++ and Python code do: a message from a peer with a newer
        definition decodes and encodes again unchanged, and firstInvalidField() says that
        the value is not one this definition allows.
      - One public static final inner class per DSL message, with:
          - Public fields with zero/empty defaults
          - static encodedSize(MsgType) -> int
          - static encode(MsgType, ByteBuffer) -> int  (bytes written, or -1)
          - static decode(ByteBuffer) -> MsgType | null
          - package-private static _decodeFields(ByteBuffer) for nested calls

    Wire format is little-endian throughout, matching the C++ generator.
    ByteBuffer.order(ByteOrder.LITTLE_ENDIAN) is applied at the start of every
    encode and decode call.
    """

    class_name: str
    package_name: str = ""

    # Per-emit enum lookup tables, populated at the start of emit(). Declared as
    # non-init fields (not constructor arguments) so they are proper instance
    # attributes threaded through the emit helpers as pass context.
    _enum_names: Set[str] = dataclass_field(default_factory=set, init=False, repr=False)
    _enum_decls: Dict[str, EnumDecl] = dataclass_field(default_factory=dict, init=False, repr=False)
    _message_decls: Dict[str, MessageDecl] = dataclass_field(default_factory=dict, init=False, repr=False)
    # The lines of the Java source being generated. emit() clears them and joins them; every helper adds to them with _write.
    _lines: List[str] = dataclass_field(default_factory=list, init=False, repr=False)

    # ------------------------------------------------------------------
    # Public entry point
    # ------------------------------------------------------------------


    def _write(self, line: str) -> None:
        """Adds @p line to the Java source being generated."""
        self._lines.append(line)
    def emit(self, ast: DslFile) -> str:
        """Generate and return the complete Java source file as a string."""
        self._lines.clear()

        self._emit_preamble()
        if self.package_name:
            self._write(f"package {self.package_name};")
            self._write("")
        self._write("import java.nio.ByteBuffer;")
        self._write("import java.nio.ByteOrder;")
        self._write("import java.nio.charset.StandardCharsets;")
        self._write("")
        self._write(f"public final class {self.class_name} {{")
        self._write("")
        self._emit_checked_count()
        self._write("")

        self._enum_names = {d.name for d in ast.declarations if isinstance(d, EnumDecl)}
        self._enum_decls = {
            d.name: d for d in ast.declarations if isinstance(d, EnumDecl)
        }

        self._message_decls = {
            d.name: d for d in ast.declarations if isinstance(d, MessageDecl)
        }

        for decl in ast.declarations:
            if isinstance(decl, FramingDecl):
                self._emit_framing(decl)
                self._write("")

        for decl in ast.declarations:
            if isinstance(decl, EnumDecl):
                self._emit_enum(decl)
                self._write("")

        for decl in ast.declarations:
            if isinstance(decl, MessageDecl):
                self._emit_message(decl)
                self._write("")

        self._write(f"}} // class {self.class_name}")
        self._write("")
        return "\n".join(self._lines)

    # ------------------------------------------------------------------
    # Preamble
    # ------------------------------------------------------------------

    def _emit_preamble(self) -> None:
        emit_generated_file_notice(self._write)

    # ------------------------------------------------------------------
    # Framing
    # ------------------------------------------------------------------

    def _emit_framing(self, framing: FramingDecl) -> None:
        const_names: Dict[str, str] = {}
        for key, value in framing.constants.items():
            const_name = key.upper()
            formatted = f"0x{value:08X}" if value > 0xFFFF else str(value)
            self._write(f"    public static final int {const_name} = {formatted};")
            const_names[key] = const_name
        self._write("")
        self._emit_frame_header_codec(const_names)

    def _emit_frame_header_codec(self, const_names: Dict[str, str]) -> None:
        canary = const_names.get("pdu_canary", "PDU_CANARY")
        version = const_names.get("pdu_version", "PDU_VERSION")
        self._write("    public static void writeHeader(ByteBuffer buf, int pduId, int payloadLength) {")
        self._write("        buf.order(ByteOrder.BIG_ENDIAN);")
        self._write("        buf.putInt(payloadLength);")
        self._write("        buf.putShort((short) pduId);")
        self._write(f"        buf.put((byte) {version});")
        self._write("        buf.put((byte) 0);")
        self._write("        buf.putLong(0L);")
        self._write(f"        buf.putInt({canary});")
        self._write("        buf.putInt(0);")
        self._write("    }")
        self._write("")
        self._write("    public static int[] readHeader(ByteBuffer buf) throws java.io.IOException {")
        self._write("        buf.order(ByteOrder.BIG_ENDIAN);")
        self._write("        int payloadLength = buf.getInt();")
        self._write("        int pduId = Short.toUnsignedInt(buf.getShort());")
        self._write("        buf.get();")
        self._write("        buf.get();")
        self._write("        buf.getLong();")
        self._write("        int receivedCanary = buf.getInt();")
        self._write(f"        if (receivedCanary != {canary}) {{")
        self._write("            throw new java.io.IOException(String.format(")
        self._write(f'                "PDU canary mismatch: expected 0x%08X, got 0x%08X", {canary}, receivedCanary));')
        self._write("        }")
        self._write("        return new int[]{pduId, payloadLength};")
        self._write("    }")

    # ------------------------------------------------------------------
    # Enum
    # ------------------------------------------------------------------

    def _emit_enum(self, enum: EnumDecl) -> None:
        value_type = "long" if enum.underlying_type == "i64" else "int"
        name = enum.name
        # A 64-bit value needs Java's L suffix; without it, a value outside the 32-bit range does not compile.
        suffix = "L" if value_type == "long" else ""
        self._write(f"    public static final class {name} {{")
        for entry in enum.entries:
            self._write(f'        public static final {name} {entry.name} = new {name}({entry.value}{suffix}, "{entry.name}");')
        listed = ", ".join(entry.name for entry in enum.entries)
        self._write(f"        private static final {name}[] LISTED = {{{listed}}};")
        self._write(f"        public final {value_type} value;")
        self._write("        // The entry's name, or null for a value the definition does not list.")
        self._write("        private final String entryName;")
        self._write(f"        private {name}({value_type} v, String n) {{ this.value = v; this.entryName = n; }}")
        self._write("        // The listed constant for v, so that == against a constant works; otherwise a new object holding v.")
        self._write("        // Never null: a value the definition does not list is kept, and isListed() says so.")
        self._write(f"        public static {name} fromValue({value_type} v) {{")
        self._write(f"            for ({name} e : LISTED) {{ if (e.value == v) return e; }}")
        self._write(f"            return new {name}(v, null);")
        self._write("        }")
        self._write("        public boolean isListed() { return entryName != null; }")
        self._write(f"        public static {name}[] values() {{ return LISTED.clone(); }}")
        self._write("        public static int wireSize() {")
        self._write(f"            return {self._primitive_wire_size(enum.underlying_type)};")
        self._write("        }")
        self._write("        @Override")
        self._write(f"        public boolean equals(Object other) {{ return other instanceof {name} && (({name}) other).value == value; }}")
        self._write("        @Override")
        self._write("        public int hashCode() { return Long.hashCode(value); }")
        self._write("        @Override")
        self._write(f'        public String toString() {{ return entryName != null ? entryName : "{name}(" + value + ")"; }}')
        self._write("    }")

    # ------------------------------------------------------------------
    # Counts read from a message
    # ------------------------------------------------------------------

    def _emit_checked_count(self) -> None:
        """Emit the function every decoder reads a count or a length with, before it makes an array of that size.

        A message holding an impossible count is refused as one that ends too soon is: decode() returns null.
        """
        self._write("    // Reads a count, and refuses one that is negative or that the bytes left in the message could not hold.")
        self._write("    private static int checkedCount(ByteBuffer buf, int smallestElementSize) {")
        self._write("        int count = buf.getInt();")
        self._write("        if (count < 0 || (long) count * smallestElementSize > buf.remaining()) {")
        self._write("            throw new java.nio.BufferUnderflowException();")
        self._write("        }")
        self._write("        return count;")
        self._write("    }")

    def _smallest_wire_size(self, type_node) -> int:
        """The fewest bytes a value of the given type can take in a message, and at least 1, which bounds every count."""
        if isinstance(type_node, PrimitiveType):
            return self._primitive_wire_size(type_node.name)
        if isinstance(type_node, (StringType, BytesType, ListType)):
            return 4
        if isinstance(type_node, ArrayType):
            return max(1, type_node.length * self._primitive_wire_size(type_node.element_type.name))
        if type_node.name in self._enum_names:
            return self._primitive_wire_size(self._enum_decls[type_node.name].underlying_type)
        fields = self._message_decls[type_node.name].fields
        return max(1, sum(1 if field.optional else self._smallest_wire_size(field.type) for field in fields))

    # ------------------------------------------------------------------
    # Message class
    # ------------------------------------------------------------------

    def _emit_message(self, msg: MessageDecl) -> None:
        self._write(f"    public static final class {msg.name} {{")
        if "id" in msg.metadata:
            self._write(f"        public static final int PDU_ID = {msg.metadata['id']};")
        if "version" in msg.metadata:
            self._write(f"        public static final int PDU_VERSION = {msg.metadata['version']};")
        if "id" in msg.metadata or "version" in msg.metadata:
            self._write("")
        for field in msg.fields:
            if field.optional:
                self._write(f"        public boolean has_{field.name} = false;")
            java_type = self._java_type(field.type)
            default = self._java_default(field.type)
            self._write(f"        public {java_type} {field.name} = {default};")
        self._write("")
        self._emit_encoded_size(msg)
        self._write("")
        self._emit_encode(msg)
        self._write("")
        self._emit_decode_public(msg)
        self._write("")
        self._emit_decode_fields(msg)
        self._write("")
        self._emit_message_to_string(msg)
        self._write("")
        self._emit_first_invalid_field(msg)
        self._write("    }")

    # ------------------------------------------------------------------
    # firstInvalidField, as the C++ and Python generators write it
    # ------------------------------------------------------------------

    def _emit_first_invalid_field(self, msg: MessageDecl) -> None:
        """Emit firstInvalidField(): the name of the first field whose value the definition does not allow, or null.

        The same rules as the C++ first_invalid_field and the Python first_invalid_field(): a required string must
        not be empty, an enum must hold a value its definition lists, and a nested message, or a list of messages or
        enums, is checked element by element, naming the field inside the nested message. An optional field is
        checked only when it is present.
        """
        self._write("        // The name of the first field whose value the definition does not allow, or null if every one is allowed.")
        self._write("        public String firstInvalidField() {")
        for field in msg.fields:
            self._emit_validity_check(field)
        self._write("            return null;")
        self._write("        }")

    def _emit_validity_check(self, field: Field) -> None:
        name = field.name
        type_node = field.type
        guard = f"has_{name} && " if field.optional else ""
        if isinstance(type_node, StringType):
            if not field.optional:
                self._write(f"            if ({name} == null || {name}.isEmpty()) return \"{name}\";")
        elif isinstance(type_node, ReferenceType):
            if type_node.name in self._enum_names:
                self._write(f"            if ({guard}({name} == null || !{name}.isListed())) return \"{name}\";")
            else:
                self._write(f"            if ({guard}{name} != null && {name}.firstInvalidField() != null) return {name}.firstInvalidField();")
        elif isinstance(type_node, ListType):
            element = type_node.element_type
            if isinstance(element, ReferenceType):
                self._write(f"            if ({guard}{name} != null) {{")
                self._write(f"                for ({element.name} element : {name}) {{")
                if element.name in self._enum_names:
                    self._write(f"                    if (element == null || !element.isListed()) return \"{name}\";")
                else:
                    self._write("                    if (element != null && element.firstInvalidField() != null) return element.firstInvalidField();")
                self._write("                }")
                self._write("            }")

    # ------------------------------------------------------------------
    # toString (structured debug dump)
    # ------------------------------------------------------------------

    def _emit_message_to_string(self, msg: MessageDecl) -> None:
        """Emit a toString() that dumps the message as a field=value string.

        The generator knows every field, its type and its optionality, so the dump
        stays in step with the DSL automatically. StringBuilder.append already
        renders primitives, enums (their name) and nested messages (their
        toString); only byte[] and arrays are special-cased.
        """
        self._write("        @Override")
        self._write("        public String toString() {")
        self._write(f'            StringBuilder sb = new StringBuilder("{msg.name}{{");')
        for field in msg.fields:
            indent = "            "
            if field.optional:
                self._write(f"            if (has_{field.name}) {{")
                indent = "                "
            self._emit_to_string_field(field, indent)
            if field.optional:
                self._write("            }")
        self._write('            sb.append(" }");')
        self._write("            return sb.toString();")
        self._write("        }")

    def _emit_to_string_field(self, field: Field, indent: str) -> None:
        """Emit the StringBuilder append for one field, dispatched on its type."""
        name = field.name
        if isinstance(field.type, BytesType):
            self._write(f'{indent}sb.append(" {name}=bytes(").append({name}.length).append(")");')
        elif isinstance(field.type, (ListType, ArrayType)):
            self._write(f'{indent}sb.append(" {name}=").append(java.util.Arrays.toString({name}));')
        else:
            self._write(f'{indent}sb.append(" {name}=").append({name});')

    # ------------------------------------------------------------------
    # encodedSize
    # ------------------------------------------------------------------

    def _emit_encoded_size(self, msg: MessageDecl) -> None:
        self._write(f"        public static int encodedSize({msg.name} msg) {{")
        self._write("            int total = 0;")
        for field in msg.fields:
            self._emit_size_for_field(field, "            ")
        self._write("            return total;")
        self._write("        }")

    def _emit_size_for_field(self, field: Field, indent: str) -> None:
        name = field.name
        if field.optional:
            self._write(f"{indent}total += 1;")
            self._write(f"{indent}if (msg.has_{name}) {{")
            self._emit_size_for_type(field.type, f"msg.{name}", indent + "    ")
            self._write(f"{indent}}}")
        else:
            self._emit_size_for_type(field.type, f"msg.{name}", indent)

    def _emit_size_for_type(self, type_node, expr: str, indent: str) -> None:
        if isinstance(type_node, PrimitiveType):
            self._write(f"{indent}total += {self._primitive_wire_size(type_node.name)};")
        elif isinstance(type_node, StringType):
            self._write(f"{indent}total += 4 + {expr}.getBytes(StandardCharsets.UTF_8).length;")
        elif isinstance(type_node, BytesType):
            self._write(f"{indent}total += 4 + {expr}.length;")
        elif isinstance(type_node, ArrayType):
            elem_size = self._primitive_wire_size(type_node.element_type.name)
            self._write(f"{indent}total += {elem_size} * {type_node.length};")
        elif isinstance(type_node, ListType):
            self._emit_size_for_list(type_node, expr, indent=indent)
        elif isinstance(type_node, ReferenceType):
            if type_node.name in self._enum_names:
                wire_size = self._primitive_wire_size(self._enum_decls[type_node.name].underlying_type)
                self._write(f"{indent}total += {wire_size};")
            else:
                self._write(f"{indent}total += {type_node.name}.encodedSize({expr});")
        else:
            raise RuntimeError(f"Unknown type in Java encodedSize: {type_node}")

    def _emit_size_for_list(
            self, list_type: ListType, expr: str, *,
            indent: str, loop_var: str = "i") -> None:
        next_var = chr(ord(loop_var) + 1) if loop_var < "z" else loop_var + "_"
        inner = indent + "    "
        self._write(f"{indent}total += 4;")
        elem_type = list_type.element_type
        if isinstance(elem_type, PrimitiveType):
            self._write(f"{indent}total += {self._primitive_wire_size(elem_type.name)} * {expr}.length;")
        elif isinstance(elem_type, StringType):
            self._write(f"{indent}for (int {loop_var} = 0; {loop_var} < {expr}.length; {loop_var}++) {{")
            self._write(f"{inner}total += 4 + {expr}[{loop_var}].getBytes(StandardCharsets.UTF_8).length;")
            self._write(f"{indent}}}")
        elif isinstance(elem_type, BytesType):
            self._write(f"{indent}for (int {loop_var} = 0; {loop_var} < {expr}.length; {loop_var}++) {{")
            self._write(f"{inner}total += 4 + {expr}[{loop_var}].length;")
            self._write(f"{indent}}}")
        elif isinstance(elem_type, ReferenceType):
            if elem_type.name in self._enum_names:
                wire_size = self._primitive_wire_size(self._enum_decls[elem_type.name].underlying_type)
                self._write(f"{indent}total += {wire_size} * {expr}.length;")
            else:
                self._write(f"{indent}for (int {loop_var} = 0; {loop_var} < {expr}.length; {loop_var}++) {{")
                self._write(f"{inner}total += {elem_type.name}.encodedSize({expr}[{loop_var}]);")
                self._write(f"{indent}}}")
        elif isinstance(elem_type, ListType):
            self._write(f"{indent}for (int {loop_var} = 0; {loop_var} < {expr}.length; {loop_var}++) {{")
            self._emit_size_for_list(elem_type, f"{expr}[{loop_var}]", indent=inner, loop_var=next_var)
            self._write(f"{indent}}}")
        else:
            raise RuntimeError(f"Unknown list element type in Java size: {elem_type}")

    # ------------------------------------------------------------------
    # encode
    # ------------------------------------------------------------------

    def _emit_encode(self, msg: MessageDecl) -> None:
        self._write(f"        public static int encode({msg.name} msg, ByteBuffer buf) {{")
        self._write("            buf.order(ByteOrder.LITTLE_ENDIAN);")
        self._write("            int needed = encodedSize(msg);")
        self._write("            if (buf.remaining() < needed) return -1;")
        self._write("            int startPos = buf.position();")
        for field in msg.fields:
            self._emit_encode_field(field, "            ")
        self._write("            return buf.position() - startPos;")
        self._write("        }")

    def _emit_encode_field(self, field: Field, indent: str) -> None:
        name = field.name
        if field.optional:
            self._write(f"{indent}buf.put(msg.has_{name} ? (byte) 1 : (byte) 0);")
            self._write(f"{indent}if (msg.has_{name}) {{")
            self._emit_encode_type(field.type, f"msg.{name}", indent + "    ")
            self._write(f"{indent}}}")
        else:
            self._emit_encode_type(field.type, f"msg.{name}", indent)

    def _emit_encode_type(self, type_node, expr: str, indent: str) -> None:
        if isinstance(type_node, PrimitiveType):
            self._write(f"{indent}{self._emit_buf_put(type_node.name, expr)};")
        elif isinstance(type_node, StringType):
            self._write(f"{indent}{{")
            inner = indent + "    "
            self._write(f"{inner}byte[] _strBytes = {expr}.getBytes(StandardCharsets.UTF_8);")
            self._write(f"{inner}buf.putInt(_strBytes.length);")
            self._write(f"{inner}buf.put(_strBytes);")
            self._write(f"{indent}}}")
        elif isinstance(type_node, BytesType):
            self._write(f"{indent}buf.putInt({expr}.length);")
            self._write(f"{indent}buf.put({expr});")
        elif isinstance(type_node, ArrayType):
            elem_name = type_node.element_type.name
            self._write(f"{indent}for (int _i = 0; _i < {type_node.length}; _i++) {{")
            self._write(f"{indent}    {self._emit_buf_put(elem_name, expr + '[_i]')};")
            self._write(f"{indent}}}")
        elif isinstance(type_node, ListType):
            self._emit_encode_list(type_node, expr, indent=indent)
        elif isinstance(type_node, ReferenceType):
            if type_node.name in self._enum_names:
                underlying = self._enum_decls[type_node.name].underlying_type
                self._write(f"{indent}{self._emit_buf_put_enum(underlying, expr)};")
            else:
                self._write(f"{indent}{type_node.name}.encode({expr}, buf);")
        else:
            raise RuntimeError(f"Unknown type in Java encode: {type_node}")

    def _emit_encode_list(
            self, list_type: ListType, expr: str, *,
            indent: str, loop_var: str = "i") -> None:
        next_var = chr(ord(loop_var) + 1) if loop_var < "z" else loop_var + "_"
        inner = indent + "    "
        self._write(f"{indent}buf.putInt({expr}.length);")
        elem_type = list_type.element_type
        if isinstance(elem_type, PrimitiveType):
            self._write(f"{indent}for (int {loop_var} = 0; {loop_var} < {expr}.length; {loop_var}++) {{")
            self._write(f"{inner}{self._emit_buf_put(elem_type.name, f'{expr}[{loop_var}]')};")
            self._write(f"{indent}}}")
        elif isinstance(elem_type, StringType):
            self._write(f"{indent}for (int {loop_var} = 0; {loop_var} < {expr}.length; {loop_var}++) {{")
            lv = loop_var.upper()
            self._write(f"{inner}byte[] _elemBytes{lv} = {expr}[{loop_var}].getBytes(StandardCharsets.UTF_8);")
            self._write(f"{inner}buf.putInt(_elemBytes{lv}.length);")
            self._write(f"{inner}buf.put(_elemBytes{lv});")
            self._write(f"{indent}}}")
        elif isinstance(elem_type, BytesType):
            self._write(f"{indent}for (int {loop_var} = 0; {loop_var} < {expr}.length; {loop_var}++) {{")
            self._write(f"{inner}buf.putInt({expr}[{loop_var}].length);")
            self._write(f"{inner}buf.put({expr}[{loop_var}]);")
            self._write(f"{indent}}}")
        elif isinstance(elem_type, ReferenceType):
            if elem_type.name in self._enum_names:
                underlying = self._enum_decls[elem_type.name].underlying_type
                self._write(f"{indent}for (int {loop_var} = 0; {loop_var} < {expr}.length; {loop_var}++) {{")
                self._write(f"{inner}{self._emit_buf_put_enum(underlying, f'{expr}[{loop_var}]')};")
                self._write(f"{indent}}}")
            else:
                self._write(f"{indent}for (int {loop_var} = 0; {loop_var} < {expr}.length; {loop_var}++) {{")
                self._write(f"{inner}{elem_type.name}.encode({expr}[{loop_var}], buf);")
                self._write(f"{indent}}}")
        elif isinstance(elem_type, ListType):
            self._write(f"{indent}for (int {loop_var} = 0; {loop_var} < {expr}.length; {loop_var}++) {{")
            self._emit_encode_list(elem_type, f"{expr}[{loop_var}]", indent=inner, loop_var=next_var)
            self._write(f"{indent}}}")
        else:
            raise RuntimeError(f"Unknown list element type in Java encode: {elem_type}")

    # ------------------------------------------------------------------
    # decode (public wrapper + _decodeFields)
    # ------------------------------------------------------------------

    def _emit_decode_public(self, msg: MessageDecl) -> None:
        name = msg.name
        self._write(f"        public static {name} decode(ByteBuffer buf) {{")
        self._write("            buf.order(ByteOrder.LITTLE_ENDIAN);")
        self._write("            int startPos = buf.position();")
        self._write("            try {")
        self._write("                return _decodeFields(buf);")
        self._write("            } catch (java.nio.BufferUnderflowException e) {")
        self._write("                buf.position(startPos);")
        self._write("                return null;")
        self._write("            }")
        self._write("        }")

    def _emit_decode_fields(self, msg: MessageDecl) -> None:
        name = msg.name
        self._write(f"        static {name} _decodeFields(ByteBuffer buf) {{")
        self._write(f"            {name} out = new {name}();")
        for field in msg.fields:
            self._emit_decode_field(field, "            ")
        self._write("            return out;")
        self._write("        }")

    def _emit_decode_field(self, field: Field, indent: str) -> None:
        name = field.name
        if field.optional:
            self._write(f"{indent}out.has_{name} = (buf.get() != 0);")
            self._write(f"{indent}if (out.has_{name}) {{")
            self._emit_decode_type(field.type, f"out.{name}", indent=indent + "    ")
            self._write(f"{indent}}}")
        else:
            self._emit_decode_type(field.type, f"out.{name}", indent=indent)

    def _emit_decode_type(self, type_node, target: str, *, indent: str, loop_var: str = "i") -> None:
        if isinstance(type_node, PrimitiveType):
            self._write(f"{indent}{target} = {self._emit_buf_get(type_node.name)};")
        elif isinstance(type_node, StringType):
            self._write(f"{indent}{{")
            inner = indent + "    "
            self._write(f"{inner}int _strLen = checkedCount(buf, 1);")
            self._write(f"{inner}byte[] _strBytes = new byte[_strLen];")
            self._write(f"{inner}buf.get(_strBytes);")
            self._write(f"{inner}{target} = new String(_strBytes, StandardCharsets.UTF_8);")
            self._write(f"{indent}}}")
        elif isinstance(type_node, BytesType):
            self._write(f"{indent}{{")
            inner = indent + "    "
            self._write(f"{inner}int _bytesLen = checkedCount(buf, 1);")
            self._write(f"{inner}{target} = new byte[_bytesLen];")
            self._write(f"{inner}buf.get({target});")
            self._write(f"{indent}}}")
        elif isinstance(type_node, ArrayType):
            elem_name = type_node.element_type.name
            java_elem = self._java_primitive(elem_name)
            self._write(f"{indent}{target} = new {java_elem}[{type_node.length}];")
            self._write(f"{indent}for (int _i = 0; _i < {type_node.length}; _i++) {{")
            self._write(f"{indent}    {target}[_i] = {self._emit_buf_get(elem_name)};")
            self._write(f"{indent}}}")
        elif isinstance(type_node, ListType):
            self._emit_decode_list(type_node, target, indent=indent, loop_var=loop_var)
        elif isinstance(type_node, ReferenceType):
            if type_node.name in self._enum_names:
                underlying = self._enum_decls[type_node.name].underlying_type
                self._write(f"{indent}{target} = {type_node.name}.fromValue({self._emit_buf_get_enum(underlying)});")
            else:
                self._write(f"{indent}{target} = {type_node.name}._decodeFields(buf);")
        else:
            raise RuntimeError(f"Unknown type in Java decode: {type_node}")

    def _emit_decode_list(
            self, list_type: ListType, target: str, *,
            indent: str, loop_var: str = "i") -> None:
        next_var = chr(ord(loop_var) + 1) if loop_var < "z" else loop_var + "_"
        inner = indent + "    "
        count_var = f"count_{loop_var}"
        elem_type = list_type.element_type
        elem_java_type = self._java_type(elem_type)
        self._write(f"{indent}{{")
        self._write(f"{inner}int {count_var} = checkedCount(buf, {self._smallest_wire_size(elem_type)});")
        self._write(f"{inner}{target} = {self._java_new_array(elem_java_type, count_var)};")
        if isinstance(elem_type, PrimitiveType):
            self._write(f"{inner}for (int {loop_var} = 0; {loop_var} < {count_var}; {loop_var}++) {{")
            self._write(f"{inner}    {target}[{loop_var}] = {self._emit_buf_get(elem_type.name)};")
            self._write(f"{inner}}}")
        elif isinstance(elem_type, StringType):
            lv = loop_var.upper()
            self._write(f"{inner}for (int {loop_var} = 0; {loop_var} < {count_var}; {loop_var}++) {{")
            self._write(f"{inner}    int _strLen{lv} = checkedCount(buf, 1);")
            self._write(f"{inner}    byte[] _strBytes{lv} = new byte[_strLen{lv}];")
            self._write(f"{inner}    buf.get(_strBytes{lv});")
            self._write(f"{inner}    {target}[{loop_var}] = new String(_strBytes{lv}, StandardCharsets.UTF_8);")
            self._write(f"{inner}}}")
        elif isinstance(elem_type, BytesType):
            lv = loop_var.upper()
            self._write(f"{inner}for (int {loop_var} = 0; {loop_var} < {count_var}; {loop_var}++) {{")
            self._write(f"{inner}    int _bytesLen{lv} = checkedCount(buf, 1);")
            self._write(f"{inner}    {target}[{loop_var}] = new byte[_bytesLen{lv}];")
            self._write(f"{inner}    buf.get({target}[{loop_var}]);")
            self._write(f"{inner}}}")
        elif isinstance(elem_type, ReferenceType):
            if elem_type.name in self._enum_names:
                underlying = self._enum_decls[elem_type.name].underlying_type
                self._write(f"{inner}for (int {loop_var} = 0; {loop_var} < {count_var}; {loop_var}++) {{")
                self._write(f"{inner}    {target}[{loop_var}] = {elem_type.name}.fromValue({self._emit_buf_get_enum(underlying)});")
                self._write(f"{inner}}}")
            else:
                self._write(f"{inner}for (int {loop_var} = 0; {loop_var} < {count_var}; {loop_var}++) {{")
                self._write(f"{inner}    {target}[{loop_var}] = {elem_type.name}._decodeFields(buf);")
                self._write(f"{inner}}}")
        elif isinstance(elem_type, ListType):
            self._write(f"{inner}for (int {loop_var} = 0; {loop_var} < {count_var}; {loop_var}++) {{")
            self._emit_decode_list(elem_type, f"{target}[{loop_var}]", indent=inner + "    ", loop_var=next_var)
            self._write(f"{inner}}}")
        else:
            raise RuntimeError(f"Unknown list element type in Java decode: {elem_type}")
        self._write(f"{indent}}}")

    # ------------------------------------------------------------------
    # Type system helpers
    # ------------------------------------------------------------------

    def _java_primitive(self, name: str) -> str:
        return {
            "i8":          "byte",
            "char":        "byte",   # Java char is 2-byte UTF-16; DSL char is a 1-byte value
            "i16":         "short",
            "i32":         "int",
            "i64":         "long",
            "bool":        "boolean",
            "datetime_ns": "long",
        }[name]

    def _java_type(self, type_node) -> str:
        if isinstance(type_node, PrimitiveType):
            return self._java_primitive(type_node.name)
        if isinstance(type_node, StringType):
            return "String"
        if isinstance(type_node, BytesType):
            return "byte[]"
        if isinstance(type_node, ListType):
            return self._java_type(type_node.element_type) + "[]"
        if isinstance(type_node, ArrayType):
            return self._java_primitive(type_node.element_type.name) + "[]"
        if isinstance(type_node, ReferenceType):
            return type_node.name
        raise RuntimeError(f"Unknown type in Java type mapping: {type_node}")

    def _java_default(self, type_node) -> str:
        if isinstance(type_node, PrimitiveType):
            return {
                "i8":          "(byte) 0",
                "char":        "(byte) 0",
                "i16":         "(short) 0",
                "i32":         "0",
                "i64":         "0L",
                "datetime_ns": "0L",
                "bool":        "false",
            }[type_node.name]
        if isinstance(type_node, StringType):
            return '""'
        if isinstance(type_node, BytesType):
            return "new byte[0]"
        if isinstance(type_node, ArrayType):
            java_elem = self._java_primitive(type_node.element_type.name)
            return f"new {java_elem}[{type_node.length}]"
        if isinstance(type_node, ListType):
            elem_type_str = self._java_type(type_node.element_type)
            return self._java_new_array(elem_type_str, "0")
        if isinstance(type_node, ReferenceType):
            return "null"
        raise RuntimeError(f"No Java default for type: {type_node}")

    def _java_new_array(self, element_type_str: str, count_expr: str) -> str:
        """Build a Java array allocation expression for potentially multi-dimensional arrays.

        _java_new_array("int",    "n") -> "new int[n]"
        _java_new_array("int[]",  "n") -> "new int[n][]"
        _java_new_array("int[][]","n") -> "new int[n][][]"
        """
        base = element_type_str
        suffix = ""
        while base.endswith("[]"):
            suffix += "[]"
            base = base[:-2]
        return f"new {base}[{count_expr}]{suffix}"

    # ------------------------------------------------------------------
    # Wire-format helpers
    # ------------------------------------------------------------------

    def _primitive_wire_size(self, name: str) -> int:
        return WIRE_SIZE_IN_BYTES[name]

    def _emit_buf_put(self, prim_name: str, expr: str) -> str:
        if prim_name in ("i8", "char"):
            return f"buf.put({expr})"
        if prim_name == "bool":
            return f"buf.put({expr} ? (byte) 1 : (byte) 0)"
        if prim_name == "i16":
            return f"buf.putShort({expr})"
        if prim_name == "i32":
            return f"buf.putInt({expr})"
        if prim_name in ("i64", "datetime_ns"):
            return f"buf.putLong({expr})"
        raise RuntimeError(f"Unknown primitive in buf put: {prim_name}")

    def _emit_buf_get(self, prim_name: str) -> str:
        if prim_name in ("i8", "char"):
            return "buf.get()"
        if prim_name == "bool":
            return "(buf.get() != 0)"
        if prim_name == "i16":
            return "buf.getShort()"
        if prim_name == "i32":
            return "buf.getInt()"
        if prim_name in ("i64", "datetime_ns"):
            return "buf.getLong()"
        raise RuntimeError(f"Unknown primitive in buf get: {prim_name}")

    def _emit_buf_put_enum(self, underlying_type: str, expr: str) -> str:
        if underlying_type in ("i8", "char"):
            return f"buf.put((byte) {expr}.value)"
        if underlying_type == "i16":
            return f"buf.putShort((short) {expr}.value)"
        if underlying_type == "i32":
            return f"buf.putInt((int) {expr}.value)"
        if underlying_type == "i64":
            return f"buf.putLong({expr}.value)"
        raise RuntimeError(f"Unknown enum underlying type: {underlying_type}")

    def _emit_buf_get_enum(self, underlying_type: str) -> str:
        if underlying_type in ("i8", "char"):
            return "buf.get()"
        if underlying_type == "i16":
            return "buf.getShort()"
        if underlying_type == "i32":
            return "buf.getInt()"
        if underlying_type == "i64":
            return "buf.getLong()"
        raise RuntimeError(f"Unknown enum underlying type: {underlying_type}")

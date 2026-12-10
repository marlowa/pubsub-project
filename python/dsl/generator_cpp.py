# Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
# SPDX-License-Identifier: Apache-2.0
"""C++17 header code generator for the pubsub_itc_fw DSL."""

from __future__ import annotations

from dataclasses import dataclass, field as dataclass_field, replace
from typing import List

from .ast import (
    ArrayType,
    BytesType,
    DslFile,
    EnumDecl,
    Field,
    ListType,
    MessageDecl,
    PrimitiveType,
    ReferenceType,
    StringType,
)
from .loop_nesting import LoopNesting
from .file_header import emit_generated_file_notice, emit_include_guard_and_standard_headers
from .primitive_types import CPP_TYPE, WIRE_SIZE_IN_BYTES


@dataclass
class CppGenerator:
    """Generates a C++17 header from a validated DSL AST.

    The generated header contains:
      - Endian helper functions
      - ListView<T> template
      - Enum declarations with to_string and validate helpers
      - Owning structs (for encode) and View structs (for decode)
      - encoded_size, encode, decode, skip functions per message
      - max_decode_arena_bytes and max_encode_arena_bytes helpers per message
    """

    namespace: str
    # The lines of the header being generated. emit() clears them and joins them; every helper adds to them with _write.
    _lines: List[str] = dataclass_field(default_factory=list, init=False, repr=False)

    def _write(self, line: str) -> None:
        """Adds @p line to the header being generated."""
        self._lines.append(line)

    # ------------------------------------------------------------------
    # Public entry point
    # ------------------------------------------------------------------

    def emit(self, ast: DslFile, pdu_id_enum: bool = False) -> str:
        """Generate and return the complete C++ header as a string."""
        ast = self.with_lists_of_enums_as_lists_of_integers(ast)
        self._lines.clear()

        emit_generated_file_notice(self._write)
        self._emit_includes()
        self._write(f"namespace {self.namespace} {{")
        self._write("")
        self._emit_endian_macros()
        self._write("")
        # Guard shared helpers so they compile cleanly when multiple generated
        # headers are included in the same translation unit. The guard is named
        # after the namespace: the helpers are defined inside it, so two headers
        # generated into different namespaces each need their own copy, and a
        # guard shared between them would leave the second without one.
        helpers_guard = self.namespace.replace("::", "_").upper() + "_DSL_SHARED_HELPERS_DEFINED"
        self._write(f"#ifndef {helpers_guard}")
        self._write(f"#define {helpers_guard}")
        self._emit_endian_helpers()
        self._write("")
        self._emit_list_view()
        self._write("")
        self._emit_bytes_view()
        self._write("")
        self._emit_dump_helpers()
        self._write(f"#endif // {helpers_guard}")
        self._write("")

        for decl in ast.declarations:
            if isinstance(decl, EnumDecl):
                if pdu_id_enum and decl.name == "PduId":
                    self._emit_pdu_id_enum_class(decl)
                else:
                    self._emit_enum(decl)
                    self._write("")
                    self._emit_enum_functions(decl)
                self._write("")

        for decl in ast.declarations:
            if isinstance(decl, MessageDecl):
                self._write(f"struct {decl.name};")
        if any(isinstance(d, MessageDecl) for d in ast.declarations):
            self._write("")

        enum_names = {decl.name for decl in ast.declarations if isinstance(decl, EnumDecl)}

        for decl in ast.declarations:
            if isinstance(decl, MessageDecl):
                self._emit_message_structs(decl, enum_names)
                self._write("")

        for decl in ast.declarations:
            if isinstance(decl, MessageDecl):
                self._emit_message_functions(decl, enum_names)
                self._emit_decode_wrapper(decl)
                self._write("")

        self._emit_view_to_strings([d for d in ast.declarations if isinstance(d, MessageDecl)], enum_names)

        self._write(f"}} // namespace {self.namespace}")
        self._write("")
        return "\n".join(self._lines)

    # ------------------------------------------------------------------
    # Header preamble
    # ------------------------------------------------------------------

    def _emit_includes(self):
        """Emit the include guard and the fixed set of headers every DSL file needs."""
        emit_include_guard_and_standard_headers(self._write, ("array", "cstdint", "cstring", "string", "string_view"))
        self._write("#include <pubsub_itc_fw/BumpAllocator.hpp>")
        self._write("")

    # ------------------------------------------------------------------
    # Endian support
    # ------------------------------------------------------------------

    def _emit_endian_macros(self):
        self._write("#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__")
        self._write("#  define HOST_IS_LITTLE_ENDIAN 1")
        self._write("#else")
        self._write("#  define HOST_IS_LITTLE_ENDIAN 0")
        self._write("#endif")

    def _emit_endian_helpers(self):
        self._write("inline void write_uint16_le(uint8_t* buffer, std::uint16_t value) {")
        self._write("    buffer[0] = static_cast<std::uint8_t>(value & 0xFF);")
        self._write("    buffer[1] = static_cast<std::uint8_t>((value >> 8) & 0xFF);")
        self._write("}")
        self._write("")
        self._write("inline std::uint16_t read_uint16_le(const uint8_t* buffer) {")
        self._write("    return static_cast<std::uint16_t>(")
        self._write("        (std::uint16_t(buffer[0])     ) |")
        self._write("        (std::uint16_t(buffer[1]) << 8));")
        self._write("}")
        self._write("")
        self._write("inline void write_uint32_le(uint8_t* buffer, std::uint32_t value) {")
        self._write("    buffer[0] = static_cast<std::uint8_t>( value        & 0xFF);")
        self._write("    buffer[1] = static_cast<std::uint8_t>((value >>  8) & 0xFF);")
        self._write("    buffer[2] = static_cast<std::uint8_t>((value >> 16) & 0xFF);")
        self._write("    buffer[3] = static_cast<std::uint8_t>((value >> 24) & 0xFF);")
        self._write("}")
        self._write("")
        self._write("inline std::uint32_t read_uint32_le(const uint8_t* buffer) {")
        self._write("    return (std::uint32_t(buffer[0])      ) |")
        self._write("           (std::uint32_t(buffer[1]) <<  8) |")
        self._write("           (std::uint32_t(buffer[2]) << 16) |")
        self._write("           (std::uint32_t(buffer[3]) << 24);")
        self._write("}")
        self._write("")
        self._write("inline void write_uint64_le(uint8_t* buffer, std::uint64_t value) {")
        self._write("    for (int i = 0; i < 8; ++i) {")
        self._write("        buffer[i] = static_cast<std::uint8_t>((value >> (8 * i)) & 0xFF);")
        self._write("    }")
        self._write("}")
        self._write("")
        self._write("inline std::uint64_t read_uint64_le(const uint8_t* buffer) {")
        self._write("    std::uint64_t value = 0;")
        self._write("    for (int i = 0; i < 8; ++i) {")
        self._write("        value |= (std::uint64_t(buffer[i]) << (8 * i));")
        self._write("    }")
        self._write("    return value;")
        self._write("}")

    # ------------------------------------------------------------------
    # ListView<T>
    # ------------------------------------------------------------------

    def _emit_list_view(self):
        self._write("template<typename T>")
        self._write("struct ListView {")
        self._write("    T* data = nullptr;")
        self._write("    std::size_t size = 0;")
        self._write("")
        self._write("    const T* begin() const { return data; }")
        self._write("    const T* end()   const { return data + size; }")
        self._write("    const T& operator[](std::size_t index) const { return data[index]; }")
        self._write("")
        self._write("    bool empty()        const { return size == 0; }")
        self._write("    std::size_t length() const { return size; }")
        self._write("};")

    def _emit_bytes_view(self):
        self._write("struct BytesView {")
        self._write("    const uint8_t* data = nullptr;")
        self._write("    std::size_t size = 0;")
        self._write("};")

    def _emit_dump_helpers(self):
        """Emit the shared helper used by the generated view to_string functions."""
        self._write("inline void dsl_dump_append(std::string& out, std::string_view value) {")
        self._write("    out.append(value.data(), value.size());")
        self._write("}")

    def _emit_view_to_strings(self, message_decls, enum_names):
        """Emit forward declarations then definitions of every view to_string dump.

        Forward-declared first so a nested message reference resolves regardless of
        declaration order.
        """
        if not message_decls:
            return
        for decl in message_decls:
            self._write(f"inline std::string to_string([[maybe_unused]] const {decl.name}View& view);")
        self._write("")
        for decl in message_decls:
            self._emit_view_to_string(decl, enum_names)
            self._write("")

    def _emit_view_to_string(self, msg, enum_names=None):
        """Emit std::string to_string(const <Msg>View&): a field=value debug dump.

        The generator knows every field, its type and whether it is optional, so
        the dump stays in step with the DSL automatically -- no hand-maintained
        printer to drift. Enum fields use the generated to_string; optional fields
        print only when their has_ flag is set.
        """
        name = msg.name
        self._write(f"inline std::string to_string([[maybe_unused]] const {name}View& view) {{")
        self._write(f'    std::string out = "{name}{{";')
        for field in msg.fields:
            indent = "    "
            if field.optional:
                self._write(f"    if (view.has_{field.name}) {{")
                indent = "        "
            self._write(f'{indent}out += " {field.name}=";')
            self._emit_dump_value(field.type, f"view.{field.name}", LoopNesting(indent), enum_names)
            if field.optional:
                self._write("    }")
        self._write('    out += " }";')
        self._write("    return out;")
        self._write("}")

    def _emit_dump_value(self, type_node, expr, nesting: LoopNesting, enum_names):
        """Emit code that appends the value of expr, of type type_node, to the std::string named out that to_string builds.

        @p nesting gives the indent of the code written and, for an array or list, the depth of its loop, which names the
        loop's variable dump_i0, dump_i1 and so on, so that a loop inside another has a variable of its own.
        """
        indent = nesting.indent
        if isinstance(type_node, PrimitiveType):
            if type_node.name == "bool":
                self._write(f"{indent}out += ({expr} ? 'Y' : 'N');")
            elif type_node.name == "char":
                self._write(f"{indent}out += {expr};")
            else:
                self._write(f"{indent}out += std::to_string({expr});")
        elif isinstance(type_node, StringType):
            self._write(f"{indent}dsl_dump_append(out, {expr});")
        elif isinstance(type_node, BytesType):
            self._write(f'{indent}out += "bytes(";')
            self._write(f"{indent}out += std::to_string({expr}.size);")
            self._write(f"{indent}out += ')';")
        elif isinstance(type_node, ReferenceType):
            if enum_names and type_node.name in enum_names:
                self._write(f"{indent}dsl_dump_append(out, to_string({expr}));")
            else:
                self._write(f"{indent}out += to_string({expr});")
        elif isinstance(type_node, (ArrayType, ListType)):
            loop_var = f"dump_i{nesting.depth}"
            count = f"{expr}.size()" if isinstance(type_node, ArrayType) else f"{expr}.length()"
            self._write(f'{indent}out += "[";')
            self._write(f"{indent}for (std::size_t {loop_var} = 0; {loop_var} < {count}; ++{loop_var}) {{")
            self._write(f'{indent}    if ({loop_var} != 0) {{ out += ", "; }}')
            self._emit_dump_value(type_node.element_type, f"{expr}[{loop_var}]", nesting.inner(), enum_names)
            self._write(f"{indent}}}")
            self._write(f'{indent}out += "]";')
        else:
            raise RuntimeError(f"Unsupported type in to_string: {type_node}")

    # ------------------------------------------------------------------
    # Enum
    # ------------------------------------------------------------------

    @staticmethod
    def with_lists_of_enums_as_lists_of_integers(ast: DslFile) -> DslFile:
        """The same declarations, with each list of an enum made a list of the enum's underlying integer type.

        A list is decoded by pointing into the received bytes, so its elements must be able to hold any value that arrives,
        including one the enum does not list.
        """
        enums = {decl.name: decl for decl in ast.declarations if isinstance(decl, EnumDecl)}

        def converted(type_node):
            if not isinstance(type_node, ListType):
                return type_node
            element = type_node.element_type
            if isinstance(element, ReferenceType) and element.name in enums:
                return replace(type_node, element_type=PrimitiveType(enums[element.name].underlying_type))
            return replace(type_node, element_type=converted(element))

        declarations = [replace(decl, fields=[replace(field, type=converted(field.type)) for field in decl.fields]) if isinstance(decl, MessageDecl) else decl
                        for decl in ast.declarations]
        return replace(ast, declarations=declarations)

    @staticmethod
    def _enum_value_literal(value: int) -> str:
        """The value as C++ source. The magnitude of the smallest 64-bit integer does not fit before the minus sign is applied."""
        return "(-9223372036854775807LL - 1)" if value == -(2**63) else str(value)

    def _emit_enum(self, enum: EnumDecl):
        self._write(f"enum class {enum.name} : {self._cpp_int_type(enum.underlying_type)} {{")
        for index, entry in enumerate(enum.entries):
            comma = "," if index + 1 < len(enum.entries) else ""
            self._write(f"    {entry.name} = {self._enum_value_literal(entry.value)}{comma}")
        self._write("};")
        self._write("")
        self._write(f"constexpr std::string_view to_string({enum.name} value) {{")
        self._write("    switch (value) {")
        for entry in enum.entries:
            self._write(f"    case {enum.name}::{entry.name}: return std::string_view(\"{entry.name}\");")
        self._write("    default: return std::string_view(\"<unknown>\");")
        self._write("    }")
        self._write("}")
        self._write("")
        self._write(f"constexpr bool validate({enum.name} value) {{")
        self._write("    switch (value) {")
        for entry in enum.entries:
            self._write(f"    case {enum.name}::{entry.name}: return true;")
        self._write("    default: return false;")
        self._write("    }")
        self._write("}")

    # ------------------------------------------------------------------
    # PduId enum class (framework enum pattern)
    # ------------------------------------------------------------------

    def _emit_pdu_id_enum_class(self, enum: EnumDecl):
        """Emit the PduId enum as a framework enum class.

        Follows the project's enum pattern: a class containing a C-style
        Tag enum, an explicit single-argument constructor, as_tag(),
        as_string(), is_equal(), and a free operator==.
        The underlying integer type matches the DSL declaration.
        """
        cpp_type = self._cpp_int_type(enum.underlying_type)
        tag = f"{enum.name}Tag"

        self._write(f"class {enum.name} {{")
        self._write("public:")
        self._write(f"    enum {tag} : {cpp_type} {{")
        for entry in enum.entries:
            self._write(f"        {entry.name} = {self._enum_value_literal(entry.value)},")
        self._write("    };")
        self._write("")
        self._write(f"    constexpr explicit {enum.name}({tag} t) : tag_(t) {{}}")
        self._write("")
        self._write(f"    [[nodiscard]] {tag} as_tag() const {{ return tag_; }}")
        self._write("")
        self._write("    [[nodiscard]] std::string as_string() const {")
        self._write("        switch (tag_) {")
        for entry in enum.entries:
            self._write(f"        case {entry.name}: return \"{entry.name}\";")
        self._write(f'        default: return "<unknown {enum.name}: " + std::to_string(static_cast<int>(tag_)) + ">";')
        self._write("        }")
        self._write("    }")
        self._write("")
        self._write(f"    [[nodiscard]] bool is_equal(const {enum.name}& rhs) const {{ return tag_ == rhs.tag_; }}")
        self._write("")
        self._write("private:")
        self._write(f"    {tag} tag_;")
        self._write("};")
        self._write("")
        self._write(f"inline bool operator==(const {enum.name}& lhs, const {enum.name}& rhs) {{")
        self._write("    return lhs.is_equal(rhs);")
        self._write("}")
        self._write("")
        self._write(f"inline bool operator!=(const {enum.name}& lhs, const {enum.name}& rhs) {{")
        self._write("    return !lhs.is_equal(rhs);")
        self._write("}")

    # ------------------------------------------------------------------
    # Message structs (owning and view)
    # ------------------------------------------------------------------

    def _emit_message_structs(self, msg: MessageDecl, enum_names=None):
        name = msg.name

        self._write(f"struct {name} {{")
        # The message's DSL pdu id, exposed so application code never hardcodes it. Named
        # message_pdu_id (not pdu_id) to avoid clashing with pdu_id *fields* on wrapper
        # messages like TopicRecord / WalRecord.
        self._write(f"    static constexpr int16_t message_pdu_id = {msg.metadata['id']};")
        for field in msg.fields:
            if field.optional:
                self._write(f"    bool has_{field.name} = false;")
            self._write(f"    {self._cpp_type_owning(field.type)} {field.name}{{}};")
        self._write("};")
        self._write("")

        self._write(f"struct {name}View {{")
        for field in msg.fields:
            if field.optional:
                self._write(f"    bool has_{field.name} = false;")
            self._write(f"    {self._cpp_type_view(field.type, enum_names)} {field.name}{{}};")
        self._write("};")

    # ------------------------------------------------------------------
    # Enum wire-format functions
    # ------------------------------------------------------------------

    def _emit_enum_functions(self, enum: EnumDecl):
        """Emit encoded_size, encode, and decode functions for an enum.

        Enums are encoded as their underlying integer type. This allows
        message encode/decode to call encoded_size() and encode()/decode_*()
        on enum-typed fields without any special-casing in the message paths.
        """
        name = enum.name
        cpp_type = self._cpp_int_type(enum.underlying_type)
        # Map underlying type to wire-format write/read helpers and byte width.
        wire_helpers = {
            "char":    ("1", None,              None),
            "int8_t":  ("1", None,              None),
            "int16_t": ("2", "write_uint16_le",  "read_uint16_le"),
            "int32_t": ("4", "write_uint32_le",  "read_uint32_le"),
            "int64_t": ("8", "write_uint64_le",  "read_uint64_le"),
        }
        width, write_fn, read_fn = wire_helpers[cpp_type]

        # encoded_size
        self._write(f"inline constexpr std::size_t encoded_size([[maybe_unused]] {name} value) {{")
        self._write(f"    return {width};")
        self._write("}")
        self._write("")

        # encode
        self._write(f"inline bool encode({name} value, uint8_t* out_buffer, std::size_t out_size,")
        self._write("                    std::size_t& bytes_written, std::size_t& bytes_needed) {")
        self._write(f"    bytes_needed = {width};")
        self._write("    if (out_size < bytes_needed) { bytes_written = 0; return false; }")
        if write_fn:
            unsigned_type = "uint" + cpp_type[3:]  # int32_t -> uint32_t
            self._write(f"    {write_fn}(out_buffer, static_cast<std::{unsigned_type}>(value));")
        else:
            self._write("    *out_buffer = static_cast<std::uint8_t>(value);")
        self._write(f"    bytes_written = {width};")
        self._write("    return true;")
        self._write("}")
        self._write("")

        # decode
        self._write(f"inline bool decode_{name}({name}& out, const uint8_t*& read_cursor,")
        self._write("                           std::size_t& bytes_remaining,")
        self._write("                           [[maybe_unused]] pubsub_itc_fw::BumpAllocator& decode_arena,")
        self._write("                           [[maybe_unused]] std::size_t& arena_bytes_needed) {")
        self._write(f"    if (bytes_remaining < {width}) return false;")
        if read_fn:
            self._write(f"    out = static_cast<{name}>({read_fn}(read_cursor));")
        else:
            self._write(f"    out = static_cast<{name}>(*read_cursor);")
        self._write(f"    read_cursor += {width};")
        self._write(f"    bytes_remaining -= {width};")
        self._write("    return true;")
        self._write("}")
        self._write("")

        # skip
        self._write(f"inline bool skip_{name}(const uint8_t*& read_cursor, std::size_t& bytes_remaining) {{")
        self._write(f"    if (bytes_remaining < {width}) return false;")
        self._write(f"    read_cursor += {width};")
        self._write(f"    bytes_remaining -= {width};")
        self._write("    return true;")
        self._write("}")
        self._write("")

        # max_decode_arena_bytes — enums need no arena
        self._write(f"inline constexpr std::size_t max_decode_arena_bytes_{name}([[maybe_unused]] std::size_t max_elements_per_list = 256) {{")
        self._write("    return 0;")
        self._write("}")
        self._write("")

        # max_encode_arena_bytes — enums need no arena
        self._write(f"inline constexpr std::size_t max_encode_arena_bytes_{name}([[maybe_unused]] std::size_t max_elements_per_list = 256) {{")
        self._write("    return 0;")
        self._write("}")

    # ------------------------------------------------------------------
    # Type mappings
    # ------------------------------------------------------------------

    def _cpp_int_type(self, name: str) -> str:
        mapping = {
            "i8":   "int8_t",
            "i16":  "int16_t",
            "i32":  "int32_t",
            "i64":  "int64_t",
            "char": "char",    # char enums use char; values are ASCII character codes
        }
        return mapping[name]

    def _cpp_primitive_type(self, name: str) -> str:
        return CPP_TYPE[name]

    def _cpp_type_owning(self, type_node) -> str:
        """Return the C++ type used in the owning (encode-side) struct."""
        if isinstance(type_node, PrimitiveType):
            return self._cpp_primitive_type(type_node.name)
        if isinstance(type_node, StringType):
            return "std::string_view"
        if isinstance(type_node, BytesType):
            return "BytesView"
        if isinstance(type_node, ArrayType):
            element_type = self._cpp_type_owning(type_node.element_type)
            return f"std::array<{element_type}, {type_node.length}>"
        if isinstance(type_node, ListType):
            element_type = self._cpp_type_owning(type_node.element_type)
            return f"ListView<{element_type}>"
        if isinstance(type_node, ReferenceType):
            return type_node.name
        raise RuntimeError(f"Unsupported type in owning struct: {type_node}")

    def _cpp_type_view(self, type_node, enum_names=None) -> str:
        """Return the C++ type used in the view (decode-side) struct.

        Enum types are fixed-size values with no separate View variant —
        they are used directly in both owning and view structs. A primitive, a string or bytes has the same type in
        both.
        """
        if isinstance(type_node, (PrimitiveType, StringType, BytesType)):
            return self._cpp_type_owning(type_node)
        if isinstance(type_node, ArrayType):
            element_type = self._cpp_type_view(type_node.element_type, enum_names)
            return f"std::array<{element_type}, {type_node.length}>"
        if isinstance(type_node, ListType):
            element_type = self._cpp_type_view(type_node.element_type, enum_names)
            return f"ListView<{element_type}>"
        if isinstance(type_node, ReferenceType):
            # Enums have no View variant — use the enum type name directly.
            if enum_names and type_node.name in enum_names:
                return type_node.name
            return f"{type_node.name}View"
        raise RuntimeError(f"Unsupported type in view struct: {type_node}")

    # ------------------------------------------------------------------
    # Message functions: declarations, size, encode, decode, skip
    # ------------------------------------------------------------------

    def _emit_message_functions(self, msg: MessageDecl, enum_names=None):
        name = msg.name

        self._write(f"[[nodiscard]] std::size_t encoded_size(const {name}& message);")
        self._write(f"[[nodiscard]] bool encode(const {name}& message,"
                    "    uint8_t* out_buffer, std::size_t out_size,"
                    "    std::size_t& bytes_written, std::size_t& bytes_needed);")
        if self._is_fixed_size(msg, enum_names):
            self._write(f"inline void encode_fast(const {name}& message, uint8_t* out_buffer);")
        self._write(f"[[nodiscard]] bool decode_{name}({name}View& out, const uint8_t*& read_cursor, "
                    "std::size_t& bytes_remaining, [[maybe_unused]] pubsub_itc_fw::BumpAllocator& decode_arena, "
                    "[[maybe_unused]] std::size_t& arena_bytes_needed);")
        self._write(f"[[nodiscard]] bool skip_{name}(const uint8_t*& read_cursor, std::size_t& bytes_remaining);")
        self._write("")

        if self._is_fixed_size(msg, enum_names):
            self._emit_fixed_encoded_size(msg, enum_names)
            self._write("")
            self._emit_encode_fast_impl(msg, enum_names)
            self._write("")

        self._emit_encoded_size_impl(msg, enum_names)
        self._write("")
        self._emit_encode_impl(msg, enum_names)
        self._write("")
        self._emit_decode_view_impl(msg)
        self._write("")
        self._emit_skip_impl(msg)
        self._write("")
        self._emit_max_decode_arena_bytes(msg)
        self._write("")
        self._emit_max_encode_arena_bytes(msg)
        self._write("")
        self._emit_first_invalid_field(msg, enum_names)

    def _emit_first_invalid_field(self, msg: MessageDecl, enum_names=None):
        """Emit first_invalid_field(const XView&): the check a decoded message's values need.

        The decoder checks only that each field's bytes are there. It accepts any value at all in an
        enumerated field, and an empty string in a field the definition requires. This function
        names the first field holding either, looking inside nested messages and lists of them,
        so that a component taking messages from outside can refuse one the definition does not
        allow. It is generated from the definition, as the decoder is, so the two cannot disagree
        about which fields are required or which values an enumeration has.
        """
        enum_names = enum_names or set()
        name = msg.name
        self._write("/**")
        self._write(f" * @brief The first field of a decoded {name} whose value its definition does not allow.")
        self._write(" *")
        self._write(" * Two kinds of value are refused: in an enumerated field, a value the enumeration does not")
        self._write(" * define, and in a required string field, an empty string. An optional field is checked only")
        self._write(" * when present. Nested messages and the elements of lists are checked in the same way.")
        self._write(" *")
        self._write(" * @param[in] message The decoded message.")
        self._write(" * @return The field's name as the definition gives it, or an empty view when every value is allowed.")
        self._write(" */")
        checks: list[str] = []
        for field in msg.fields:
            self._emit_field_validity_check(field, checks.append, enum_names)
        # A message with no field these rules apply to still gets the function, so that every
        # message can be checked the same way; its parameter is then unused.
        unused = "" if checks else "[[maybe_unused]] "
        self._write(f"[[nodiscard]] inline std::string_view first_invalid_field({unused}const {name}View& message) {{")
        for line in checks:
            self._write(line)
        self._write("    return std::string_view{};")
        self._write("}")
        self._write("")

    def _emit_field_validity_check(self, field: Field, write_check, enum_names):
        """One field's part of first_invalid_field."""
        fname = field.name
        expr = f"message.{fname}"
        type_node = field.type
        guard = f"message.has_{fname} && " if field.optional else ""
        if isinstance(type_node, StringType):
            if not field.optional:
                write_check(f"    if ({expr}.empty()) return std::string_view(\"{fname}\");")
        elif isinstance(type_node, ReferenceType):
            if type_node.name in enum_names:
                write_check(f"    if ({guard}!validate({expr})) return std::string_view(\"{fname}\");")
            else:
                write_check("    {")
                # An absent optional nested message has nothing to check.
                absent_is_valid = f"!message.has_{fname} ? std::string_view{{}} : " if field.optional else ""
                write_check(f"        const std::string_view nested = {absent_is_valid}first_invalid_field({expr});")
                write_check("        if (!nested.empty()) return nested;")
                write_check("    }")
        elif isinstance(type_node, ListType):
            element = type_node.element_type
            if isinstance(element, ReferenceType):
                write_check(f"    for (const auto& element : {expr}) {{")
                if element.name in enum_names:
                    write_check(f"        if (!validate(element)) return std::string_view(\"{fname}\");")
                else:
                    write_check("        const std::string_view nested = first_invalid_field(element);")
                    write_check("        if (!nested.empty()) return nested;")
                write_check("    }")

    # ------------------------------------------------------------------
    # Fixed-size helpers
    # ------------------------------------------------------------------

    def _is_fixed_size(self, msg: MessageDecl, enum_names=None) -> bool:
        for field in msg.fields:
            if field.optional:
                return False
            if isinstance(field.type, PrimitiveType):
                continue
            if isinstance(field.type, ArrayType):
                if not isinstance(field.type.element_type, PrimitiveType):
                    return False
                continue
            if isinstance(field.type, ReferenceType):
                # Enum fields are fixed-size (encoded as their underlying integer type).
                if enum_names and field.type.name in enum_names:
                    continue
            return False
        return True

    def _emit_fixed_encoded_size(self, msg: MessageDecl, enum_names=None):
        self._write(f"inline constexpr std::size_t fixed_encoded_size(const {msg.name}&) {{")
        self._write("    std::size_t total_bytes = 0;")
        for field in msg.fields:
            self._emit_fixed_size_for_field(field, enum_names)
        self._write("    return total_bytes;")
        self._write("}")

    def _emit_fixed_size_for_field(self, field: Field, enum_names=None):
        type_node = field.type
        if isinstance(type_node, PrimitiveType):
            self._write(f"    total_bytes += sizeof({self._cpp_primitive_type(type_node.name)});")
        elif isinstance(type_node, ArrayType):
            element_cpp = self._cpp_primitive_type(type_node.element_type.name)
            self._write(f"    total_bytes += sizeof({element_cpp}) * {type_node.length};")
        elif isinstance(type_node, ReferenceType) and enum_names and type_node.name in enum_names:
            # Enum fields have a fixed wire size — delegate to the enum's encoded_size.
            self._write(f"    total_bytes += encoded_size({type_node.name}{{}});")
        else:
            raise RuntimeError(f"Non-fixed-size field in fixed size computation: {type_node}")

    def _emit_encode_fast_impl(self, msg: MessageDecl, enum_names=None):
        if msg.fields:
            self._write(f"inline void encode_fast(const {msg.name}& message, uint8_t* out_buffer) {{")
        else:
            self._write(f"inline void encode_fast([[maybe_unused]] const {msg.name}& message, uint8_t* out_buffer) {{")
        if msg.fields:
            self._write("    uint8_t* write_cursor = out_buffer;")
        else:
            self._write("    [[maybe_unused]] uint8_t* write_cursor = out_buffer;")
        for field in msg.fields:
            self._emit_encode_fast_field(field, enum_names)
        self._write("}")

    def _emit_encode_fast_field(self, field: Field, enum_names=None):
        type_node = field.type
        name = field.name
        if isinstance(type_node, PrimitiveType):
            self._emit_encode_fast_primitive(type_node.name, f"message.{name}")
        elif isinstance(type_node, ArrayType):
            element_name = type_node.element_type.name
            if element_name == "i8":
                self._write(f"    std::memcpy(write_cursor, message.{name}.data(), {type_node.length});")
                self._write(f"    write_cursor += {type_node.length};")
            else:
                width = self._primitive_wire_size(element_name)
                self._write(f"    for (std::size_t i = 0; i < {type_node.length}; ++i) {{")
                self._emit_write_primitive(element_name, f"message.{name}[i]", "        ")
                self._write(f"        write_cursor += {width};")
                self._write("    }")
        elif isinstance(type_node, ReferenceType) and enum_names and type_node.name in enum_names:
            # Enum fields: encode via the enum's encode function, advancing write_cursor.
            self._write("    {")
            self._write("        std::size_t bw = 0, bn = 0;")
            self._write(f"        encode(message.{name}, write_cursor, encoded_size(message.{name}), bw, bn);")
            self._write("        write_cursor += bw;")
            self._write("    }")
        else:
            raise RuntimeError(f"Non-fixed-size field in encode_fast: {type_node}")

    def _emit_encode_fast_primitive(self, primitive_name: str, expr: str):
        width = self._primitive_wire_size(primitive_name)
        self._emit_write_primitive(primitive_name, expr, "    ")
        self._write(f"    write_cursor += {width};")

    # ------------------------------------------------------------------
    # encoded_size
    # ------------------------------------------------------------------

    def _emit_encoded_size_impl(self, msg: MessageDecl, enum_names=None):
        # For fixed-size messages the parameter is unused; delegate to fixed_encoded_size().
        if self._is_fixed_size(msg, enum_names):
            self._write(f"inline std::size_t encoded_size([[maybe_unused]] const {msg.name}& message) {{")
            self._write("    return fixed_encoded_size(message);")
            self._write("}")
            return
        self._write(f"inline std::size_t encoded_size(const {msg.name}& message) {{")
        self._write("    std::size_t total_bytes = 0;")
        for field in msg.fields:
            self._emit_size_for_field(field)
        self._write("    return total_bytes;")
        self._write("}")

    def _emit_size_for_field(self, field: Field):
        type_node = field.type
        name = field.name
        prefix = ""
        if field.optional:
            self._write("    total_bytes += 1;")
            prefix = f"if (message.has_{name}) "
        if isinstance(type_node, PrimitiveType):
            self._write(f"    {prefix}total_bytes += sizeof({self._cpp_primitive_type(type_node.name)});")
        elif isinstance(type_node, StringType):
            self._write(f"    {prefix}total_bytes += sizeof(std::uint32_t) + message.{name}.size();")
        elif isinstance(type_node, BytesType):
            self._write(f"    {prefix}total_bytes += sizeof(std::uint32_t) + message.{name}.size;")
        elif isinstance(type_node, ArrayType):
            element_cpp = self._cpp_primitive_type(type_node.element_type.name)
            self._write(f"    {prefix}total_bytes += sizeof({element_cpp}) * {type_node.length};")
        elif isinstance(type_node, ListType):
            if prefix:
                self._write(f"    if (message.has_{name}) {{")
                self._emit_size_for_list(type_node, f"message.{name}", LoopNesting("        "))
                self._write("    }")
            else:
                self._emit_size_for_list(type_node, f"message.{name}", LoopNesting("    "))
        elif isinstance(type_node, ReferenceType):
            self._write(f"    {prefix}total_bytes += encoded_size(message.{name});")
        else:
            raise RuntimeError(f"Unknown field type in size: {type_node}")

    def _emit_size_for_list(self, list_type: ListType, expr: str, nesting: LoopNesting):
        indent = nesting.indent
        loop_var = nesting.loop_variable
        inner_indent = indent + "    "
        self._write(f"{indent}total_bytes += sizeof(std::uint32_t);")
        element_type = list_type.element_type
        if isinstance(element_type, PrimitiveType):
            element_cpp = self._cpp_primitive_type(element_type.name)
            self._write(f"{indent}total_bytes += sizeof({element_cpp}) * {expr}.size;")
        elif isinstance(element_type, StringType):
            self._write(f"{indent}for (std::size_t {loop_var} = 0; {loop_var} < {expr}.size; ++{loop_var}) {{")
            self._write(f"{inner_indent}total_bytes += sizeof(std::uint32_t) + {expr}.data[{loop_var}].size();")
            self._write(f"{indent}}}")
        elif isinstance(element_type, BytesType):
            self._write(f"{indent}for (std::size_t {loop_var} = 0; {loop_var} < {expr}.size; ++{loop_var}) {{")
            self._write(f"{inner_indent}total_bytes += sizeof(std::uint32_t) + {expr}.data[{loop_var}].size;")
            self._write(f"{indent}}}")
        elif isinstance(element_type, ReferenceType):
            self._write(f"{indent}for (std::size_t {loop_var} = 0; {loop_var} < {expr}.size; ++{loop_var}) {{")
            self._write(f"{inner_indent}total_bytes += encoded_size({expr}.data[{loop_var}]);")
            self._write(f"{indent}}}")
        elif isinstance(element_type, ListType):
            self._write(f"{indent}for (std::size_t {loop_var} = 0; {loop_var} < {expr}.size; ++{loop_var}) {{")
            self._emit_size_for_list(element_type, f"{expr}.data[{loop_var}]", nesting.inner())
            self._write(f"{indent}}}")
        else:
            raise RuntimeError(f"Unsupported list element type in size: {element_type}")

    # ------------------------------------------------------------------
    # encode
    # ------------------------------------------------------------------

    def _emit_encode_impl(self, msg: MessageDecl, enum_names=None):
        name = msg.name
        self._write(f"inline bool encode(const {name}& message, uint8_t* out_buffer, std::size_t out_size, std::size_t& bytes_written, "
                    f"std::size_t& bytes_needed) {{")
        if self._is_fixed_size(msg, enum_names):
            self._write("    bytes_needed = fixed_encoded_size(message);")
            self._write("    if (out_size < bytes_needed) { bytes_written = 0; return false; }")
            self._write("    if (out_size == bytes_needed) {")
            self._write("        encode_fast(message, out_buffer);")
            self._write("        bytes_written = bytes_needed;")
            self._write("        return true;")
            self._write("    }")
        else:
            self._write("    bytes_needed = encoded_size(message);")
            self._write("    if (out_size < bytes_needed) { bytes_written = 0; return false; }")
        if msg.fields:
            self._write("    uint8_t* write_cursor = out_buffer;")
            self._write("    std::size_t bytes_remaining = out_size;")
        else:
            self._write("    [[maybe_unused]] uint8_t* write_cursor = out_buffer;")
            self._write("    [[maybe_unused]] std::size_t bytes_remaining = out_size;")
        for field in msg.fields:
            self._emit_encode_field(field)
        self._write("    bytes_written = static_cast<std::size_t>(write_cursor - out_buffer);")
        self._write("    return true;")
        self._write("}")

    def _emit_encode_field(self, field: Field):
        type_node = field.type
        name = field.name

        if field.optional:
            self._write("    if (bytes_remaining < 1) return false;")
            self._write(f"    *write_cursor = message.has_{name} ? 1 : 0;")
            self._write("    write_cursor += 1;")
            self._write("    bytes_remaining -= 1;")
            self._write(f"    if (!message.has_{name}) {{")
            self._write(f"        goto skip_field_{name};")
            self._write("    }")

        if isinstance(type_node, PrimitiveType):
            width = self._primitive_wire_size(type_node.name)
            self._write(f"    if (bytes_remaining < {width}) return false;")
            self._emit_write_primitive(type_node.name, f"message.{name}", "    ")
            self._write(f"    write_cursor += {width};")
            self._write(f"    bytes_remaining -= {width};")
        elif isinstance(type_node, StringType):
            self._emit_encode_length_and_contents(f"string_length_{name}", f"message.{name}.size()", f"message.{name}.data()")
        elif isinstance(type_node, BytesType):
            self._emit_encode_length_and_contents(f"bytes_length_{name}", f"message.{name}.size", f"message.{name}.data")
        elif isinstance(type_node, ArrayType):
            self._emit_encode_array(type_node, name)
        elif isinstance(type_node, ListType):
            self._emit_encode_list(type_node, f"message.{name}", name, LoopNesting("    "))
        elif isinstance(type_node, ReferenceType):
            self._write("    {")
            self._write("        std::size_t element_bytes_written = 0;")
            self._write("        std::size_t element_bytes_needed = 0;")
            self._write(f"        if (!encode(message.{name}, write_cursor, bytes_remaining, element_bytes_written, element_bytes_needed)) return false;")
            self._write("        write_cursor += element_bytes_written;")
            self._write("        bytes_remaining -= element_bytes_written;")
            self._write("    }")
        else:
            raise RuntimeError(f"Unknown field type in encode: {type_node}")

        if field.optional:
            self._write(f"skip_field_{name}: ;")

    def _emit_encode_length_and_contents(self, length_variable: str, size: str, data: str):
        """Writes the encoding of a string or bytes field: its length, in a variable named @p length_variable, then its
        contents. @p size and @p data are the C++ expressions for the field's size and the start of its contents."""
        self._write("    {")
        self._write("        if (bytes_remaining < sizeof(std::uint32_t)) return false;")
        self._write(f"        std::uint32_t {length_variable} = static_cast<std::uint32_t>({size});")
        self._write(f"        write_uint32_le(write_cursor, {length_variable});")
        self._write("        write_cursor += sizeof(std::uint32_t);")
        self._write("        bytes_remaining -= sizeof(std::uint32_t);")
        self._write(f"        if (bytes_remaining < {size}) return false;")
        self._write(f"        std::memcpy(write_cursor, {data}, {size});")
        self._write(f"        write_cursor += {size};")
        self._write(f"        bytes_remaining -= {size};")
        self._write("    }")

    def _emit_encode_array(self, array_type: ArrayType, field_name: str):
        element_name = array_type.element_type.name
        length = array_type.length
        if element_name == "i8":
            self._write(f"    if (bytes_remaining < {length}) return false;")
            self._write(f"    std::memcpy(write_cursor, message.{field_name}.data(), {length});")
            self._write(f"    write_cursor += {length};")
            self._write(f"    bytes_remaining -= {length};")
        else:
            width = self._primitive_wire_size(element_name)
            self._write(f"    for (std::size_t i = 0; i < {length}; ++i) {{")
            self._write(f"        if (bytes_remaining < {width}) return false;")
            self._emit_write_primitive(element_name, f"message.{field_name}[i]", "        ")
            self._write(f"        write_cursor += {width};")
            self._write(f"        bytes_remaining -= {width};")
            self._write("    }")

    def _emit_encode_list(self, list_type: ListType, expr: str, suffix: str, nesting: LoopNesting):
        indent = nesting.indent
        loop_var = nesting.loop_variable
        inner_indent = indent + "    "
        self._write(f"{indent}if (bytes_remaining < sizeof(std::uint32_t)) return false;")
        self._write(f"{indent}write_uint32_le(write_cursor, static_cast<std::uint32_t>({expr}.size));")
        self._write(f"{indent}write_cursor += sizeof(std::uint32_t);")
        self._write(f"{indent}bytes_remaining -= sizeof(std::uint32_t);")
        element_type = list_type.element_type
        if isinstance(element_type, PrimitiveType):
            width = self._primitive_wire_size(element_type.name)
            self._write(f"{indent}for (std::size_t {loop_var} = 0; {loop_var} < {expr}.size; ++{loop_var}) {{")
            self._write(f"{inner_indent}if (bytes_remaining < {width}) return false;")
            self._emit_write_primitive(element_type.name, f"{expr}.data[{loop_var}]", inner_indent)
            self._write(f"{inner_indent}write_cursor += {width};")
            self._write(f"{inner_indent}bytes_remaining -= {width};")
            self._write(f"{indent}}}")
        elif isinstance(element_type, (StringType, BytesType)):
            self._emit_encode_list_of_strings_or_bytes(element_type, expr, suffix, nesting)
        elif isinstance(element_type, ReferenceType):
            self._write(f"{indent}for (std::size_t {loop_var} = 0; {loop_var} < {expr}.size; ++{loop_var}) {{")
            self._write(f"{inner_indent}std::size_t element_bytes_written_{suffix} = 0;")
            self._write(f"{inner_indent}std::size_t element_bytes_needed_{suffix} = 0;")
            self._write(f"{inner_indent}if (!encode({expr}.data[{loop_var}], write_cursor, bytes_remaining, "
                        f"element_bytes_written_{suffix}, element_bytes_needed_{suffix})) return false;")
            self._write(f"{inner_indent}write_cursor += element_bytes_written_{suffix};")
            self._write(f"{inner_indent}bytes_remaining -= element_bytes_written_{suffix};")
            self._write(f"{indent}}}")
        elif isinstance(element_type, ListType):
            self._write(f"{indent}for (std::size_t {loop_var} = 0; {loop_var} < {expr}.size; ++{loop_var}) {{")
            self._emit_encode_list(element_type, f"{expr}.data[{loop_var}]", f"{suffix}_{loop_var}", nesting.inner())
            self._write(f"{indent}}}")
        else:
            raise RuntimeError(f"Unsupported list element type in encode: {element_type}")

    def _emit_encode_list_of_strings_or_bytes(self, element_type, expr: str, suffix: str, nesting: LoopNesting):
        """Writes the loop that encodes each element of a list of strings or of bytes: its length, then its contents. A
        string's size and contents are size() and data(); a BytesView's are size and data."""
        indent = nesting.indent
        loop_var = nesting.loop_variable
        inner_indent = indent + "    "
        element = f"{expr}.data[{loop_var}]"
        if isinstance(element_type, StringType):
            size, data, length_variable = f"{element}.size()", f"{element}.data()", f"string_length_{suffix}_{loop_var}"
        else:
            size, data, length_variable = f"{element}.size", f"{element}.data", f"bytes_length_{suffix}_{loop_var}"
        self._write(f"{indent}for (std::size_t {loop_var} = 0; {loop_var} < {expr}.size; ++{loop_var}) {{")
        self._write(f"{inner_indent}if (bytes_remaining < sizeof(std::uint32_t) + {size}) return false;")
        self._write(f"{inner_indent}std::uint32_t {length_variable} = static_cast<std::uint32_t>({size});")
        self._write(f"{inner_indent}write_uint32_le(write_cursor, {length_variable});")
        self._write(f"{inner_indent}write_cursor += sizeof(std::uint32_t);")
        self._write(f"{inner_indent}bytes_remaining -= sizeof(std::uint32_t);")
        self._write(f"{inner_indent}std::memcpy(write_cursor, {data}, {size});")
        self._write(f"{inner_indent}write_cursor += {size};")
        self._write(f"{inner_indent}bytes_remaining -= {size};")
        self._write(f"{indent}}}")

    # ------------------------------------------------------------------
    # decode
    # ------------------------------------------------------------------

    def _message_requires_arena(self, msg: MessageDecl) -> bool:
        """Return True if decoding this message requires any arena allocation.

        A message requires arena allocation if it has any list field whose
        element type is not a primitive — i.e. list<string>, list<Message>,
        list<list<T>>, or any nested message that itself requires arena allocation.
        """
        for field in msg.fields:
            if self._type_requires_arena(field.type):
                return True
        return False

    def _type_requires_arena(self, type_node) -> bool:
        """Return True if decoding this type requires any arena allocation."""
        if isinstance(type_node, ListType):
            element_type = type_node.element_type
            if isinstance(element_type, PrimitiveType):
                return False  # little-endian: zero-copy pointer into wire buffer
            return True  # string, message, or nested list all need arena
        if isinstance(type_node, ReferenceType):
            return True  # nested message may need arena (conservative)
        return False

    def _emit_decode_view_impl(self, msg: MessageDecl):
        name = msg.name
        requires_arena = self._message_requires_arena(msg)
        if msg.fields:
            self._write(f"inline bool decode_{name}({name}View& out, const uint8_t*& read_cursor, "
                        "std::size_t& bytes_remaining, [[maybe_unused]] pubsub_itc_fw::BumpAllocator& decode_arena, "
                        f"[[maybe_unused]] std::size_t& arena_bytes_needed) {{")
        else:
            self._write(f"inline bool decode_{name}([[maybe_unused]] {name}View& out, "
                        "[[maybe_unused]] const uint8_t*& read_cursor, [[maybe_unused]] std::size_t& bytes_remaining, "
                        "[[maybe_unused]] pubsub_itc_fw::BumpAllocator& decode_arena, "
                        f"[[maybe_unused]] std::size_t& arena_bytes_needed) {{")
        if requires_arena:
            self._write("    bool arena_exhausted = false;")
        for field in msg.fields:
            self._emit_decode_field(field)
        if requires_arena:
            self._write("    return !arena_exhausted;")
        else:
            self._write("    return true;")
        self._write("}")

    def _emit_decode_field(self, field: Field):
        type_node = field.type
        fname = field.name

        if field.optional:
            # A message that ends where an optional field would begin was encoded before the field
            # existed, so the field is absent. That is how a field is added to a message whose
            # earlier encodings are still read, such as the records in a write-ahead log.
            self._write(f"    if (bytes_remaining == 0) {{ out.has_{fname} = false; goto skip_field_{fname}; }}")
            self._write("    {")
            self._write("        std::uint8_t presence_flag = *read_cursor;")
            self._write("        read_cursor += 1;")
            self._write("        bytes_remaining -= 1;")
            self._write(f"        out.has_{fname} = (presence_flag != 0);")
            self._write(f"        if (!out.has_{fname}) goto skip_field_{fname};")
            self._write("    }")

        if isinstance(type_node, PrimitiveType):
            width = self._primitive_wire_size(type_node.name)
            cpp = self._cpp_primitive_type(type_node.name)
            self._write(f"    if (bytes_remaining < {width}) return false;")
            self._emit_read_primitive(type_node.name, cpp, f"out.{fname}", indent="    ")
            self._write(f"    read_cursor += {width};")
            self._write(f"    bytes_remaining -= {width};")
        elif isinstance(type_node, StringType):
            self._emit_decode_length_and_contents(fname, f"std::string_view(reinterpret_cast<const char*>(read_cursor), len_{fname})")
        elif isinstance(type_node, BytesType):
            self._emit_decode_length_and_contents(fname, f"BytesView{{read_cursor, static_cast<std::size_t>(len_{fname})}}")
        elif isinstance(type_node, ArrayType):
            self._emit_decode_array(type_node, fname)
        elif isinstance(type_node, ListType):
            self._emit_decode_list(type_node, f"out.{fname}", fname, LoopNesting("    "))
        elif isinstance(type_node, ReferenceType):
            self._write(f"    if (!decode_{type_node.name}(out.{fname}, read_cursor, bytes_remaining, decode_arena, arena_bytes_needed)) return false;")
        else:
            raise RuntimeError(f"Unknown field type in decode: {type_node}")

        if field.optional:
            self._write(f"skip_field_{fname}: ;")

    def _emit_decode_length_and_contents(self, field_name: str, value: str):
        """Writes the decoding of a string or bytes field: its length, in len_<field_name>, then its contents, which
        become the C++ expression @p value, a view of the received bytes."""
        self._write("    {")
        self._write("        if (bytes_remaining < sizeof(std::uint32_t)) return false;")
        self._write(f"        std::uint32_t len_{field_name} = read_uint32_le(read_cursor);")
        self._write("        read_cursor += sizeof(std::uint32_t);")
        self._write("        bytes_remaining -= sizeof(std::uint32_t);")
        self._write(f"        if (bytes_remaining < static_cast<std::size_t>(len_{field_name})) return false;")
        self._write(f"        out.{field_name} = {value};")
        self._write(f"        read_cursor += len_{field_name};")
        self._write(f"        bytes_remaining -= static_cast<std::size_t>(len_{field_name});")
        self._write("    }")

    def _emit_decode_array(self, array_type: ArrayType, field_name: str):
        element_name = array_type.element_type.name
        element_cpp = self._cpp_primitive_type(element_name)
        length = array_type.length
        self._write(f"    for (std::size_t i = 0; i < {length}; ++i) {{")
        width = self._primitive_wire_size(element_name)
        self._write(f"        if (bytes_remaining < {width}) return false;")
        self._emit_read_primitive(element_name, element_cpp, f"out.{field_name}[i]", indent="        ")
        self._write(f"        read_cursor += {width};")
        self._write(f"        bytes_remaining -= {width};")
        self._write("    }")

    def _emit_decode_list(self, list_type: ListType, expr: str, suffix: str, nesting: LoopNesting):
        indent = nesting.indent
        inner_indent = indent + "    "
        self._write(f"{indent}if (bytes_remaining < sizeof(std::uint32_t)) return false;")
        self._write(f"{indent}{{")
        self._write(f"{inner_indent}std::uint32_t element_count_{suffix} = read_uint32_le(read_cursor);")
        self._write(f"{inner_indent}read_cursor += sizeof(std::uint32_t);")
        self._write(f"{inner_indent}bytes_remaining -= sizeof(std::uint32_t);")
        self._write(f"{inner_indent}{expr}.size = static_cast<std::size_t>(element_count_{suffix});")
        element_type = list_type.element_type
        if isinstance(element_type, PrimitiveType):
            self._emit_decode_list_of_primitives(element_type, expr, suffix, nesting)
        elif isinstance(element_type, (StringType, BytesType)):
            self._emit_decode_list_of_strings_or_bytes(element_type, expr, suffix, nesting)
        elif isinstance(element_type, (ReferenceType, ListType)):
            self._emit_decode_list_of_views(element_type, expr, suffix, nesting)
        else:
            raise RuntimeError(f"Unsupported list element type in decode: {element_type}")
        self._write(f"{indent}}}")

    def _emit_reserve_arena_space(self, indent: str, element_cpp: str, expr: str):
        """Writes the block that adds to arena_bytes_needed the space, aligned for @p element_cpp, of an array of that
        type as long as the list @p expr, so that a caller whose arena is too small learns how big it must be."""
        self._write(f"{indent}{{")
        self._write(f"{indent}    std::size_t arena_aligned_offset = (arena_bytes_needed + alignof({element_cpp}) - 1) & "
                    f"~(alignof({element_cpp}) - 1);")
        self._write(f"{indent}    arena_bytes_needed = arena_aligned_offset + sizeof({element_cpp}) * {expr}.size;")
        self._write(f"{indent}}}")

    def _emit_decode_list_of_primitives(self, element_type: PrimitiveType, expr: str, suffix: str, nesting: LoopNesting):
        """Writes the decoding of the elements of a list of primitives: on a little-endian host, a view of the received
        bytes; otherwise each element is read into space allocated from the arena."""
        loop_var = nesting.loop_variable
        inner_indent = nesting.indent + "    "
        element_cpp = self._cpp_primitive_type(element_type.name)
        width = self._primitive_wire_size(element_type.name)
        self._write(f"{inner_indent}{expr}.data = nullptr;")
        self._write(f"{inner_indent}if ({expr}.size > 0) {{")
        self._write(f"{inner_indent}#if HOST_IS_LITTLE_ENDIAN")
        self._write(f"{inner_indent}    std::size_t element_bytes_{suffix} = sizeof({element_cpp}) * {expr}.size;")
        self._write(f"{inner_indent}    if (bytes_remaining < element_bytes_{suffix}) return false;")
        self._write(f"{inner_indent}    {expr}.data = reinterpret_cast<{element_cpp}*>(const_cast<uint8_t*>(read_cursor));")
        self._write(f"{inner_indent}    read_cursor += element_bytes_{suffix};")
        self._write(f"{inner_indent}    bytes_remaining -= element_bytes_{suffix};")
        self._write(f"{inner_indent}#else")
        self._emit_reserve_arena_space(inner_indent + "    ", element_cpp, expr)
        self._write(f"{inner_indent}    {expr}.data = decode_arena.allocate<{element_cpp}>({expr}.size);")
        self._write(f"{inner_indent}    if ({expr}.data == nullptr) arena_exhausted = true;")
        self._write(f"{inner_indent}    {element_cpp} dummy_primitive_{suffix}{{0}};")
        self._write(f"{inner_indent}    for (std::size_t {loop_var} = 0; {loop_var} < {expr}.size; ++{loop_var}) {{")
        self._write(f"{inner_indent}        if (bytes_remaining < {width}) return false;")
        self._write(f"{inner_indent}        {element_cpp}& primitive_element_{suffix} "
                    f"= arena_exhausted ? dummy_primitive_{suffix} : {expr}.data[{loop_var}];")
        self._emit_read_primitive(element_type.name, element_cpp, f"primitive_element_{suffix}", indent=inner_indent + "        ")
        self._write(f"{inner_indent}        read_cursor += {width};")
        self._write(f"{inner_indent}        bytes_remaining -= {width};")
        self._write(f"{inner_indent}    }}")
        self._write(f"{inner_indent}#endif")
        self._write(f"{inner_indent}}}")

    def _emit_decode_list_of_strings_or_bytes(self, element_type, expr: str, suffix: str, nesting: LoopNesting):
        """Writes the decoding of the elements of a list of strings or of bytes: an array of views allocated from the
        arena, each a view of the received bytes."""
        loop_var = nesting.loop_variable
        inner_indent = nesting.indent + "    "
        if isinstance(element_type, StringType):
            element_cpp = "std::string_view"
            length = f"str_len_{suffix}_{loop_var}"
            value = f"std::string_view(reinterpret_cast<const char*>(read_cursor), {length})"
        else:
            element_cpp = "BytesView"
            length = f"bytes_len_{suffix}_{loop_var}"
            value = f"BytesView{{read_cursor, static_cast<std::size_t>({length})}}"
        self._emit_reserve_arena_space(inner_indent, element_cpp, expr)
        self._write(f"{inner_indent}{expr}.data = nullptr;")
        self._write(f"{inner_indent}if ({expr}.size > 0) {{")
        self._write(f"{inner_indent}    {expr}.data = decode_arena.allocate<{element_cpp}>({expr}.size);")
        self._write(f"{inner_indent}    if ({expr}.data == nullptr) arena_exhausted = true;")
        self._write(f"{inner_indent}    for (std::size_t {loop_var} = 0; {loop_var} < {expr}.size; ++{loop_var}) {{")
        self._write(f"{inner_indent}        if (bytes_remaining < sizeof(std::uint32_t)) return false;")
        self._write(f"{inner_indent}        std::uint32_t {length} = read_uint32_le(read_cursor);")
        self._write(f"{inner_indent}        read_cursor += sizeof(std::uint32_t);")
        self._write(f"{inner_indent}        bytes_remaining -= sizeof(std::uint32_t);")
        self._write(f"{inner_indent}        if (bytes_remaining < static_cast<std::size_t>({length})) return false;")
        self._write(f"{inner_indent}        if (!arena_exhausted) {{")
        self._write(f"{inner_indent}            {expr}.data[{loop_var}] = {value};")
        self._write(f"{inner_indent}        }}")
        self._write(f"{inner_indent}        read_cursor += {length};")
        self._write(f"{inner_indent}        bytes_remaining -= static_cast<std::size_t>({length});")
        self._write(f"{inner_indent}    }}")
        self._write(f"{inner_indent}}}")

    def _emit_decode_list_of_views(self, element_type, expr: str, suffix: str, nesting: LoopNesting):
        """Writes the decoding of the elements of a list of messages or of lists: an array of views allocated from the
        arena, each element decoded into one. While the arena is exhausted each element is decoded into a dummy view,
        so that the bytes are still read and the caller learns how much arena it needed."""
        loop_var = nesting.loop_variable
        inner_indent = nesting.indent + "    "
        if isinstance(element_type, ReferenceType):
            element_cpp = f"{element_type.name}View"
        else:
            element_cpp = self._cpp_type_view(element_type)
        self._emit_reserve_arena_space(inner_indent, element_cpp, expr)
        self._write(f"{inner_indent}{expr}.data = nullptr;")
        self._write(f"{inner_indent}if ({expr}.size > 0) {{")
        self._write(f"{inner_indent}    {expr}.data = decode_arena.allocate<{element_cpp}>({expr}.size);")
        self._write(f"{inner_indent}    if ({expr}.data == nullptr) arena_exhausted = true;")
        self._write(f"{inner_indent}    {element_cpp} dummy_{suffix}{{}};")
        self._write(f"{inner_indent}    for (std::size_t {loop_var} = 0; {loop_var} < {expr}.size; ++{loop_var}) {{")
        self._write(f"{inner_indent}        const std::size_t bytes_before_element_{suffix} = bytes_remaining;")
        self._write(f"{inner_indent}        {element_cpp}& element_{suffix} = arena_exhausted ? dummy_{suffix} : {expr}.data[{loop_var}];")
        self._write(f"{inner_indent}        element_{suffix} = {element_cpp}{{}};")
        if isinstance(element_type, ReferenceType):
            self._write(f"{inner_indent}        if (!decode_{element_type.name}(element_{suffix}, read_cursor, "
                        "bytes_remaining, decode_arena, arena_bytes_needed)) return false;")
        else:
            self._emit_decode_list(element_type, f"element_{suffix}", f"{suffix}_{loop_var}", nesting.inner(" " * 12))
        self._emit_stop_after_entry_from_no_bytes(inner_indent + "        ", f"bytes_before_element_{suffix}", "arena_exhausted && ")
        self._write(f"{inner_indent}    }}")
        self._write(f"{inner_indent}}}")

    def _emit_stop_after_entry_from_no_bytes(self, indent: str, bytes_before: str, condition_prefix: str):
        """Writes the check that ends a list's loop once an entry has been read from no bytes at all.

        An optional field missing because the input has ended reads as absent, so an entry made only of optional fields
        is read from no bytes once the input is used up, and so is every entry after it, the same way. A count written
        by a careless or hostile sender, up to 4,294,967,295, would otherwise be looped over entry by entry long after
        the input ended: seconds of a thread's time for one message of a few bytes. Stopping gives the result the full
        loop would have given. In a decoder the check applies only once the arena is exhausted, which means the decode
        fails anyway, and adds nothing to arena_bytes_needed, because an entry read from no bytes holds no list; while
        the arena holds the entries, the loop is bounded by the arena's size and each entry is still written."""
        self._write(f"{indent}if ({condition_prefix}{bytes_before} == 0) break;")

    # ------------------------------------------------------------------
    # skip
    # ------------------------------------------------------------------

    def _emit_skip_impl(self, msg: MessageDecl):
        if msg.fields:
            self._write(f"inline bool skip_{msg.name}(const uint8_t*& read_cursor, std::size_t& bytes_remaining) {{")
        else:
            self._write(f"inline bool skip_{msg.name}([[maybe_unused]] const uint8_t*& read_cursor, [[maybe_unused]] std::size_t& bytes_remaining) {{")
        for field in msg.fields:
            self._emit_skip_field(field)
        self._write("    return true;")
        self._write("}")

    def _emit_skip_field(self, field: Field):
        type_node = field.type
        name = field.name

        if field.optional:
            # As in decoding: a message that ends where an optional field would begin lacks it.
            self._write(f"    if (bytes_remaining == 0) goto skip_field_{name};")
            self._write("    {")
            self._write("        std::uint8_t presence_flag = *read_cursor;")
            self._write("        read_cursor += 1;")
            self._write("        bytes_remaining -= 1;")
            self._write(f"        if (!presence_flag) goto skip_field_{name};")
            self._write("    }")

        if isinstance(type_node, PrimitiveType):
            width = self._primitive_wire_size(type_node.name)
            self._write(f"    if (bytes_remaining < {width}) return false;")
            self._write(f"    read_cursor += {width};")
            self._write(f"    bytes_remaining -= {width};")
        elif isinstance(type_node, StringType):
            self._write("    if (bytes_remaining < sizeof(std::uint32_t)) return false;")
            self._write("    {")
            self._write("        std::uint32_t str_len = read_uint32_le(read_cursor);")
            self._write("        read_cursor += sizeof(std::uint32_t);")
            self._write("        bytes_remaining -= sizeof(std::uint32_t);")
            self._write("        if (bytes_remaining < static_cast<std::size_t>(str_len)) return false;")
            self._write("        read_cursor += str_len;")
            self._write("        bytes_remaining -= static_cast<std::size_t>(str_len);")
            self._write("    }")
        elif isinstance(type_node, BytesType):
            self._write("    if (bytes_remaining < sizeof(std::uint32_t)) return false;")
            self._write("    {")
            self._write("        std::uint32_t bytes_len = read_uint32_le(read_cursor);")
            self._write("        read_cursor += sizeof(std::uint32_t);")
            self._write("        bytes_remaining -= sizeof(std::uint32_t);")
            self._write("        if (bytes_remaining < static_cast<std::size_t>(bytes_len)) return false;")
            self._write("        read_cursor += bytes_len;")
            self._write("        bytes_remaining -= static_cast<std::size_t>(bytes_len);")
            self._write("    }")
        elif isinstance(type_node, ArrayType):
            total = f"{type_node.length} * {self._primitive_wire_size(type_node.element_type.name)}"
            self._write(f"    if (bytes_remaining < {total}) return false;")
            self._write(f"    read_cursor += {total};")
            self._write(f"    bytes_remaining -= {total};")
        elif isinstance(type_node, ListType):
            self._emit_skip_list(type_node, LoopNesting("    "))
        elif isinstance(type_node, ReferenceType):
            self._write(f"    if (!skip_{type_node.name}(read_cursor, bytes_remaining)) return false;")
        else:
            raise RuntimeError(f"Unknown field type in skip: {type_node}")

        if field.optional:
            self._write(f"skip_field_{name}: ;")

    def _emit_skip_list(self, list_type: ListType, nesting: LoopNesting):
        indent = nesting.indent
        loop_var = nesting.loop_variable
        # The count of a list nested inside another is named for its own loop variable, so that an inner list's count does
        # not hide the outer list's, which -Wshadow reports as an error.
        count_var = "skip_count" if loop_var == "i" else f"skip_count_{loop_var}"
        inner_indent = indent + "    "
        self._write(f"{indent}if (bytes_remaining < sizeof(std::uint32_t)) return false;")
        self._write(f"{indent}{{")
        self._write(f"{inner_indent}std::uint32_t {count_var} = read_uint32_le(read_cursor);")
        self._write(f"{inner_indent}read_cursor += sizeof(std::uint32_t);")
        self._write(f"{inner_indent}bytes_remaining -= sizeof(std::uint32_t);")
        element_type = list_type.element_type
        if isinstance(element_type, PrimitiveType):
            element_cpp = self._cpp_primitive_type(element_type.name)
            self._write(f"{inner_indent}std::size_t skip_bytes = sizeof({element_cpp}) * static_cast<std::size_t>({count_var});")
            self._write(f"{inner_indent}if (bytes_remaining < skip_bytes) return false;")
            self._write(f"{inner_indent}read_cursor += skip_bytes;")
            self._write(f"{inner_indent}bytes_remaining -= skip_bytes;")
        elif isinstance(element_type, StringType):
            self._write(f"{inner_indent}for (std::size_t {loop_var} = 0; {loop_var} < {count_var}; ++{loop_var}) {{")
            self._write(f"{inner_indent}    if (bytes_remaining < sizeof(std::uint32_t)) return false;")
            self._write(f"{inner_indent}    std::uint32_t str_len = read_uint32_le(read_cursor);")
            self._write(f"{inner_indent}    read_cursor += sizeof(std::uint32_t);")
            self._write(f"{inner_indent}    bytes_remaining -= sizeof(std::uint32_t);")
            self._write(f"{inner_indent}    if (bytes_remaining < static_cast<std::size_t>(str_len)) return false;")
            self._write(f"{inner_indent}    read_cursor += str_len;")
            self._write(f"{inner_indent}    bytes_remaining -= static_cast<std::size_t>(str_len);")
            self._write(f"{inner_indent}}}")
        elif isinstance(element_type, BytesType):
            self._write(f"{inner_indent}for (std::size_t {loop_var} = 0; {loop_var} < {count_var}; ++{loop_var}) {{")
            self._write(f"{inner_indent}    if (bytes_remaining < sizeof(std::uint32_t)) return false;")
            self._write(f"{inner_indent}    std::uint32_t bytes_len = read_uint32_le(read_cursor);")
            self._write(f"{inner_indent}    read_cursor += sizeof(std::uint32_t);")
            self._write(f"{inner_indent}    bytes_remaining -= sizeof(std::uint32_t);")
            self._write(f"{inner_indent}    if (bytes_remaining < static_cast<std::size_t>(bytes_len)) return false;")
            self._write(f"{inner_indent}    read_cursor += bytes_len;")
            self._write(f"{inner_indent}    bytes_remaining -= static_cast<std::size_t>(bytes_len);")
            self._write(f"{inner_indent}}}")
        elif isinstance(element_type, ReferenceType):
            self._write(f"{inner_indent}for (std::size_t {loop_var} = 0; {loop_var} < {count_var}; ++{loop_var}) {{")
            self._write(f"{inner_indent}    const std::size_t bytes_before_element_{loop_var} = bytes_remaining;")
            self._write(f"{inner_indent}    if (!skip_{element_type.name}(read_cursor, bytes_remaining)) return false;")
            self._emit_stop_after_entry_from_no_bytes(inner_indent + "    ", f"bytes_before_element_{loop_var}", "")
            self._write(f"{inner_indent}}}")
        elif isinstance(element_type, ListType):
            self._write(f"{inner_indent}for (std::size_t {loop_var} = 0; {loop_var} < {count_var}; ++{loop_var}) {{")
            self._emit_skip_list(element_type, nesting.inner(" " * 8))
            self._write(f"{inner_indent}}}")
        else:
            raise RuntimeError(f"Unsupported list element type in skip: {element_type}")
        self._write(f"{indent}}}")

    # ------------------------------------------------------------------
    # decode wrapper (public API)
    # ------------------------------------------------------------------

    def _emit_decode_wrapper(self, msg: MessageDecl):
        name = msg.name
        view = f"{name}View"
        self._write(f"[[nodiscard]] inline bool decode({view}& out,")
        self._write("                                 const uint8_t* buffer,")
        self._write("                                 std::size_t bytes_available,")
        self._write("                                 std::size_t& bytes_consumed,")
        self._write("                                 [[maybe_unused]] pubsub_itc_fw::BumpAllocator& decode_arena,")
        self._write("                                 std::size_t& arena_bytes_needed)")
        self._write("{")
        self._write("    const uint8_t* cursor = buffer;")
        self._write("    std::size_t remaining = bytes_available;")
        self._write("    arena_bytes_needed = 0;")
        self._write(f"    if (!decode_{name}(out, cursor, remaining, decode_arena, arena_bytes_needed)) {{")
        self._write("        return false;")
        self._write("    }")
        self._write("    bytes_consumed = bytes_available - remaining;")
        self._write("    return true;")
        self._write("}")

    # ------------------------------------------------------------------
    # Arena sizing helpers
    # ------------------------------------------------------------------

    def _emit_max_decode_arena_bytes(self, msg: MessageDecl):
        self._write(f"inline constexpr std::size_t max_decode_arena_bytes_{msg.name}([[maybe_unused]] std::size_t max_elements_per_list = 256) {{")
        self._write("    std::size_t total = 0;")
        for field in msg.fields:
            self._emit_decode_arena_size_for_field(field.type, "total", "    ", max_depth=8)
        self._write("    return total;")
        self._write("}")

    def _emit_decode_arena_size_for_field(self, type_node, total_var: str, indent: str, *, max_depth: int):
        if max_depth == 0:
            return
        if isinstance(type_node, ListType):
            element_type = type_node.element_type
            if isinstance(element_type, PrimitiveType):
                element_cpp = self._cpp_primitive_type(element_type.name)
                self._write(f"{indent}{total_var} += sizeof({element_cpp}) * max_elements_per_list;")
            elif isinstance(element_type, StringType):
                self._write(f"{indent}{total_var} += sizeof(std::string_view) * max_elements_per_list;")
            elif isinstance(element_type, BytesType):
                self._write(f"{indent}{total_var} += sizeof(BytesView) * max_elements_per_list;")
            elif isinstance(element_type, ReferenceType):
                self._write(f"{indent}{total_var} += sizeof({element_type.name}View) * max_elements_per_list;")
                self._write(f"{indent}{total_var} += max_elements_per_list * max_decode_arena_bytes_{element_type.name}(max_elements_per_list);")
            elif isinstance(element_type, ListType):
                inner_cpp = self._cpp_type_view(element_type)
                self._write(f"{indent}{total_var} += sizeof(ListView<{inner_cpp}>) * max_elements_per_list;")
                self._emit_decode_arena_size_for_field(element_type, total_var, indent, max_depth=max_depth - 1)
        elif isinstance(type_node, ReferenceType):
            self._write(f"{indent}{total_var} += max_decode_arena_bytes_{type_node.name}(max_elements_per_list);")

    def _emit_max_encode_arena_bytes(self, msg: MessageDecl):
        self._write(f"inline constexpr std::size_t max_encode_arena_bytes_{msg.name}([[maybe_unused]] std::size_t max_elements_per_list = 256) {{")
        self._write("    std::size_t total = 0;")
        for field in msg.fields:
            self._emit_encode_arena_size_for_field(field.type, "total", "    ", max_depth=8)
        self._write("    return total;")
        self._write("}")

    def _emit_encode_arena_size_for_field(self, type_node, total_var: str, indent: str, *, max_depth: int):
        if max_depth == 0:
            return
        if isinstance(type_node, ListType):
            element_type = type_node.element_type
            if isinstance(element_type, PrimitiveType):
                element_cpp = self._cpp_primitive_type(element_type.name)
                self._write(f"{indent}{total_var} += sizeof({element_cpp}) * max_elements_per_list;")
            elif isinstance(element_type, StringType):
                self._write(f"{indent}{total_var} += sizeof(std::string_view) * max_elements_per_list;")
            elif isinstance(element_type, BytesType):
                self._write(f"{indent}{total_var} += sizeof(BytesView) * max_elements_per_list;")
            elif isinstance(element_type, ReferenceType):
                self._write(f"{indent}{total_var} += sizeof({element_type.name}) * max_elements_per_list;")
                self._write(f"{indent}{total_var} += max_elements_per_list * max_encode_arena_bytes_{element_type.name}(max_elements_per_list);")
            elif isinstance(element_type, ListType):
                inner_cpp = self._cpp_type_owning(element_type)
                self._write(f"{indent}{total_var} += sizeof(ListView<{inner_cpp}>) * max_elements_per_list;")
                self._emit_encode_arena_size_for_field(element_type, total_var, indent, max_depth=max_depth - 1)
        elif isinstance(type_node, ReferenceType):
            self._write(f"{indent}{total_var} += max_encode_arena_bytes_{type_node.name}(max_elements_per_list);")

    # ------------------------------------------------------------------
    # Primitive wire-format helpers
    # ------------------------------------------------------------------

    def _primitive_wire_size(self, primitive_name: str) -> int:
        return WIRE_SIZE_IN_BYTES[primitive_name]

    def _emit_write_primitive(self, primitive_name: str, expr: str, indent: str):
        if primitive_name in ("i8", "char"):
            self._write(f"{indent}*write_cursor = static_cast<std::uint8_t>({expr});")
        elif primitive_name == "bool":
            self._write(f"{indent}*write_cursor = {expr} ? 1 : 0;")
        elif primitive_name == "i16":
            self._write(f"{indent}write_uint16_le(write_cursor, static_cast<std::uint16_t>({expr}));")
        elif primitive_name == "i32":
            self._write(f"{indent}write_uint32_le(write_cursor, static_cast<std::uint32_t>({expr}));")
        elif primitive_name in ("i64", "datetime_ns"):
            self._write(f"{indent}write_uint64_le(write_cursor, static_cast<std::uint64_t>({expr}));")
        else:
            raise RuntimeError(f"Unsupported primitive type in write: {primitive_name}")

    def _emit_read_primitive(self, primitive_name: str, cpp_type: str, target: str, *, indent: str):
        if primitive_name == "i8":
            self._write(f"{indent}{target} = static_cast<{cpp_type}>(*read_cursor);")
        elif primitive_name == "char":
            self._write(f"{indent}{target} = static_cast<char>(*read_cursor);")
        elif primitive_name == "bool":
            self._write(f"{indent}{target} = (*read_cursor != 0);")
        elif primitive_name == "i16":
            self._write(f"{indent}{target} = static_cast<{cpp_type}>(read_uint16_le(read_cursor));")
        elif primitive_name == "i32":
            self._write(f"{indent}{target} = static_cast<{cpp_type}>(read_uint32_le(read_cursor));")
        elif primitive_name in ("i64", "datetime_ns"):
            self._write(f"{indent}{target} = static_cast<{cpp_type}>(read_uint64_le(read_cursor));")
        else:
            raise RuntimeError(f"Unsupported primitive type in read: {primitive_name}")

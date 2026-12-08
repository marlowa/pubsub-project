# Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
# SPDX-License-Identifier: Apache-2.0
"""Pybind11 binding code generator for the pubsub_itc_fw DSL."""

from __future__ import annotations

from dataclasses import dataclass, field as dataclass_field
from typing import List, Set, Tuple

from .ast import (
    ArrayType,
    BytesType,
    DslFile,
    Field,
    ListType,
    MessageDecl,
    PrimitiveType,
    ReferenceType,
    StringType,
)
from .generator_cpp import CppGenerator
from .primitive_types import CPP_TYPE
from .loop_nesting import LoopNesting


@dataclass
class Pybind11Generator:
    """Generates a pybind11 C++ binding source file from a validated DSL AST.

    The generated bindings expose:
      - EncodedBuffer: a view over an encoded byte buffer
      - ListView<T> bindings for each list type used in the schema
      - Owning struct bindings (Xxx construction from Python kwargs for encode)
      - View struct bindings (XxxView returned from decode to Python)
      - encode_Xxx, decode_Xxx, encoded_size_Xxx functions per message

    Lifetime note for decode:
      XxxView fields may contain raw pointers into arena storage. To keep those
      pointers valid while Python holds the view, both the arena storage and the
      view are stored as static thread_local variables inside the decode lambda.
      This means callers must not call decode_Xxx again while still inspecting a
      previously returned view. This constraint is acceptable for the test harness.
    """

    namespace: str
    module_name: str = "dslgen"
    # The lines of the bindings source being generated. emit() clears them and joins them; every helper adds to them with
    # _write.
    _lines: List[str] = dataclass_field(default_factory=list, init=False, repr=False)

    def _write(self, line: str) -> None:
        """Adds @p line to the bindings source being generated."""
        self._lines.append(line)

    def emit(self, ast: DslFile) -> str:
        """Generate and return the complete pybind11 bindings source as a string."""
        ast = CppGenerator.with_lists_of_enums_as_lists_of_integers(ast)
        self._lines.clear()

        self._write('#include <pybind11/pybind11.h>')
        self._write('#include <pybind11/stl.h>')
        self._write('#include <vector>')
        self._write('#include "generated.hpp"')
        self._write('')
        self._write('namespace py = pybind11;')
        self._write(f'namespace ns = {self.namespace};')
        self._write('')

        self._write('struct EncodedBuffer {')
        self._write('    const std::uint8_t* data = nullptr;')
        self._write('    std::size_t size = 0;')
        self._write('};')
        self._write('')

        list_types: Set[Tuple[str, int]] = set()
        for decl in ast.declarations:
            if isinstance(decl, MessageDecl):
                for field in decl.fields:
                    self._collect_list_types(field.type, list_types)

        self._write(f'PYBIND11_MODULE({self.module_name}, m) {{')
        self._write('    m.doc() = "DSL-generated bindings";')
        self._write('')

        self._write('    py::class_<EncodedBuffer>(m, "EncodedBuffer", py::module_local())')
        self._write('        .def_readonly("data", &EncodedBuffer::data)')
        self._write('        .def_readonly("size", &EncodedBuffer::size)')
        self._write('        .def("__len__", [](const EncodedBuffer& b) { return b.size; })')
        self._write('        .def("__getitem__", [](const EncodedBuffer& b, std::size_t i) {')
        self._write('            if (i >= b.size) throw py::index_error();')
        self._write('            return static_cast<int>(b.data[i]);')
        self._write('        })')
        self._write('        .def("__iter__", [](const EncodedBuffer& b) {')
        self._write('            return py::make_iterator(b.data, b.data + b.size);')
        self._write('        }, py::keep_alive<0, 1>());')
        self._write('')

        for cpp_type, depth in sorted(list_types, key=lambda x: (x[1], x[0])):
            self._emit_listview_binding(cpp_type, depth)

        for decl in ast.declarations:
            if isinstance(decl, MessageDecl):
                self._emit_message_binding(decl)

        for decl in ast.declarations:
            if isinstance(decl, MessageDecl):
                self._emit_view_binding(decl)

        for decl in ast.declarations:
            if isinstance(decl, MessageDecl):
                self._emit_functions_binding(decl)

        self._write('}')
        self._write('')
        return "\n".join(self._lines)

    # ------------------------------------------------------------------
    # Type helpers
    # ------------------------------------------------------------------

    def _cpp_primitive(self, type_node: PrimitiveType) -> str:
        return CPP_TYPE[type_node.name]

    def _cpp_type_owning(self, type_node) -> str:
        """Return the C++ owning-side type string for a field type node."""
        if isinstance(type_node, PrimitiveType):
            return self._cpp_primitive(type_node)
        if isinstance(type_node, StringType):
            return "std::string_view"
        if isinstance(type_node, BytesType):
            return "ns::BytesView"
        if isinstance(type_node, ReferenceType):
            return f"ns::{type_node.name}"
        if isinstance(type_node, ListType):
            inner = self._cpp_type_owning(type_node.element_type)
            return f"ns::ListView<{inner}>"
        if isinstance(type_node, ArrayType):
            inner = self._cpp_type_owning(type_node.element_type)
            return f"std::array<{inner}, {type_node.length}>"
        raise RuntimeError(f"Unsupported type in _cpp_type_owning: {type_node}")

    def _cpp_type_view(self, type_node) -> str:
        """Return the C++ view-side type string for a field type node."""
        if isinstance(type_node, PrimitiveType):
            return self._cpp_primitive(type_node)
        if isinstance(type_node, StringType):
            return "std::string_view"
        if isinstance(type_node, BytesType):
            return "ns::BytesView"
        if isinstance(type_node, ReferenceType):
            return f"ns::{type_node.name}View"
        if isinstance(type_node, ListType):
            inner = self._cpp_type_view(type_node.element_type)
            return f"ns::ListView<{inner}>"
        if isinstance(type_node, ArrayType):
            inner = self._cpp_type_view(type_node.element_type)
            return f"std::array<{inner}, {type_node.length}>"
        raise RuntimeError(f"Unsupported type in _cpp_type_view: {type_node}")

    # ------------------------------------------------------------------
    # List type collection for ListView<T> binding generation
    # ------------------------------------------------------------------

    def _collect_list_types(self, type_node, acc: Set[Tuple[str, int]], depth: int = 1):
        """Record (base_cpp_view_type, depth) for every nesting level of a ListType.

        Ensures ListView<T> is registered before ListView<ListView<T>> in the
        pybind11 module, which is required for __getitem__ return types to be
        recognised correctly by pybind11.
        """
        if isinstance(type_node, ListType):
            elem = type_node.element_type
            if isinstance(elem, PrimitiveType):
                cpp = self._cpp_primitive(elem)
                for depth_level in range(1, depth + 1):
                    acc.add((cpp, depth_level))
            elif isinstance(elem, StringType):
                for depth_level in range(1, depth + 1):
                    acc.add(("std::string_view", depth_level))
            elif isinstance(elem, BytesType):
                for depth_level in range(1, depth + 1):
                    acc.add(("ns::BytesView", depth_level))
            elif isinstance(elem, ReferenceType):
                for depth_level in range(1, depth + 1):
                    acc.add((f"ns::{elem.name}View", depth_level))
            elif isinstance(elem, ListType):
                self._collect_list_types(elem, acc, depth + 1)
            else:
                raise RuntimeError(f"Unsupported list element type in bindings: {elem}")
        elif isinstance(type_node, ArrayType):
            self._collect_list_types(type_node.element_type, acc, depth)

    # ------------------------------------------------------------------
    # ListView<T> binding emission
    # ------------------------------------------------------------------

    def _emit_listview_binding(self, cpp_type: str, depth: int):
        safe_name = cpp_type.replace("::", "_").replace(" ", "_").replace("<", "_").replace(">", "_")
        instance_type = ""
        py_name = ""
        for depth_level in range(1, depth + 1):
            if depth_level == 1:
                instance_type = f'ns::ListView<{cpp_type}>'
                py_name = f'ListView_{safe_name}'
            else:
                instance_type = f'ns::ListView<{instance_type}>'
                py_name = f'ListView_{py_name}'

        self._write(f'    py::class_<{instance_type}>(m, "{py_name}", py::module_local())')
        self._write(f'        .def_readwrite("data", &{instance_type}::data)')
        self._write(f'        .def_readwrite("size", &{instance_type}::size)')
        self._write(f'        .def("__len__", []({instance_type} const& v) {{ return v.size; }})')
        if cpp_type == "ns::BytesView" and depth == 1:
            # BytesView has no registered Python type; convert each element to bytes.
            self._write(f'        .def("__getitem__", []({instance_type} const& v, std::size_t i) -> py::bytes {{')
            self._write('            if (i >= v.size) throw py::index_error();')
            self._write('            return py::bytes(reinterpret_cast<const char*>(v.data[i].data), v.data[i].size);')
            self._write('        })')
            self._write(f'        .def("__iter__", []({instance_type} const& v) {{')
            self._write('            py::list result;')
            self._write('            for (std::size_t i = 0; i < v.size; ++i) {')
            self._write('                result.append(py::bytes(reinterpret_cast<const char*>(v.data[i].data), v.data[i].size));')
            self._write('            }')
            self._write('            return result.attr("__iter__")();')
            self._write('        });')
        else:
            self._write(f'        .def("__getitem__", []({instance_type} const& v, std::size_t i) {{')
            self._write('            if (i >= v.size) throw py::index_error();')
            self._write('            return v.data[i];')
            self._write('        })')
            self._write(f'        .def("__iter__", []({instance_type} const& v) {{')
            self._write('            return py::make_iterator(v.begin(), v.end());')
            self._write('        }, py::keep_alive<0, 1>());')
        self._write('')

    # ------------------------------------------------------------------
    # Owning struct binding (for construction from Python kwargs and encode)
    # ------------------------------------------------------------------

    def _emit_message_binding(self, msg: MessageDecl):
        name = msg.name
        self._write(f'    py::class_<ns::{name}>(m, "{name}", py::module_local())')
        self._write('        .def(py::init([](py::kwargs kwargs) {')
        self._write(f'            ns::{name} obj{{}};')
        self._write('            for (auto& item : kwargs) {')
        self._write('                std::string key = py::str(item.first);')

        first_branch = True
        for field in msg.fields:
            first_branch = self._emit_field_kw_assign(field, first_branch)

        if first_branch:
            # No fields at all — any key is unknown.
            self._write('                {')
            self._write('                    throw py::type_error("Unknown field: " + key);')
            self._write('                }')
        else:
            self._write('                else {')
            self._write('                    throw py::type_error("Unknown field: " + key);')
            self._write('                }')
        self._write('            }')
        self._write('            return obj;')
        self._write('        }))')

        for field in msg.fields:
            if isinstance(field.type, BytesType):
                self._write(f'        .def_property("{field.name}",')
                self._write(f'            [](const ns::{name}& m) -> py::bytes {{')
                self._write(f'                return py::bytes(reinterpret_cast<const char*>(m.{field.name}.data), m.{field.name}.size);')
                self._write('            },')
                self._write(f'            [](ns::{name}& m, py::bytes val) {{')
                self._write(f'                static thread_local std::string bytes_str_{field.name};')
                self._write(f'                bytes_str_{field.name} = val.cast<std::string>();')
                self._write(f'                m.{field.name} = ns::BytesView{{'
                            f'reinterpret_cast<const uint8_t*>(bytes_str_{field.name}.data()), '
                            f'bytes_str_{field.name}.size()}};')
                self._write('            })')
            else:
                self._write(f'        .def_readwrite("{field.name}", &ns::{name}::{field.name})')
            if field.optional:
                self._write(f'        .def_readwrite("has_{field.name}", &ns::{name}::has_{field.name})')

        self._write('        ;')
        self._write('')

    # ------------------------------------------------------------------
    # View struct binding (returned by decode to Python)
    # ------------------------------------------------------------------

    def _emit_view_binding(self, msg: MessageDecl):
        name = msg.name
        view_name = f"{name}View"
        self._write(f'    py::class_<ns::{view_name}>(m, "{view_name}", py::module_local())')
        for field in msg.fields:
            if isinstance(field.type, BytesType):
                self._write(f'        .def_property_readonly("{field.name}", [](const ns::{view_name}& v) -> py::bytes {{')
                self._write(f'            return py::bytes(reinterpret_cast<const char*>(v.{field.name}.data), v.{field.name}.size);')
                self._write('        })')
            else:
                self._write(f'        .def_readwrite("{field.name}", &ns::{view_name}::{field.name})')
            if field.optional:
                self._write(f'        .def_readwrite("has_{field.name}", &ns::{view_name}::has_{field.name})')
        self._write('        ;')
        self._write('')

    # ------------------------------------------------------------------
    # Field keyword-argument assignment for owning struct construction
    # ------------------------------------------------------------------

    def _emit_field_kw_assign(self, field: Field, first_branch: bool) -> bool:
        name = field.name
        prefix = "if" if first_branch else "else if"

        if field.optional:
            self._write(f'                {prefix} (key == "has_{name}") {{')
            self._write(f'                    obj.has_{name} = item.second.cast<bool>();')
            self._write('                }')
            # value branch is always else if after the has_ branch
            self._write(f'                else if (key == "{name}") {{')
        else:
            self._write(f'                {prefix} (key == "{name}") {{')

        if isinstance(field.type, ListType):
            self._write('                    if (py::isinstance<py::list>(item.second)) {')
            self._emit_list_from_py(
                field.type,
                target_expr=f'obj.{name}',
                source_expr='item.second',
                nesting=LoopNesting(" " * 20),
            )
            self._write('                    } else {')
            self._write(f'                        obj.{name} = item.second.cast<decltype(obj.{name})>();')
            self._write('                    }')
        elif isinstance(field.type, StringType):
            self._write(f'                    static thread_local std::string str_{name};')
            self._write(f'                    str_{name} = item.second.cast<std::string>();')
            self._write(f'                    obj.{name} = std::string_view(str_{name});')
        elif isinstance(field.type, BytesType):
            self._write(f'                    static thread_local std::string bytes_str_{name};')
            self._write(f'                    bytes_str_{name} = item.second.cast<std::string>();')
            self._write(f'                    obj.{name} = ns::BytesView{{reinterpret_cast<const uint8_t*>(bytes_str_{name}.data()), '
                        f'bytes_str_{name}.size()}};')
        else:
            self._write(f'                    obj.{name} = item.second.cast<decltype(obj.{name})>();')
        self._write('                }')
        return False

    def _emit_list_from_py(self, list_type: ListType, target_expr: str, source_expr: str, nesting: LoopNesting):
        """Emit C++ code to populate a ListView<T> from a Python list.

        Uses heap allocation (new[]) intentionally -- this runs in the pybind11
        test harness only, not in production encode or decode paths.

        The names of the C++ variables end in a key made from the depth of @p nesting, so that the code for a list
        inside another list declares variables of its own: 0 for the outermost list, and for each list inside it the
        key of the list around it, then _i_, then that key again.
        """
        indent = nesting.indent
        key = "0"
        for _ in range(nesting.depth):
            key = f"{key}_i_{key}"
        elem = list_type.element_type
        elem_cpp = self._cpp_type_owning(elem)

        list_name = f"lst_{key}"
        count_name = f"n_{key}"
        buf_name = f"buf_{key}"
        index_name = f"i_{key}"

        self._write(f'{indent}{{')
        self._write(f'{indent}    py::list {list_name} = {source_expr}.cast<py::list>();')
        self._write(f'{indent}    std::size_t {count_name} = {list_name}.size();')
        self._write(f'{indent}    auto* {buf_name} = new {elem_cpp}[{count_name}];')
        self._write(f'{indent}    for (std::size_t {index_name} = 0; {index_name} < {count_name}; ++{index_name}) {{')

        if isinstance(elem, ListType):
            self._emit_list_from_py(
                elem,
                target_expr=f'{buf_name}[{index_name}]',
                source_expr=f'{list_name}[{index_name}]',
                nesting=nesting.inner(" " * 8),
            )
        elif isinstance(elem, BytesType):
            self._write(f'{indent}        {{')
            self._write(f'{indent}            std::string tmp_{index_name} = {list_name}[{index_name}].cast<std::string>();')
            self._write(f'{indent}            auto* bytes_data_{index_name} = new uint8_t[tmp_{index_name}.size()];')
            self._write(f'{indent}            std::memcpy(bytes_data_{index_name}, tmp_{index_name}.data(), tmp_{index_name}.size());')
            self._write(f'{indent}            {buf_name}[{index_name}] = ns::BytesView{{bytes_data_{index_name}, tmp_{index_name}.size()}};')
            self._write(f'{indent}        }}')
        else:
            self._write(f'{indent}        {buf_name}[{index_name}] = {list_name}[{index_name}].cast<{elem_cpp}>();')

        self._write(f'{indent}    }}')
        self._write(f'{indent}    {target_expr}.data = {buf_name};')
        self._write(f'{indent}    {target_expr}.size = {count_name};')
        self._write(f'{indent}}}')

    # ------------------------------------------------------------------
    # encode / decode / encoded_size function bindings
    # ------------------------------------------------------------------

    def _emit_functions_binding(self, msg: MessageDecl):
        name = msg.name

        self._write(f'    m.def("encoded_size_{name}", [](const ns::{name}& msg) {{')
        self._write('        return ns::encoded_size(msg);')
        self._write('    });')

        self._write(f'    m.def("encode_{name}", [](const ns::{name}& msg) {{')
        self._write('        std::size_t sz = ns::encoded_size(msg);')
        self._write('        auto* buf = new std::uint8_t[sz];')
        self._write('        std::size_t written = 0;')
        self._write('        std::size_t needed = 0;')
        self._write('        if (!ns::encode(msg, buf, sz, written, needed)) {')
        self._write('            delete[] buf;')
        self._write('            throw std::runtime_error("encode failed");')
        self._write('        }')
        self._write('        EncodedBuffer view;')
        self._write('        view.data = buf;')
        self._write('        view.size = written;')
        self._write('        return view;')
        self._write('    }, py::return_value_policy::move);')

        # Both the arena storage and the view are stored as static thread_local
        # so they outlive the lambda and remain valid while Python holds the view.
        # Callers must not call decode_{name} again while still using a prior result.
        arena_size = f'ns::max_decode_arena_bytes_{name}()'
        self._write(f'    m.def("decode_{name}", [](py::object obj) -> ns::{name}View& {{')
        self._write('        static thread_local std::vector<std::uint8_t> arena_storage;')
        self._write(f'        static thread_local ns::{name}View view;')
        self._write(f'        arena_storage.assign({arena_size}, std::uint8_t{{0}});')
        self._write(f'        view = ns::{name}View{{}};')
        self._write('        pubsub_itc_fw::BumpAllocator decode_arena(arena_storage.data(), arena_storage.size());')
        self._write('        std::size_t consumed = 0;')
        self._write('        std::size_t arena_bytes_needed = 0;')
        self._write('        if (py::isinstance<EncodedBuffer>(obj)) {')
        self._write('            auto buf = obj.cast<EncodedBuffer>();')
        self._write('            if (!ns::decode(view, buf.data, buf.size, consumed, decode_arena, arena_bytes_needed))')
        self._write('                throw std::runtime_error("decode failed");')
        self._write('            return view;')
        self._write('        }')
        self._write('        if (py::isinstance<py::bytes>(obj)) {')
        self._write('            std::string tmp = obj.cast<std::string>();')
        self._write('            if (!ns::decode(view, reinterpret_cast<const std::uint8_t*>(tmp.data()), tmp.size(), consumed, '
                    'decode_arena, arena_bytes_needed))')
        self._write('                throw std::runtime_error("decode failed");')
        self._write('            return view;')
        self._write('        }')
        self._write('        throw py::type_error("decode expects EncodedBuffer or bytes");')
        self._write('    }, py::return_value_policy::reference);')
        self._write('')

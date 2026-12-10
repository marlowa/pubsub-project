# Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
# SPDX-License-Identifier: Apache-2.0
"""Tests of the C++ code generator, by looking for particular lines in the header it writes for small schemas.

These tests check the shape of the generated code: the names, types and calls it contains. Whether that code then
encodes and decodes correctly is checked by compiling it, in test_bytes_type.py, test_roundtrip_nested_lists.py and
test_generator_pybind11_coverage.py, and by comparing its bytes with those of the other generators, in
test_generator_python.py.
"""

import pytest

from dsl.ast import DslFile, Field, MessageDecl, Type
from dsl.generator_cpp import CppGenerator
from tests.schemas import (LIST_OF_INTEGERS, LIST_OF_LISTS_OF_INTEGERS, LIST_OF_MESSAGES, MESSAGE_CONTAINING_ANOTHER,
                           ONE_INTEGER_FIELD, ONE_OPTIONAL_INTEGER_FIELD, ONE_STRING_FIELD, generate_cpp)


def test_the_code_is_inside_the_namespace_given() -> None:
    """Everything generated is inside the C++ namespace the generator is given."""
    code = generate_cpp("enum Venue : i16 { lse = 1 }", namespace="test_ns")
    assert "namespace test_ns {" in code
    assert "} // namespace test_ns" in code


def test_an_enum_becomes_an_enum_class_with_a_to_string_and_a_validate_function() -> None:
    """A DSL enum becomes a C++ enum class of the underlying type, with its entries and values unchanged, a function
    giving each entry's name, and a function saying whether a value is one the enum lists."""
    code = generate_cpp("""
        enum Venue : i16 {
            lse = 1
            chix = 2
        }
    """)
    assert "enum class Venue : int16_t" in code
    assert "lse = 1" in code
    assert "chix = 2" in code
    assert "constexpr std::string_view to_string(Venue" in code
    assert "constexpr bool validate(Venue" in code


def test_a_message_becomes_a_struct_with_one_member_for_each_field() -> None:
    """A message becomes a struct: an integer field becomes a fixed-width integer, a string field a string_view, and an
    optional field a value together with a flag saying whether it is present."""
    code = generate_cpp("""
        message Trade (id=1)
            i64 price
            string source
            optional i32 qty
        end
    """)
    assert "struct Trade" in code
    assert "int64_t price" in code
    assert "std::string_view source" in code
    assert "bool has_qty" in code
    assert "int32_t qty" in code


def test_an_optional_field_is_written_only_when_its_flag_says_it_is_present() -> None:
    """The encoder looks at the presence flag of an optional field before writing the field."""
    code = generate_cpp(ONE_OPTIONAL_INTEGER_FIELD)
    assert "bool has_qty" in code
    assert "message.has_qty" in code


def test_an_optional_field_at_the_end_of_the_buffer_reads_as_absent() -> None:
    """A message encoded before an optional field was added ends where that field would begin. The decoder reads the
    field as absent when the buffer ends there, rather than failing, so that the field can be added to a schema
    without breaking older senders."""
    code = generate_cpp("""
        message Trade (id=1)
            i64 price
            optional i32 qty
        end
    """)
    assert "if (bytes_remaining == 0) { out.has_qty = false; goto skip_field_qty; }" in code
    assert "if (bytes_remaining == 0) goto skip_field_qty;" in code


def test_a_list_of_integers_becomes_a_list_view_of_the_integer_type() -> None:
    """A list of 64-bit integers is held as a ListView of int64_t, a view of the elements in the decoded buffer."""
    code = generate_cpp("""
        message Foo (id=1)
            list<i64> values
        end
    """)
    assert "ListView<int64_t> values" in code


def test_a_fixed_length_array_becomes_a_std_array() -> None:
    """An array of four i8 values becomes a std::array of four int8_t."""
    code = generate_cpp("""
        message Foo (id=1)
            i8[4] hash
        end
    """)
    assert "std::array<int8_t, 4>" in code


def test_a_message_containing_another_declares_both_and_encodes_and_decodes_the_inner_one() -> None:
    """When message B contains message A, both structs are declared before either is defined, B holds an A, and
    encoding or decoding B calls the encoder or decoder of A for the contained message."""
    code = generate_cpp(MESSAGE_CONTAINING_ANOTHER)
    assert "struct A;" in code
    assert "struct B;" in code
    assert "A child" in code
    assert "encode(message.child" in code
    assert "decode_A(out.child" in code


def test_each_message_has_functions_to_size_encode_and_decode_it() -> None:
    """Each message gets a function giving its encoded size, an encode function and a decode function."""
    code = generate_cpp(ONE_INTEGER_FIELD)
    assert "std::size_t encoded_size(const Foo& message);" in code
    assert "bool encode(const Foo& message" in code
    assert "bool decode_Foo(FooView& out" in code


def test_a_string_is_written_as_its_length_followed_by_its_bytes() -> None:
    """A string field is encoded as a length, then the string's bytes copied after it."""
    code = generate_cpp(ONE_STRING_FIELD)
    assert "len_name" in code
    assert "std::memcpy(write_cursor, message.name.data()" in code


def test_a_list_is_written_as_its_element_count_followed_by_its_elements() -> None:
    """A list field is encoded as a count of its elements, then the elements."""
    code = generate_cpp(LIST_OF_INTEGERS)
    assert "element_count_xs" in code
    assert "message.xs" in code


def test_a_list_of_messages_is_a_list_of_views_decoded_one_message_at_a_time() -> None:
    """In the decoded view, a list of Child messages is a ListView of ChildView, and each element is decoded by the
    decoder of Child."""
    code = generate_cpp(LIST_OF_MESSAGES)
    assert "ListView<ChildView> kids{};" in code
    assert "if (!decode_Child(element_kids, read_cursor, bytes_remaining, decode_arena, arena_bytes_needed)) return false;" in code


def test_a_list_of_messages_stops_once_an_entry_is_read_from_no_bytes() -> None:
    """An entry of only optional fields reads from no bytes once the input has ended, and so does every entry after
    it. The decoder, once its arena is exhausted, and the skipping code stop there, rather than loop over a count of up
    to 4,294,967,295 that the input cannot hold."""
    code = generate_cpp(LIST_OF_MESSAGES)
    assert "const std::size_t bytes_before_element_kids = bytes_remaining;" in code
    assert "if (arena_exhausted && bytes_before_element_kids == 0) break;" in code
    assert "if (!skip_Child(read_cursor, bytes_remaining)) return false;" in code
    assert "if (bytes_before_element_i == 0) break;" in code


def test_a_list_of_lists_is_a_list_view_of_list_views() -> None:
    """A list of lists of integers is a ListView whose elements are ListViews, and the space for the inner lists is
    taken from the decode arena."""
    code = generate_cpp(LIST_OF_LISTS_OF_INTEGERS)
    assert "ListView<ListView<int32_t>> matrix{};" in code
    assert "out.matrix.data = decode_arena.allocate<ListView<int32_t>>(out.matrix.size);" in code


def test_an_optional_list_of_messages_has_a_presence_flag_and_is_decoded_only_when_present() -> None:
    """An optional list of messages has a presence flag, and the decoder skips the list when the flag says it is
    absent."""
    code = generate_cpp("""
        message Child (id=1)
            i32 x
        end
        message Parent (id=2)
            optional list<Child> maybe_kids
        end
    """)
    assert "bool has_maybe_kids = false;" in code
    assert "ListView<ChildView> maybe_kids{};" in code
    assert "if (!out.has_maybe_kids) goto skip_field_maybe_kids;" in code


def test_an_optional_message_is_counted_in_the_size_only_when_present() -> None:
    """An optional field holding a message adds to the encoded size only when it is present, and is decoded only when
    its flag says it is present."""
    code = generate_cpp("""
        message A (id=1)
            i32 x
        end
        message B (id=2)
            optional A child
        end
    """)
    assert "if (message.has_child) total_bytes += encoded_size(message.child);" in code
    assert "if (!out.has_child) goto skip_field_child;" in code


def test_lists_of_messages_that_hold_lists_of_messages_call_each_level_s_decoder() -> None:
    """Tree holds a list of Branch, and Branch holds a list of Leaf. Each level's list is decoded by calling the
    decoder of the message one level down."""
    code = generate_cpp("""
        message Leaf (id=1)
            i32 x
        end
        message Branch (id=2)
            list<Leaf> leaves
        end
        message Tree (id=3)
            list<Branch> branches
        end
    """)
    assert "ListView<BranchView> branches{};" in code
    assert "if (!decode_Branch(element_branches, read_cursor, bytes_remaining, decode_arena, arena_bytes_needed)) return false;" in code
    assert "if (!decode_Leaf(element_leaves, read_cursor, bytes_remaining, decode_arena, arena_bytes_needed)) return false;" in code


def test_a_field_of_a_type_the_generator_does_not_know_is_refused() -> None:
    """The generator refuses a field whose type is not one of the DSL's types, rather than writing code for it.

    The validator never lets such a field through, so the syntax tree is built by hand here to reach the generator.
    """
    message = MessageDecl(name="X", metadata={"id": 1}, fields=[Field(name="f", type=Type())])
    with pytest.raises(RuntimeError):
        CppGenerator(namespace="ns").emit(DslFile([message]))

# Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
# SPDX-License-Identifier: Apache-2.0
"""Tests of the pybind11 generator, which writes the bindings that let Python call the generated C++ code.

Each kind of field (string, fixed-length array, optional, list of strings, list of enums) is checked twice: once by
looking for the field in the bindings the generator writes, and once by compiling the generated C++ and the bindings
into an extension module and checking that the field survives being encoded and decoded.
"""

import pytest

from dsl.generator_pybind11 import Pybind11Generator
from tests.schemas import LIST_OF_STRINGS, ONE_STRING_FIELD, parse_and_validate
from tests.utils import compile_and_load, round_trip

# A message whose only field is an optional 32-bit integer called price.
OPTIONAL_PRICE = """
    message Foo (id=1)
        optional i32 price
    end
"""


def generate_bindings(text: str) -> str:
    """The pybind11 bindings the generator writes for @p text, after parsing and validating it."""
    return Pybind11Generator(namespace="ns", module_name="test_mod").emit(parse_and_validate(text))


@pytest.mark.parametrize("schema, field_name", [
    (ONE_STRING_FIELD, "name"),
    ("message Foo (id=1)\n    i8[16] hash\nend", "hash"),
    (OPTIONAL_PRICE, "has_price"),
    (LIST_OF_STRINGS, "tags"),
], ids=["string", "array", "optional", "list of strings"])
def test_the_bindings_name_each_kind_of_field(schema: str, field_name: str) -> None:
    """The bindings mention the field, or for an optional field its presence flag, so that Python can reach it."""
    assert field_name in generate_bindings(schema)


def test_a_string_field_survives_encoding_and_decoding() -> None:
    """A string field comes back unchanged."""
    module = compile_and_load(ONE_STRING_FIELD)
    assert round_trip(module, "Foo", name="hello").name == "hello"


def test_three_string_fields_survive_encoding_and_decoding() -> None:
    """A message of three string fields comes back with all three unchanged, so the decoder finds where each ends."""
    module = compile_and_load("""
        message Order (id=1)
            string sender_comp_id
            string target_comp_id
            string cl_ord_id
        end
    """)
    decoded = round_trip(module, "Order", sender_comp_id="GATEWAY1", target_comp_id="EXCHANGE", cl_ord_id="ORD-001")
    assert decoded.sender_comp_id == "GATEWAY1"
    assert decoded.target_comp_id == "EXCHANGE"
    assert decoded.cl_ord_id == "ORD-001"


def test_a_fixed_length_array_survives_encoding_and_decoding() -> None:
    """An array of four i8 values comes back with the same four values."""
    module = compile_and_load("""
        message Foo (id=1)
            i8[4] data
        end
    """)
    assert list(round_trip(module, "Foo", data=[1, 2, 3, 4]).data) == [1, 2, 3, 4]


def test_an_optional_field_that_is_present_survives_encoding_and_decoding() -> None:
    """An optional field marked present comes back marked present, with its value."""
    module = compile_and_load(OPTIONAL_PRICE)
    decoded = round_trip(module, "Foo", has_price=True, price=12345)
    assert decoded.has_price is True
    assert decoded.price == 12345


def test_an_optional_field_that_is_absent_comes_back_absent() -> None:
    """An optional field marked absent comes back marked absent."""
    module = compile_and_load(OPTIONAL_PRICE)
    assert round_trip(module, "Foo", has_price=False, price=0).has_price is False


def test_an_optional_string_that_is_present_survives_encoding_and_decoding() -> None:
    """An optional string marked present comes back marked present, with its text."""
    module = compile_and_load("""
        message Foo (id=1)
            optional string comment
        end
    """)
    decoded = round_trip(module, "Foo", has_comment=True, comment="test")
    assert decoded.has_comment is True
    assert decoded.comment == "test"


def test_a_list_of_strings_survives_encoding_and_decoding() -> None:
    """A list of three strings comes back with the same three, in order."""
    module = compile_and_load(LIST_OF_STRINGS)
    assert list(round_trip(module, "Foo", tags=["alpha", "beta", "gamma"]).tags) == ["alpha", "beta", "gamma"]


def test_an_empty_list_of_strings_comes_back_empty() -> None:
    """A list of strings with no elements comes back with no elements."""
    module = compile_and_load(LIST_OF_STRINGS)
    assert round_trip(module, "Foo", tags=[]).tags.size == 0


def test_a_list_of_enums_is_bound_as_its_integers_and_keeps_a_value_the_enum_does_not_list() -> None:
    """A list of enums is bound to Python as a list of the enum's underlying integers. It compiles, and comes back
    unchanged, including a value, 9, that the enum does not list."""
    module = compile_and_load("""
        enum Colour : i16 {
            Red = 1
            Blue = -2
        }
        message Foo (id=1)
            list<Colour> colours
        end
    """)
    assert list(round_trip(module, "Foo", colours=[1, -2, 9]).colours) == [1, -2, 9]

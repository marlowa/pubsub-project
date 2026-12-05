# Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
# SPDX-License-Identifier: Apache-2.0
"""Tests that lists, and lists of lists, survive being encoded and decoded by the generated C++ code.

Each test compiles the generated C++ for a schema into an extension module, builds a message in Python, encodes it,
decodes it, and checks that every element comes back in its place. Lists nest to three levels, and a list may hold
lists of messages.
"""

from tests.schemas import LIST_OF_INTEGERS, LIST_OF_LISTS_OF_INTEGERS
from tests.utils import compile_and_load, round_trip


def test_a_list_of_integers_survives_encoding_and_decoding() -> None:
    """A list of three integers comes back with the same three, in order."""
    module = compile_and_load(LIST_OF_INTEGERS)
    assert list(round_trip(module, "Foo", xs=[1, 2, 3]).xs) == [1, 2, 3]


def test_a_list_of_lists_of_different_lengths_survives_encoding_and_decoding() -> None:
    """A list of two lists, of three integers and of two, comes back with each inner list unchanged."""
    module = compile_and_load(LIST_OF_LISTS_OF_INTEGERS)
    decoded = round_trip(module, "Foo", matrix=[[1, 2, 3], [10, 20]])
    assert list(decoded.matrix[0]) == [1, 2, 3]
    assert list(decoded.matrix[1]) == [10, 20]


def test_a_list_nested_three_deep_survives_encoding_and_decoding() -> None:
    """A list of lists of lists of integers comes back with the innermost list unchanged."""
    module = compile_and_load("""
        message Foo (id=1)
            list<list<list<i32>>> cube
        end
    """)
    assert list(round_trip(module, "Foo", cube=[[[7, 8]]]).cube[0][0]) == [7, 8]


def test_a_list_of_lists_of_messages_survives_encoding_and_decoding() -> None:
    """A list of two lists of Child messages comes back with each Child in its place."""
    module = compile_and_load("""
        message Child (id=1)
            i32 x
        end
        message Parent (id=2)
            list<list<Child>> groups
        end
    """)
    decoded = round_trip(module, "Parent", groups=[[module.Child(x=5), module.Child(x=7)], [module.Child(x=42)]])
    assert [child.x for child in decoded.groups[0]] == [5, 7]
    assert [child.x for child in decoded.groups[1]] == [42]


def test_an_empty_list_of_lists_comes_back_empty() -> None:
    """A list of lists with no elements comes back with no elements."""
    module = compile_and_load(LIST_OF_LISTS_OF_INTEGERS)
    assert round_trip(module, "Foo", matrix=[]).matrix.size == 0

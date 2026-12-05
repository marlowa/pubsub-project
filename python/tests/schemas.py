# Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
# SPDX-License-Identifier: Apache-2.0
"""The schemas and helper functions shared by the tests of the DSL's parser, validator and code generators.

Many tests check what one part of the DSL does with a small schema, such as a message with a single i32 field, or a
message that contains another message. The tests of the parser, the validator and each code generator need the same
few schemas, so each is written once here, under a name that says what it declares.
"""

import pytest

from dsl.ast import DslFile
from dsl.generator_cpp import CppGenerator
from dsl.parser import Parser
from dsl.validator import ValidationError, Validator

# A message whose only field is a 32-bit integer.
ONE_INTEGER_FIELD = """
    message Foo (id=1)
        i32 x
    end
"""

# A message whose only field is a string.
ONE_STRING_FIELD = """
    message Foo (id=1)
        string name
    end
"""

# A message whose only field is a run of bytes.
ONE_BYTES_FIELD = """
    message Foo (id=1)
        bytes payload
    end
"""

# A message whose only field is an optional 32-bit integer.
ONE_OPTIONAL_INTEGER_FIELD = """
    message Foo (id=1)
        optional i32 qty
    end
"""

# A message whose only field is a list of 32-bit integers.
LIST_OF_INTEGERS = """
    message Foo (id=1)
        list<i32> xs
    end
"""

# A message whose only field is a list of lists of 32-bit integers.
LIST_OF_LISTS_OF_INTEGERS = """
    message Foo (id=1)
        list<list<i32>> matrix
    end
"""

# A message whose only field is a list of strings.
LIST_OF_STRINGS = """
    message Foo (id=1)
        list<string> tags
    end
"""

# A message whose only field is a list of runs of bytes.
LIST_OF_BYTES = """
    message Foo (id=1)
        list<bytes> chunks
    end
"""

# Message B contains a message A as its field "child".
MESSAGE_CONTAINING_ANOTHER = """
    message A (id=1)
        i32 x
    end
    message B (id=2)
        A child
    end
"""

# Message Parent holds a list of messages of type Child.
LIST_OF_MESSAGES = """
    message Child (id=1)
        i32 x
    end
    message Parent (id=2)
        list<Child> kids
    end
"""

# An enum with a 16-bit underlying type, and a message whose only field is of that enum.
ENUM_FIELD = """
    enum Venue : i16 {
        lse = 1
        chix = 2
    }
    message Trade (id=1)
        Venue venue
    end
"""

# Two messages, each of which contains the other, so that neither could ever be written out in full.
TWO_MESSAGES_CONTAINING_EACH_OTHER = """
    message A (id=1)
        B b
    end
    message B (id=2)
        A a
    end
"""

# Three messages in a ring: A contains B, B contains C, and C contains A.
THREE_MESSAGES_IN_A_RING = """
    message A (id=1)
        B b
    end
    message B (id=2)
        C c
    end
    message C (id=3)
        A a
    end
"""

# An enum whose underlying type is char, with the two values FIX uses for the side of an order.
CHAR_SIDE_ENUM = """
    enum Side : char {
        Buy  = '1'
        Sell = '2'
    }
"""

# A message whose id is given as an entry of an enum, MsgId.Foo, rather than as a number.
MESSAGE_ID_FROM_AN_ENUM_ENTRY = """
    enum MsgId : i16 {
        Foo = 10
    }
    message Foo (id=MsgId.Foo)
        i32 value
    end
"""


def parse(text: str) -> DslFile:
    """The syntax tree the parser makes of @p text, without validating it."""
    return Parser(text).parse()


def parse_and_validate(text: str) -> DslFile:
    """The syntax tree of @p text, after the validator has checked it and resolved any enum entries used as values."""
    tree = Parser(text).parse()
    Validator(tree).validate()
    return tree


def assert_refused(text: str, *expected_fragments: str) -> None:
    """Check that the validator refuses @p text, with an error message containing every one of @p expected_fragments."""
    with pytest.raises(ValidationError) as raised:
        parse_and_validate(text)
    message = str(raised.value)
    for fragment in expected_fragments:
        assert fragment in message, f"expected '{fragment}' in the error message, but it was: {message}"


def generate_cpp(text: str, namespace: str = "ns") -> str:
    """The C++ header the C++ generator writes for @p text, after parsing and validating it."""
    return CppGenerator(namespace=namespace).emit(parse_and_validate(text))

# Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
# SPDX-License-Identifier: Apache-2.0
"""Tests of the bytes type, a run of bytes of any length, through each stage of the DSL.

The lexer must see bytes as a keyword, the parser must make a BytesType of it, the validator must accept it alone,
optional and in a list, and the C++ generator must write code that holds it as a view of the decoded buffer. The
last tests compile the generated code and check that a bytes field survives being encoded and decoded.
"""

import pytest

from dsl.ast import BytesType, MessageDecl
from dsl.generator_cpp import CppGenerator
from dsl.lexer import Lexer
from tests.schemas import LIST_OF_BYTES, ONE_BYTES_FIELD, generate_cpp, parse, parse_and_validate
from tests.utils import compile_and_load, round_trip

# A message whose only field is an optional run of bytes.
ONE_OPTIONAL_BYTES_FIELD = """
    message Foo (id=1)
        optional bytes payload
    end
"""


def test_the_lexer_reads_bytes_as_a_keyword_and_not_a_name() -> None:
    """The word bytes is one of the DSL's keywords, so the lexer does not read it as the name of something."""
    token = Lexer("bytes").next_token()
    assert token.kind == "KEYWORD"
    assert token.value == "bytes"


def test_the_parser_makes_a_bytes_type_for_a_bytes_field() -> None:
    """A field declared as bytes is given the type BytesType, and keeps its name."""
    message = parse(ONE_BYTES_FIELD).declarations[0]
    assert isinstance(message, MessageDecl)
    assert isinstance(message.fields[0].type, BytesType)
    assert message.fields[0].name == "payload"


@pytest.mark.parametrize("schema", [ONE_BYTES_FIELD, ONE_OPTIONAL_BYTES_FIELD, LIST_OF_BYTES])
def test_the_validator_accepts_bytes_alone_optional_and_in_a_list(schema: str) -> None:
    """A bytes field is valid on its own, as an optional field, and as the element type of a list."""
    assert len(parse_and_validate(schema).declarations) == 1


def test_the_generated_code_defines_a_bytes_view_of_a_pointer_and_a_size() -> None:
    """The generated code defines BytesView, a view of bytes in a buffer, made of a pointer to the first byte and a
    count of bytes, and a bytes field is held as one."""
    code = generate_cpp(ONE_BYTES_FIELD)
    assert "struct BytesView" in code
    assert "const uint8_t* data" in code
    assert "std::size_t size" in code
    assert "BytesView payload" in code


def test_a_bytes_field_is_encoded_from_its_size_and_data() -> None:
    """The encoder writes a bytes field using its size and its data."""
    code = generate_cpp(ONE_BYTES_FIELD)
    assert "message.payload.size" in code
    assert "message.payload.data" in code


def test_a_bytes_field_is_decoded_into_a_bytes_view_and_skipped_by_its_length() -> None:
    """The decoder makes a BytesView pointing into the buffer, and skips a bytes field by reading its length."""
    code = generate_cpp(ONE_BYTES_FIELD)
    assert "BytesView{" in code
    assert "out.payload" in code
    assert "bytes_len" in code


def test_bytes_view_is_defined_inside_the_shared_helpers_guard() -> None:
    """BytesView is one of the helpers every generated header needs, so it is defined inside the #ifndef guard that
    stops the helpers being defined twice when two generated headers are included."""
    code = generate_cpp(ONE_BYTES_FIELD)
    assert code.index("struct BytesView") > code.index("NS_DSL_SHARED_HELPERS_DEFINED")


def test_the_shared_helpers_guard_is_named_after_the_namespace() -> None:
    """The helpers are defined inside the namespace, so headers generated into two namespaces must not share a guard:
    the second header included would otherwise have no helpers of its own."""
    tree = parse_and_validate(ONE_BYTES_FIELD)
    first = CppGenerator(namespace="first_space").emit(tree)
    second = CppGenerator(namespace="second_space").emit(tree)
    assert "#ifndef FIRST_SPACE_DSL_SHARED_HELPERS_DEFINED" in first
    assert "#ifndef SECOND_SPACE_DSL_SHARED_HELPERS_DEFINED" in second
    assert "FIRST_SPACE" not in second


@pytest.mark.parametrize("payload", [b"\x01\x02\x03\x04\x05", b"", bytes(range(256))],
                         ids=["a few bytes", "no bytes", "every byte value"])
def test_a_bytes_field_survives_encoding_and_decoding(payload: bytes) -> None:
    """Encoded by the generated C++ and decoded again, a bytes field comes back unchanged: a few bytes, none at all, or
    every value from 0 to 255."""
    module = compile_and_load(ONE_BYTES_FIELD)
    assert round_trip(module, "Foo", payload=payload).payload == payload


def test_a_bytes_field_beside_an_integer_survives_encoding_and_decoding() -> None:
    """A message with an integer and then a bytes field comes back with both unchanged."""
    module = compile_and_load("""
        message AuthenticationProof (id=1)
            i64 request_id
            bytes client_proof
        end
    """)
    decoded = round_trip(module, "AuthenticationProof", request_id=42, client_proof=b"\xde\xad\xbe\xef")
    assert decoded.request_id == 42
    assert decoded.client_proof == b"\xde\xad\xbe\xef"


def test_two_bytes_fields_and_an_integer_survive_encoding_and_decoding() -> None:
    """A message with two bytes fields followed by an integer comes back with all three unchanged, so the decoder
    finds where the first bytes field ends."""
    module = compile_and_load("""
        message ScramChallenge (id=1)
            bytes server_nonce
            bytes salt
            i32 iterations
        end
    """)
    decoded = round_trip(module, "ScramChallenge", server_nonce=b"nonce_server_suffix", salt=b"\x12\x34\x56\x78", iterations=4096)
    assert decoded.server_nonce == b"nonce_server_suffix"
    assert decoded.salt == b"\x12\x34\x56\x78"
    assert decoded.iterations == 4096


def test_a_list_of_bytes_survives_encoding_and_decoding() -> None:
    """A list of three runs of bytes comes back with the same three, in order, one of them containing a zero byte."""
    module = compile_and_load(LIST_OF_BYTES)
    decoded = round_trip(module, "Foo", chunks=[b"hello", b"world", b"\x00\x01\x02"])
    assert decoded.chunks.size == 3
    assert decoded.chunks[0] == b"hello"
    assert decoded.chunks[1] == b"world"
    assert decoded.chunks[2] == b"\x00\x01\x02"


def test_an_empty_list_of_bytes_survives_encoding_and_decoding() -> None:
    """A list of bytes with no elements comes back with no elements."""
    module = compile_and_load(LIST_OF_BYTES)
    assert round_trip(module, "Foo", chunks=[]).chunks.size == 0


@pytest.mark.parametrize("payload, expected_size", [(b"hello", 9), (b"", 4)], ids=["five bytes", "no bytes"])
def test_the_encoded_size_of_a_bytes_field_is_a_four_byte_length_and_the_bytes(payload: bytes, expected_size: int) -> None:
    """A bytes field takes four bytes for its length, followed by the bytes themselves."""
    module = compile_and_load(ONE_BYTES_FIELD)
    assert module.encoded_size_Foo(module.Foo(payload=payload)) == expected_size

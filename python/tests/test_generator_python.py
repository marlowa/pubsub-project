# Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
# SPDX-License-Identifier: Apache-2.0
"""Tests of the plain-Python generator (dsl/generator_python.py) and the PDU framing (libraries/tell_the_test/python/pdu_framing.py).

The first group checks the Python and Java generators against the C++ one byte for byte, through the programs in
tests/cross_language.py; it needs cmake and cpptrace, as the pybind11 tests do, and Java 17 for the Java part. The
rest check the Python code on its own.
"""

import ast as python_ast
import glob
import os
import importlib.util
import subprocess
import sys
import uuid
from pathlib import Path

import pytest

import pdu_framing
from dsl.errors import DslError
from dsl.generator_python import PythonGenerator
from dsl.loader import load
from dsl.validator import Validator
from tests import cross_language
from tests.schemas import generate_cpp, parse_and_validate

_PROJECT_ROOT = Path(__file__).resolve().parent.parent.parent

needs_cpp = pytest.mark.skipif(not cross_language.environment_ready(),
                               reason="the C++ reference program needs cmake and cpptrace (set THIRDPARTY_DIR and CPPTRACE_VERSION)")
needs_java = pytest.mark.skipif(not cross_language.java_available(), reason="the Java check needs javac and java on the path")


@pytest.fixture(scope="module", name="every_type")
def every_type_fixture():
    """The syntax tree of tests/resources/every_type.dsl, the Python module generated from it, and its messages by name."""
    tree = cross_language.load_every_type()
    module = cross_language.load_python_module(tree)
    messages, _ = cross_language.declarations_by_name(tree)
    return tree, module, messages


@pytest.fixture(scope="module", name="cpp_bytes")
def cpp_bytes_fixture(every_type):
    """Each case's bytes, and each header case's whole PDU, as the C++ code writes them."""
    tree, _, _ = every_type
    return cross_language.run_cpp(tree, cross_language.CASES, cross_language.HEADER_CASES)


def _message(every_type, message_name, values):
    """The generated Python message @p message_name, holding @p values."""
    _, module, messages = every_type
    return cross_language.build_python_message(module, messages, message_name, values)


# ----------------------------------------------------------------------------------------------------------------
# Against the C++ code
# ----------------------------------------------------------------------------------------------------------------

@needs_cpp
@pytest.mark.parametrize("case_name,message_name,values", cross_language.CASES, ids=[c[0] for c in cross_language.CASES])
def test_python_writes_the_same_bytes_as_cpp(every_type, cpp_bytes, case_name, message_name, values):
    """For each case, the generated Python encoder writes exactly the bytes the generated C++ encoder writes."""
    assert _message(every_type, message_name, values).encode() == cpp_bytes[case_name]


@needs_cpp
@pytest.mark.parametrize("case_name,message_name,values", cross_language.CASES, ids=[c[0] for c in cross_language.CASES])
def test_python_decodes_the_cpp_bytes_to_the_same_values(every_type, cpp_bytes, case_name, message_name, values):
    """For each case, the generated Python decoder reads all of the bytes the C++ encoder wrote, and finds the values
    the case began with."""
    _, module, _ = every_type
    decoded, end = getattr(module, message_name).decode(cpp_bytes[case_name])
    assert end == len(cpp_bytes[case_name])
    assert decoded == _message(every_type, message_name, values)


@needs_cpp
@pytest.mark.parametrize("case", cross_language.HEADER_CASES, ids=[c[0] for c in cross_language.HEADER_CASES])
def test_python_frames_a_pdu_as_the_framework_does(cpp_bytes, case):
    """A PDU, a message with the framework's header in front, is framed by pdu_framing exactly as the C++ framework
    frames it, and pdu_framing reads the C++ framing back to the same header and body."""
    case_name, pdu_id, version, seq_no, payload = case
    assert pdu_framing.encode_pdu(pdu_id, version, payload, seq_no) == cpp_bytes[case_name]
    pdus = pdu_framing.PduReader().feed(cpp_bytes[case_name])
    assert len(pdus) == 1
    header, body = pdus[0]
    assert (header.pdu_id, header.version, header.seq_no, header.byte_count, body) == (pdu_id, version, seq_no, len(payload), payload)


# Every case is checked in Java, including the one holding enum values the enums do not list: Java keeps such a
# value, as the C++ and Python code do, and writes it back unchanged.
_JAVA_CASES = cross_language.CASES


@pytest.fixture(scope="module", name="java_results")
def java_results_fixture(every_type, cpp_bytes):
    """What the generated Java code does with each case: the bytes it encodes, the hexadecimal of the C++ bytes after
    Java decodes and encodes them again, and the field firstInvalidField names, or "-" for none."""
    tree, _, _ = every_type
    reencode_input = {case_name: (message_name, cpp_bytes[case_name]) for case_name, message_name, _ in _JAVA_CASES}
    return cross_language.run_java(tree, _JAVA_CASES, reencode_input)


@needs_cpp
@needs_java
@pytest.mark.parametrize("case_name", [case[0] for case in _JAVA_CASES])
def test_java_writes_the_same_bytes_as_cpp(java_results, cpp_bytes, case_name):
    """For each case, the generated Java encoder writes exactly the bytes the generated C++ encoder writes."""
    encoded, _, _ = java_results
    assert encoded[case_name] == cpp_bytes[case_name]


@needs_cpp
@needs_java
@pytest.mark.parametrize("case_name", [case[0] for case in _JAVA_CASES])
def test_java_decodes_and_encodes_the_cpp_bytes_unchanged(java_results, cpp_bytes, case_name):
    """For each case, the generated Java code decodes the C++ bytes and encodes them again without changing a byte."""
    _, again, _ = java_results
    assert again[case_name] == cpp_bytes[case_name].hex()


@needs_cpp
@needs_java
@pytest.mark.parametrize("case_name,message_name", [case[:2] for case in _JAVA_CASES], ids=[case[0] for case in _JAVA_CASES])
def test_java_first_invalid_field_names_the_field_the_python_code_names(java_results, every_type, cpp_bytes, case_name, message_name):
    """For each case, Java's firstInvalidField names the same field as the Python code's first_invalid_field; in the
    case holding enum values the enums do not list, that is the first enum field, small."""
    _, _, invalid = java_results
    _, module, _ = every_type
    decoded, _ = getattr(module, message_name).decode(cpp_bytes[case_name])
    python_names = decoded.first_invalid_field()
    assert invalid[case_name] == (python_names if python_names is not None else "-")
    if "unlisted" in case_name:
        assert invalid[case_name] == "small", "the first enum field holds a value its enum does not list"


# ----------------------------------------------------------------------------------------------------------------
# The Python code on its own
# ----------------------------------------------------------------------------------------------------------------

def _generate(dsl_text: str):
    """The Python module the Python generator writes for @p dsl_text, imported."""
    return _import(PythonGenerator(source_name="test.dsl").emit(parse_and_validate(dsl_text)))


def _import(source: str):
    """Write @p source to a file under the build directory, import it as a module of a new name, and remove the file."""
    directory = _PROJECT_ROOT / "build" / "python_generator_tests"
    directory.mkdir(parents=True, exist_ok=True)
    name = f"generated_{uuid.uuid4().hex}"
    path = directory / f"{name}.py"
    path.write_text(source)
    spec = importlib.util.spec_from_file_location(name, path)
    module = importlib.util.module_from_spec(spec)
    sys.modules[name] = module
    spec.loader.exec_module(module)
    path.unlink()
    return module


def _project_dsl_files():
    """Every .dsl file in the project's libraries and applications, and those the build generates, but not those under
    a tests directory."""
    patterns = ["libraries/**/*.dsl", "applications/**/*.dsl", "build/generated_dsl/**/*.dsl"]
    found = set()
    for pattern in patterns:
        found.update(glob.glob(str(_PROJECT_ROOT / pattern), recursive=True))
    return sorted(f for f in found if "/tests/" not in f)


@pytest.mark.parametrize("path", _project_dsl_files(), ids=lambda p: Path(p).name)
def test_every_project_dsl_file_generates_imports_and_round_trips(path):
    """For every schema in the project, the generated Python is valid Python 3.12, imports, and each of its messages,
    left at its default values, comes back unchanged from being encoded and decoded.

    A schema is validated first as an ordinary schema and then with the message ids taken from a PduId enum. A schema
    that is valid neither way on its own, because it relies on something the build supplies, is skipped.
    """
    tree = None
    for pdu_id_enum in (False, True):
        try:
            tree = load(Path(path), include_dirs=[str(_PROJECT_ROOT / "build" / "generated_dsl")])
            Validator(tree).validate(pdu_id_enum=pdu_id_enum)
            break
        except DslError:
            tree = None
    if tree is None:
        pytest.skip(f"{Path(path).name} does not load or validate on its own here")
    source = PythonGenerator(source_name=Path(path).name).emit(tree)
    python_ast.parse(source, feature_version=(3, 12))
    module = _import(source)
    for message_class in module.MESSAGES_BY_ID.values():
        default = message_class()
        decoded, end = message_class.decode(default.encode())
        assert decoded == default and end == len(default.encode())


def test_generated_code_and_framing_parse_as_python_3_12(every_type):
    """The generated Python, and pdu_framing.py, use nothing newer than Python 3.12, the oldest Python the project
    supports."""
    tree, _, _ = every_type
    python_ast.parse(PythonGenerator().emit(tree), feature_version=(3, 12))
    python_ast.parse(Path(pdu_framing.__file__).read_text(encoding="utf-8"), feature_version=(3, 12))


def test_messages_by_id_maps_each_message_id_to_its_class(every_type):
    """MESSAGES_BY_ID finds the class of each message from its id, and each class holds its own id as MESSAGE_ID."""
    _, module, _ = every_type
    assert module.MESSAGES_BY_ID[1] is module.Integers
    assert module.MESSAGES_BY_ID[8] is module.Optionals
    assert module.Integers.MESSAGE_ID == 1


def test_a_buffer_cut_short_anywhere_raises_decode_error_naming_the_field(every_type):
    """Decoding a message whose bytes stop short, at any point, raises DecodeError naming the field being read when the
    bytes ran out."""
    case = next(c for c in cross_language.CASES if c[0] == "lists_full")
    message = _message(every_type, case[1], case[2])
    encoded = message.encode()
    _, module, _ = every_type
    for cut in range(len(encoded)):
        with pytest.raises(module.DecodeError, match=r"^(Lists|Inner)\."):
            module.Lists.decode(encoded[:cut])


def test_an_optional_field_missing_at_the_end_of_the_buffer_decodes_as_absent(every_type):
    """A message whose bytes end before its optional fields decodes with those fields absent, as the C++ decoder does,
    so that an optional field can be added to a schema without breaking older senders."""
    _, module, _ = every_type
    only_required = (7).to_bytes(4, "little", signed=True)
    decoded, end = module.Optionals.decode(only_required)
    assert end == 4
    assert decoded == module.Optionals(required=7)
    assert decoded.tiny is None and decoded.numbers is None


def test_a_value_out_of_its_range_raises_encode_error_naming_the_field(every_type):
    """Encoding a value too large for its field, such as 128 in an i8, raises EncodeError naming the field."""
    _, module, _ = every_type
    with pytest.raises(module.EncodeError, match="Integers.tiny"):
        module.Integers(tiny=128).encode()
    with pytest.raises(module.EncodeError, match="Integers.wide"):
        module.Integers(wide=2 ** 63).encode()


def test_a_fixed_array_of_the_wrong_length_raises_encode_error(every_type):
    """Encoding a fixed-length array given the wrong number of elements raises EncodeError naming the field."""
    _, module, _ = every_type
    with pytest.raises(module.EncodeError, match="Arrays.numbers"):
        module.Arrays(numbers=[1, 2]).encode()


def test_a_char_must_be_one_character_below_256(every_type):
    """A char field must hold exactly one character whose code is below 256; an empty string, two characters, or a
    character beyond that range raises EncodeError."""
    _, module, _ = every_type
    for bad in ("", "ab", "✓"):
        with pytest.raises(module.EncodeError, match="Integers.letter"):
            module.Integers(letter=bad).encode()


def test_an_unlisted_enum_value_is_kept_and_first_invalid_field_names_it(every_type):
    """An enum value the enum does not list is kept as a plain integer, encoded again unchanged, and named by
    first_invalid_field; a message with only listed values has no invalid field."""
    _, module, _ = every_type
    encoded = module.Enums(small=5).encode()
    decoded, _ = module.Enums.decode(encoded)
    assert decoded.small == 5 and not isinstance(decoded.small, module.Small)
    assert decoded.first_invalid_field() == "small"
    assert decoded.encode() == encoded
    assert module.Enums().first_invalid_field() is None


def test_first_invalid_field_names_an_empty_required_string_but_not_an_empty_optional_one(every_type):
    """first_invalid_field names a required string that is empty, but not an optional string that is empty."""
    _, module, _ = every_type
    assert module.Text(name="").first_invalid_field() == "name"
    assert module.Text(name="x").first_invalid_field() is None
    assert module.Optionals(name="").first_invalid_field() is None


def test_first_invalid_field_looks_inside_nested_messages_and_lists_of_them(every_type):
    """first_invalid_field looks inside a nested message, an optional nested message, and a list of messages, and
    names the field it finds there."""
    _, module, _ = every_type
    assert module.Nested(inner=module.Inner(label="")).first_invalid_field() == "label"
    assert module.Nested(inner=module.Inner(label="x"), maybe_inner=module.Inner(label="")).first_invalid_field() == "label"
    assert module.Lists(inners=[module.Inner(label="x"), module.Inner(label="")]).first_invalid_field() == "label"


def test_a_string_that_is_not_utf8_survives_decoding_and_encoding(every_type):
    """A string whose bytes are not valid UTF-8 is decoded without error and encoded back to the same bytes."""
    _, module, _ = every_type
    not_utf8 = b"\xff\xfe\x80"
    encoded = len(not_utf8).to_bytes(4, "little") + not_utf8 + (0).to_bytes(4, "little")
    decoded, _ = module.Text.decode(encoded)
    assert decoded.encode() == encoded


def test_a_list_of_enums_round_trips():
    """A list of enums is encoded as a count and the underlying integers, including a value, 9, that the enum does
    not list; it decodes to the same integers, and first_invalid_field names the list."""
    module = _generate("enum Colour : i16 {\n Red = 1\n Blue = -2\n}\nmessage M (id=1)\n list<Colour> colours\nend\n")
    message = module.M(colours=[module.Colour.Red, module.Colour.Blue, 9])
    encoded = message.encode()
    assert encoded == (3).to_bytes(4, "little") + b"\x01\x00\xfe\xff\x09\x00"
    decoded, _ = module.M.decode(encoded)
    assert decoded.colours == [1, -2, 9] and decoded.first_invalid_field() == "colours"


def test_names_that_are_python_keywords_gain_an_underscore():
    """A field or enum entry whose name is a Python keyword, such as from, class or None, is given that name followed
    by an underscore."""
    module = _generate("enum E : i8 {\n None = 0\n}\nmessage M (id=1)\n i32 from\n E class\nend\n")
    message = module.M(from_=3, class_=module.E.None_)
    decoded, _ = module.M.decode(message.encode())
    assert decoded.from_ == 3 and decoded.class_ == 0


# ----------------------------------------------------------------------------------------------------------------
# Framing on its own
# ----------------------------------------------------------------------------------------------------------------

def _stream():
    """The bytes of three PDUs one after another: one with a short body, one with an empty body, and one of 300 bytes."""
    return (pdu_framing.encode_pdu(1, 1, b"first", 10) + pdu_framing.encode_pdu(2, 1, b"", 0)
            + pdu_framing.encode_pdu(3, 2, bytes(300), -1))


def test_pdus_split_across_reads_or_joined_in_one_come_out_whole_and_in_order():
    """PduReader gives back the same PDUs, whole and in order, whether all their bytes arrive in one read or one byte
    at a time."""
    whole = pdu_framing.PduReader().feed(_stream())
    assert [(h.pdu_id, body) for h, body in whole] == [(1, b"first"), (2, b""), (3, bytes(300))]
    reader = pdu_framing.PduReader()
    one_byte_at_a_time = []
    for index in range(len(_stream())):
        one_byte_at_a_time.extend(reader.feed(_stream()[index:index + 1]))
    assert one_byte_at_a_time == whole
    assert reader.pending_bytes == 0


def test_an_incomplete_pdu_is_held_until_the_rest_arrives():
    """PduReader holds on to a PDU that has not all arrived, and gives it back once its last byte arrives."""
    reader = pdu_framing.PduReader()
    pdu = pdu_framing.encode_pdu(5, 1, b"abcdef")
    assert not reader.feed(pdu[:-1])
    assert reader.pending_bytes == len(pdu) - 1
    assert len(reader.feed(pdu[-1:])) == 1


def test_a_wrong_canary_raises_framing_error():
    """A PDU whose canary, the fixed value in its header that shows the header was read from the right place, is
    wrong raises FramingError."""
    pdu = bytearray(pdu_framing.encode_pdu(5, 1, b"abc"))
    pdu[16] ^= 0xFF
    with pytest.raises(pdu_framing.FramingError, match="canary"):
        pdu_framing.PduReader().feed(bytes(pdu))


def test_the_command_line_writes_a_python_module():
    """generate_cpp_from_dsl.py, run from the command line with --python, writes a Python module that imports and
    has the schema's messages."""
    output = _PROJECT_ROOT / "build" / "python_generator_tests" / f"cli_{uuid.uuid4().hex}.py"
    tool = _PROJECT_ROOT / "python" / "tools" / "code_generators" / "generate_cpp_from_dsl.py"
    # The build runs the generator with the python directory on PYTHONPATH, so the test runs it the same way.
    environment = {**os.environ, "PYTHONPATH": str(_PROJECT_ROOT / "python")}
    subprocess.run([sys.executable, str(tool), str(cross_language.EVERY_TYPE_DSL), "--python", str(output)], check=True, env=environment)
    module = _import(output.read_text())
    assert module.MESSAGES_BY_ID[2] is module.Text
    output.unlink()


def test_the_cpp_generator_treats_a_list_of_enums_as_integers_and_spells_the_smallest_i64():
    """The C++ generator holds a list of enums as a list of their underlying integers, and writes the smallest i64
    value as an expression, because C++ has no literal for it."""
    source = "enum Colour : i16 {\n Red = 1\n}\nenum Huge : i64 {\n Least = -9223372036854775808\n}\nmessage M (id=1)\n list<Colour> colours\nend\n"
    header = generate_cpp(source)
    assert "ListView<int16_t> colours" in header and "ColourView" not in header
    assert "Least = (-9223372036854775807LL - 1)" in header

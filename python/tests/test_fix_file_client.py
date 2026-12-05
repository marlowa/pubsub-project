# Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
# SPDX-License-Identifier: Apache-2.0
"""Tests for the FIX file client in python/tools/fix_file_client.

The client's modules import each other by their bare names, as a script's modules do, so the
client's directory is put on the import path here rather than the client being made a package.

These cover how a repeat count is read. A count is either a positive whole number written in
the file or ${value(name)}, the value of a -D option, so that one file can be run with any
count. Both forms of repeat take a count: a block, from repeat=N to endrepeat, and a single
line, repeat=N followed by a FIX message.
"""

import importlib
import sys
from pathlib import Path

import pytest

_CLIENT_DIRECTORY = Path(__file__).resolve().parents[1] / "tools" / "fix_file_client"
sys.path.insert(0, str(_CLIENT_DIRECTORY))
_client = importlib.import_module("fix_file_client")
_protocol = importlib.import_module("fix_file_protocol")

parse_repeat_count = _client.parse_repeat_count
parse_source_line = _client.parse_source_line
FixFromFileMessageProcessor = _protocol.FixFromFileMessageProcessor
FixFromFileProcessingError = _protocol.FixFromFileProcessingError
FixValueStore = _protocol.FixValueStore


def make_processor(definitions: dict[str, str]):
    """A processor holding the given -D values, as the client builds one from its command line."""
    return FixFromFileMessageProcessor(FixValueStore(definitions))


def read_block_count(text: str, definitions: dict[str, str]) -> int:
    """The count of a repeat block whose first line is repeat=<text>, read as the client reads it."""
    return parse_repeat_count(make_processor(definitions).expand_repeat_count(text))


def test_a_number_is_the_count() -> None:
    """A count written as a number in the file is used as it stands."""
    assert read_block_count("7", {}) == 7


def test_a_value_given_with_minus_d_is_the_count() -> None:
    """repeat=${value(count)} takes its count from -D count=N."""
    assert read_block_count("${value(count)}", {"count": "1000"}) == 1000


def test_a_value_that_was_never_given_is_refused() -> None:
    """A count naming a value that no -D option gave is refused, naming the value."""
    with pytest.raises(FixFromFileProcessingError, match="no value has been defined for 'count'"):
        read_block_count("${value(count)}", {})


def test_a_value_that_is_not_a_number_is_refused() -> None:
    """A value given with -D that is not a whole number is refused as a count."""
    with pytest.raises(FixFromFileProcessingError, match="must be a positive integer: 'abc'"):
        read_block_count("${value(count)}", {"count": "abc"})


@pytest.mark.parametrize("count", ["0", "-3"])
def test_a_count_below_one_is_refused(count: str) -> None:
    """A count of zero or less is refused, because a block must run at least once."""
    with pytest.raises(FixFromFileProcessingError, match="must be a positive integer"):
        read_block_count("${value(count)}", {"count": count})


@pytest.mark.parametrize("expression", ["${uid()}", "${now()}", "${seqNum()}"])
def test_a_function_other_than_value_is_refused_as_a_count(expression: str) -> None:
    """Only ${value(name)} may give a count; no other function yields one."""
    with pytest.raises(FixFromFileProcessingError, match="repeat count may only be a number or"):
        read_block_count(expression, {})


def test_the_one_line_form_takes_a_value_as_its_count() -> None:
    """The one-line form, repeat=N then a message, reads its count the same way as a block."""
    processor = make_processor({"count": "12"})
    count, message = parse_source_line("repeat=${value(count)} 8=FIXT.1.1|35=D|", processor.expand_repeat_count)
    assert count == 12
    assert message == "8=FIXT.1.1|35=D|"


def test_a_line_with_no_repeat_is_sent_once_and_unchanged() -> None:
    """A FIX message with no repeat in front of it is sent once, exactly as written."""
    processor = make_processor({})
    assert parse_source_line("8=FIXT.1.1|35=D|", processor.expand_repeat_count) == (1, "8=FIXT.1.1|35=D|")


def test_a_count_that_is_not_expanded_first_is_refused() -> None:
    """The text of the expression is not itself a number, so it must be expanded before it is read."""
    with pytest.raises(FixFromFileProcessingError, match=r"must be a positive integer: '\$\{value\(count\)\}'"):
        parse_repeat_count("${value(count)}")

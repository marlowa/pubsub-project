# Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
# SPDX-License-Identifier: Apache-2.0
"""Tests for how the FIX file client builds the messages it sends and checks the messages it receives.

A source line with functions such as ${seqNum()} or ${uid()} in it can be processed in two ways. The expansion path
replaces each function call in the line's text, then splits the line into fields, checks the header and frames the
message. The template path splits the line once, the first time it is seen, into fixed text and the places where
function results and the sequence number go, and later builds each message by filling those places in. The template
path is the one the client uses, because it is several times faster, and it must give exactly what the expansion path
gives: the same bytes, the same header values, and for a faulty line the same error with the same message.

These tests run every case through both paths and compare them, and check the exact bytes of a few messages against
values worked out by hand, so that the two paths cannot agree on a wrong answer unnoticed.

The client's modules import each other by their bare names, as a script's modules do, so python/pytest.ini puts the
client's directory on the import path for the tests.
"""

import itertools
import re

import pytest

from fix_file_protocol import (FixFileClientError, FixFromFileMessageProcessor, FixProtocolError, FixValueStore,
                               MessageProcessingContext, fields_to_map, first_field_value, format_current_time,
                               parse_wire_fields, validate_wire_message)

FIXED_TIME = "20261205-12:00:00.123456789"
HEADER = "8=FIXT.1.1|9=0000|"
ORDER = (HEADER + "35=D|34=${seqNum()}|52=${now()}|49=${value(compid)}|56=GATEWAY|11=${uid()}|55=BHP|54=1|60=${now()}|"
         "38=1657.0|40=2|44=31.94852|59=4|10=000|")
CANCEL = (HEADER + "35=F|34=${seqNum()}|52=${now()}|49=${value(compid)}|56=GATEWAY|41=${value(orderid)}|"
          "11=${value(cancelid)}|55=BHP|54=1|60=${now()}|10=000|")

# Each case: a name, a source line, the outbound sequence number, the inbound sequence number (None when the line is
# not processed in reply to an inbound message), and the names given ${uid()} values before the line is processed.
CASES = [
    ("logon", HEADER + "35=A|34=${seqNum()}|52=${now()}|49=${value(compid)}|56=GATEWAY|98=0|108=10|141=Y|"
     "789=${inboundSeqNum()}|554=${value(password)}|1137=9|10=000|", 1, 1, []),
    ("order", ORDER, 7, 1, []),
    ("order with groups", HEADER + "35=D|34=${seqNum()}|52=${now()}|49=${value(compid)}|56=GATEWAY|11=${uid()}|453=0|78=1|"
     "79=Account1|711=2|311=BLAH|879=916.0|311=FOO|54=1|60=${now()}|38=1|40=2|44=1|59=4|10=000|", 2, 1, []),
    ("cancel with assigned ids", CANCEL, 9, 1, ["orderid", "cancelid"]),
    ("named uid then its value", HEADER + "35=D|34=${seqNum()}|52=${now()}|49=X|56=Y|11=${uid(first)}|58=${value(first)}|10=000|",
     3, 1, []),
    ("seqnum in lower case", HEADER + "35=D|34=${seqnum()}|52=${now()}|49=X|56=Y|11=a|10=000|", 4, 1, []),
    ("several functions in one value", HEADER + "35=D|34=${seqNum()}|52=${now()}|49=X|56=Y|11=a${seqNum()}b${uid()}|10=000|",
     4, 1, []),
    ("no functions", HEADER + "35=D|34=1|52=20260101-00:00:00|49=X|56=Y|11=a|10=000|", 5, 1, []),
    ("body length and checksum given are replaced", "8=FIXT.1.1|9=12|35=0|34=${seqNum()}|52=${now()}|49=X|56=Y|10=255|",
     6, 1, []),
    ("empty begin string", "8=|9=0|35=0|34=${seqNum()}|52=${now()}|49=X|56=Y|10=0|", 1, 1, []),
    ("logout", HEADER + "35=5|34=${seqNum()}|52=${now()}|49=X|56=Y|10=000|", 8, 1, []),
    ("heartbeat interval not a number", HEADER + "35=A|34=${seqNum()}|52=${now()}|49=X|56=Y|108=ten|10=000|", 1, 1, []),
    ("heartbeat interval from a value", HEADER + "35=A|34=${seqNum()}|52=${now()}|49=X|56=Y|108=${value(interval)}|10=000|",
     1, 1, []),
    ("unknown function", HEADER + "35=D|34=${seqNum()}|52=${now()}|49=X|56=Y|11=${nosuch()}|10=000|", 1, 1, []),
    ("malformed function", HEADER + "35=D|34=${seqNum()}|52=${now()}|49=X|56=Y|11=${uid(|10=000|", 1, 1, []),
    ("value never defined", HEADER + "35=D|34=${seqNum()}|52=${now()}|49=X|56=Y|11=${value(missing)}|10=000|", 1, 1, []),
    ("value with an invalid name", HEADER + "35=D|34=${seqNum()}|52=${now()}|49=X|56=Y|11=${value(a-b)}|10=000|", 1, 1, []),
    ("now given an argument", HEADER + "35=D|34=${seqNum()}|52=${now(x)}|49=X|56=Y|11=a|10=000|", 1, 1, []),
    ("no sequence number", HEADER + "35=D|52=${now()}|49=X|56=Y|11=a|10=000|", 1, 1, []),
    ("two sequence numbers", HEADER + "35=D|34=${seqNum()}|34=2|52=${now()}|49=X|56=Y|11=a|10=000|", 1, 1, []),
    ("fixed sequence number that is wrong", HEADER + "35=D|34=5|52=${now()}|49=X|56=Y|11=a|10=000|", 1, 1, []),
    ("no sender", HEADER + "35=D|34=${seqNum()}|52=${now()}|56=Y|11=a|10=000|", 1, 1, []),
    ("two targets", HEADER + "35=D|34=${seqNum()}|52=${now()}|49=X|56=Y|56=Z|11=a|10=000|", 1, 1, []),
    ("no message type", HEADER + "34=${seqNum()}|52=${now()}|49=X|56=Y|11=a|10=000|", 1, 1, []),
    ("tag not a number", HEADER + "35=D|34=${seqNum()}|52=${now()}|49=X|56=Y|1x=a|10=000|", 1, 1, []),
    ("field without equals", HEADER + "35=D|34=${seqNum()}|52=${now()}|49=X|56=Y|junk|10=000|", 1, 1, []),
    ("empty field", HEADER + "35=D|34=${seqNum()}|52=${now()}||49=X|56=Y|10=000|", 1, 1, []),
    ("text that is not ascii", HEADER + "35=D|34=${seqNum()}|52=${now()}|49=X|56=Y|58=café|10=000|", 1, 1, []),
    ("value that is not ascii", HEADER + "35=D|34=${seqNum()}|52=${now()}|49=X|56=Y|58=${value(accented)}|10=000|", 1, 1, []),
    ("no begin string", "9=0000|35=D|34=${seqNum()}|52=${now()}|49=X|56=Y|10=000|", 1, 1, []),
    ("inbound sequence not available", HEADER + "35=A|34=${seqNum()}|52=${now()}|49=X|56=Y|789=${inboundSeqNum()}|10=000|",
     1, None, []),
]


def process(line: str, sequence: int, inbound: int | None, assigned: list[str], compile_templates: bool) -> dict:
    """What processing @p line gives, as a dictionary to compare: the message's bytes and header values, or the error.

    The processor is given a fixed time and ${uid()} values counting up from 1, so that the result depends only on the
    line and the sequence numbers."""
    counter = itertools.count(1)
    processor = FixFromFileMessageProcessor(
        FixValueStore({"compid": "CLIENT-1", "password": "secret", "interval": "30", "accented": "café"}),
        now_provider=lambda: FIXED_TIME, uid_provider=lambda: f"{next(counter):016x}", compile_templates=compile_templates)
    processor.begin_repeat_iteration()
    for name in assigned:
        processor.assign_block_value(name, "${uid()}")
    try:
        message = processor.process(line, MessageProcessingContext(sequence, inbound_sequence_number=inbound))
    except FixFileClientError as error:
        return {"error": f"{type(error).__name__}: {error}"}
    return {"wire": message.wire_bytes.decode("ascii").replace("\x01", "|"), "type": message.msg_type,
            "sequence": message.sequence_number, "sender": message.sender_comp_id, "target": message.target_comp_id,
            "heartbeat": message.heart_bt_int}


@pytest.mark.parametrize("name, line, sequence, inbound, assigned", CASES, ids=[case[0] for case in CASES])
def test_the_template_gives_what_expansion_gives(name: str, line: str, sequence: int, inbound: int | None,
                                                 assigned: list[str]) -> None:
    """Every case gives the same message, or the same error, through the template path as through the expansion path."""
    del name
    assert process(line, sequence, inbound, assigned, True) == process(line, sequence, inbound, assigned, False)


def test_a_line_processed_twice_gives_two_messages_from_the_same_template() -> None:
    """The second message from a line is built from the template made for the first, with its own sequence number and
    ${uid()} value."""
    counter = itertools.count(1)
    processor = FixFromFileMessageProcessor(FixValueStore({"compid": "C"}), now_provider=lambda: FIXED_TIME,
                                            uid_provider=lambda: f"{next(counter):016x}")
    first = processor.process(ORDER, MessageProcessingContext(1)).wire_bytes
    second = processor.process(ORDER, MessageProcessingContext(2)).wire_bytes
    assert first_field_value(first, b"34") == "1" and first_field_value(second, b"34") == "2"
    assert first_field_value(first, b"11") == "0000000000000001"
    assert first_field_value(second, b"11") == "0000000000000002"


@pytest.mark.parametrize("compile_templates", [True, False])
def test_an_order_has_the_bytes_worked_out_by_hand(compile_templates: bool) -> None:
    """The order's body is 159 bytes long and its bytes sum to 214 modulo 256; those were counted independently of the
    client's code."""
    body = ("35=D|34=7|52=20261205-12:00:00.123456789|49=CLIENT-1|56=GATEWAY|11=0000000000000001|55=BHP|54=1|"
            "60=20261205-12:00:00.123456789|38=1657.0|40=2|44=31.94852|59=4|")
    assert len(body) == 159
    head = "8=FIXT.1.1|9=0159|"
    checksum = sum((head + body).replace("|", "\x01").encode("ascii")) % 256
    assert checksum == 214
    result = process(ORDER, 7, 1, [], compile_templates)
    assert result == {"wire": head + body + "10=214|", "type": "D", "sequence": 7, "sender": "CLIENT-1",
                      "target": "GATEWAY", "heartbeat": None}


@pytest.mark.parametrize("compile_templates", [True, False])
def test_a_cancel_carries_the_ids_assigned_for_its_block(compile_templates: bool) -> None:
    """The ids assigned with ${uid()} at the start of a block are the values of OrigClOrdID(41) and ClOrdID(11)."""
    wire = process(CANCEL, 9, 1, ["orderid", "cancelid"], compile_templates)["wire"]
    assert "|41=0000000000000001|11=0000000000000002|" in wire


@pytest.mark.parametrize("compile_templates", [True, False])
@pytest.mark.parametrize("case, expected", [
    ("heartbeat interval not a number", "FixFromFileProcessingError: HeartBtInt(108) is not an integer: 'ten'"),
    ("value never defined", "FixFromFileProcessingError: no value has been defined for 'missing'"),
    ("text that is not ascii", "FixFromFileProcessingError: FIX fields must contain ASCII characters only"),
    ("value that is not ascii", "FixFromFileProcessingError: FIX fields must contain ASCII characters only"),
    ("inbound sequence not available",
     "FixFromFileProcessingError: function 'inboundSeqNum' is only available when processing an inbound message"),
    ("unknown function", "FixFromFileProcessingError: unknown function 'nosuch'"),
])
def test_a_faulty_line_is_refused_with_its_message(compile_templates: bool, case: str, expected: str) -> None:
    """A faulty line is refused with a message that says what is wrong with it, by either path."""
    _, line, sequence, inbound, assigned = next(entry for entry in CASES if entry[0] == case)
    assert process(line, sequence, inbound, assigned, compile_templates) == {"error": expected}


def frame(body: bytes) -> bytes:
    """A complete FIX message with the given fields after BodyLength, each ending in SOH."""
    message = b"8=FIXT.1.1\x019=" + str(len(body)).encode("ascii") + b"\x01" + body
    return message + b"10=" + f"{sum(message) % 256:03d}".encode("ascii") + b"\x01"


@pytest.mark.parametrize("message", [
    frame(b"35=F\x0111=abc\x0141=xyz\x0111=second\x01"),
    frame(b"35=D\x01111=not this\x01411=nor this\x01"),
    frame(b"35=D\x0111=\x01"),
], ids=["first of two", "longer tags only", "empty value"])
@pytest.mark.parametrize("tag", ["11", "41"])
def test_a_field_found_by_searching_is_the_field_parsing_finds(message: bytes, tag: str) -> None:
    """first_field_value finds the first field with a tag, and not a longer tag ending in the same digits."""
    assert first_field_value(message, tag.encode("ascii")) == fields_to_map(parse_wire_fields(message)).get(tag)


REPORT_BODY = b"35=8\x0149=GATEWAY\x0156=CLIENT\x0134=2\x0111=abc\x01"
GOOD_REPORT = frame(REPORT_BODY)
# GOOD_REPORT with a BodyLength one more than the body's length, and the CheckSum it then needs, so that only the length
# is wrong.
LONG_BY_ONE = frame(REPORT_BODY).replace(b"\x019=" + str(len(REPORT_BODY)).encode("ascii"),
                                         b"\x019=" + str(len(REPORT_BODY) + 1).encode("ascii"))
LONG_BY_ONE = LONG_BY_ONE[:LONG_BY_ONE.rfind(b"10=")] + b"10=" + f"{sum(LONG_BY_ONE[:LONG_BY_ONE.rfind(b'10=')]) % 256:03d}".encode(
    "ascii") + b"\x01"


@pytest.mark.parametrize("message, error", [
    (GOOD_REPORT, None),
    (GOOD_REPORT[:-4] + b"000\x01", "inbound CheckSum mismatch"),
    (LONG_BY_ONE, "inbound BodyLength mismatch"),
    (GOOD_REPORT[:-4] + b"abc\x01", "inbound BodyLength or CheckSum is not numeric"),
], ids=["good", "wrong checksum", "wrong body length", "checksum not a number"])
def test_a_received_message_is_checked(message: bytes, error: str | None) -> None:
    """A received message whose body length or checksum is wrong is refused, saying which."""
    if error is None:
        validate_wire_message(message)
        return
    with pytest.raises(FixProtocolError, match=re.escape(error)):
        validate_wire_message(message)


def test_the_body_length_case_differs_from_the_good_message_only_in_length_and_checksum() -> None:
    """The faulty message in the test above declares a length one too many, so it tests the length and nothing else."""
    assert LONG_BY_ONE != GOOD_REPORT
    assert fields_to_map(parse_wire_fields(LONG_BY_ONE))["9"] == str(len(REPORT_BODY) + 1)


def test_the_current_time_is_a_fix_timestamp() -> None:
    """The time is UTC as FIX writes it, with nine digits after the second, however often it is asked for."""
    for _ in range(3):
        assert re.fullmatch(r"\d{8}-\d{2}:\d{2}:\d{2}\.\d{9}", format_current_time())

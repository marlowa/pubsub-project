# Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
# SPDX-License-Identifier: Apache-2.0
"""Tests of the check that an external message has every field of the FIX messages it is made from: each rule is broken in
turn, and the check must say so."""

import os
import subprocess
import sys
from pathlib import Path

import pytest

from dsl.fix_coverage import problems_with_fix_fields
from dsl.parser import Parser
from fix_dictionary.parser import parse_dictionaries

PROJECT_ROOT = Path(__file__).resolve().parents[2]
CHECK = PROJECT_ROOT / "python" / "tools" / "schema_checks" / "check_event_has_fix_fields.py"

DICTIONARY = """
<fix major="5" minor="0" servicepack="2">
  <fields>
    <field number="6" name="AvgPx" type="PRICE"/>
    <field number="11" name="ClOrdID" type="STRING"/>
    <field number="48" name="SecurityID" type="STRING"/>
    <field number="448" name="PartyID" type="STRING"/>
    <field number="453" name="NoPartyIDs" type="NUMINGROUP"/>
  </fields>
  <components>
    <component name="Instrument"><field name="SecurityID" required="N"/></component>
    <component name="Parties"><group name="NoPartyIDs" required="N"><field name="PartyID" required="N"/></group></component>
  </components>
  <messages>
    <message name="Order" msgtype="D" msgcat="app"><field name="ClOrdID" required="Y"/><component name="Instrument" required="Y"/></message>
    <message name="Report" msgtype="8" msgcat="app">
      <field name="ClOrdID" required="Y"/><field name="AvgPx" required="Y"/><component name="Parties" required="N"/>
    </message>
  </messages>
</fix>
"""

EVENT = """
external_topic events { Event }
message Party
    optional string party_id "FIX PartyID (tag 448)"
end
message Event (version=1)
    i32 trading_day "The venue's trading day"
    string cl_ord_id "FIX ClOrdID (tag 11): the member's identifier"
    optional string security_id "FIX SecurityID (tag 48)"
    list<Party> parties "FIX NoPartyIDs (tag 453)"
end
"""

LEFT_OUT = {"AvgPx": "there are no fills"}


def _problems(tmp_path, event=EVENT, dictionary=DICTIONARY, left_out=None):
    """What the check says of these definitions."""
    path = tmp_path / "dictionary.xml"
    path.write_text(dictionary, encoding="utf-8")
    return problems_with_fix_fields(Parser(event).parse(), "Event", parse_dictionaries([path]), ["Order", "Report"], LEFT_OUT if left_out is None else left_out)


def _replaced(text, old, new):
    assert text.count(old) == 1, old
    return text.replace(old, new)


def test_an_event_with_every_field_passes(tmp_path):
    """Fields inside a component, a group and an inner message count too."""
    assert not _problems(tmp_path)


@pytest.mark.parametrize("line, name", [
    ('    string cl_ord_id "FIX ClOrdID (tag 11): the member\'s identifier"\n', "FIX ClOrdID (tag 11)"),
    ('    optional string security_id "FIX SecurityID (tag 48)"\n', "FIX SecurityID (tag 48)"),
])
def test_a_field_the_event_lacks_is_reported(tmp_path, line, name):
    """One of both messages, and one that only the order has, inside a component."""
    problems = _problems(tmp_path, event=_replaced(EVENT, line, ""))
    assert len(problems) == 1 and problems[0].startswith(f"{name} is in the venue's Order or Report and not in Event")


def test_a_field_added_to_the_dictionary_is_reported(tmp_path):
    """The case the check is for: someone adds a field to a venue message and does not think of the event."""
    dictionary = _replaced(DICTIONARY, '<field number="448"', '<field number="58" name="Text" type="STRING"/><field number="448"')
    dictionary = _replaced(dictionary, '<group name="NoPartyIDs" required="N">', '<group name="NoPartyIDs" required="N"><field name="Text" required="N"/>')
    problems = _problems(tmp_path, dictionary=dictionary)
    assert len(problems) == 1 and problems[0].startswith("FIX Text (tag 58) is in the venue's")


@pytest.mark.parametrize("left_out, reason", [
    ({}, "FIX AvgPx (tag 6) is in the venue's"),
    ({**LEFT_OUT, "ClOrdID": "not wanted"}, "FIX ClOrdID is listed as left out, and Event.cl_ord_id holds it"),
    ({**LEFT_OUT, "Nothing": "not wanted"}, "FIX Nothing is listed as left out, and none of Order, Report has it"),
    ({"AvgPx": " "}, "FIX AvgPx is listed as left out with no reason"),
])
def test_a_wrong_list_of_fields_left_out_is_reported(tmp_path, left_out, reason):
    """A list that lacks a field, or names one it should not, or does not say why."""
    problems = _problems(tmp_path, left_out=left_out)
    assert len(problems) == 1 and problems[0].startswith(reason)


@pytest.mark.parametrize("old, new, reason", [
    (' "The venue\'s trading day"', "", "Event.trading_day: has no description"),
    ("SecurityID (tag 48)", "SecurityID (tag 11)", "Event.security_id: says it holds FIX SecurityID (tag 11); in the data dictionary tag 11 is ClOrdID"),
    ("SecurityID (tag 48)", "SecurityID (tag 49)", "Event.security_id: says it holds FIX SecurityID (tag 49); in the data dictionary tag 49 is not defined"),
    ("The venue's trading day", "FIX SecurityID (tag 48)", "Event.security_id: says it holds FIX SecurityID (tag 48), and so does Event.trading_day"),
])
def test_a_wrong_description_is_reported(tmp_path, old, new, reason):
    """A description names the wrong FIX field, or one that another field holds, or is missing."""
    assert any(problem.startswith(reason) for problem in _problems(tmp_path, event=_replaced(EVENT, old, new)))


def test_the_command_fails_when_the_event_lacks_a_field(tmp_path):
    """The program the build runs, on the project's own files and then with a field taken out of the event."""
    event_dsl = PROJECT_ROOT / "applications" / "order_activity_recorder" / "order_events.dsl"
    environment = dict(os.environ, PYTHONPATH=str(PROJECT_ROOT / "python"))
    assert subprocess.run([sys.executable, str(CHECK)], check=False, capture_output=True, env=environment).returncode == 0

    lines = event_dsl.read_text(encoding="utf-8").splitlines(keepends=True)
    without_stop_px = tmp_path / "order_events.dsl"
    without_stop_px.write_text("".join(line for line in lines if "stop_px" not in line), encoding="utf-8")
    finished = subprocess.run([sys.executable, str(CHECK), "--event-dsl", str(without_stop_px)], check=False, capture_output=True, text=True, env=environment)
    assert finished.returncode == 1
    assert "FIX StopPx (tag 99)" in finished.stderr

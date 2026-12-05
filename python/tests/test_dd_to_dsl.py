# Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
# SPDX-License-Identifier: Apache-2.0
"""Tests of dd_to_dsl, which converts messages of a FIX data dictionary, an XML file, into DSL message declarations."""

import re

import pytest

from dd_to_dsl.__main__ import main
from dd_to_dsl.generator import GeneratorError, generate_dsl
from dd_to_dsl.spec import MessageSpec, Spec

# A small synthetic FIX dictionary exercising: a CHAR enum, an INT enum, a STRING field
# that carries values (must NOT become an enum), a MULTIPLECHARVALUE field (ditto), a
# plain CHAR field (-> char), a plain STRING field, an inlined component, and a repeating
# group with a nested group.
DD_XML = """<fix major="9" minor="9">
  <fields>
    <field number="11" name="ClOrdID" type="STRING"/>
    <field number="18" name="ExecInst" type="MULTIPLECHARVALUE"><value enum="1" description="NOT_HELD"/></field>
    <field number="21" name="HandlInst" type="CHAR"/>
    <field number="40" name="OrdType" type="CHAR"><value enum="1" description="MARKET"/><value enum="2" description="LIMIT"/></field>
    <field number="65" name="SymbolSfx" type="STRING"><value enum="CD" description="EUCP"/><value enum="WI" description="WHEN_ISSUED"/></field>
    <field number="103" name="OrdRejReason" type="INT"><value enum="0" description="BROKER"/><value enum="1" description="UNKNOWN_SYMBOL"/></field>
    <field number="448" name="PartyID" type="STRING"/>
    <field number="447" name="PartyIDSource" type="CHAR"><value enum="D" description="PROPRIETARY"/></field>
    <field number="452" name="PartyRole" type="INT"><value enum="1" description="EXECUTING_FIRM"/></field>
    <field number="453" name="NoPartyIDs" type="NUMINGROUP"/>
    <field number="523" name="PartySubID" type="STRING"/>
    <field number="802" name="NoPartySubIDs" type="NUMINGROUP"/>
  </fields>
  <components>
    <component name="Parties">
      <group name="NoPartyIDs" required="N">
        <field name="PartyID" required="Y"/>
        <field name="PartyIDSource" required="N"/>
        <field name="PartyRole" required="N"/>
        <group name="NoPartySubIDs" required="N">
          <field name="PartySubID" required="N"/>
        </group>
      </group>
    </component>
  </components>
  <messages>
    <message name="DemoOrder" msgtype="D" msgcat="app">
      <field name="ClOrdID" required="Y"/>
      <field name="OrdType" required="Y"/>
      <field name="HandlInst" required="N"/>
      <field name="SymbolSfx" required="N"/>
      <field name="ExecInst" required="N"/>
      <field name="OrdRejReason" required="N"/>
      <component name="Parties" required="N"/>
    </message>
  </messages>
</fix>
"""


def _generate(tmp_path, messages=None):
    """The DSL the converter writes from the small dictionary above, for @p messages, or for DemoOrder alone when no
    messages are given."""
    dd = tmp_path / "demo.xml"
    dd.write_text(DD_XML, encoding="utf-8")
    spec = Spec(
        output="out.dsl",
        data_dictionary=["demo.xml"],
        enums=[],
        messages=messages if messages is not None else [MessageSpec(name="DemoOrder", pdu_id=1000)],
    )
    return generate_dsl(spec, tmp_path)


def _message_body(dsl, name):
    """The lines between the header of message @p name in @p dsl and its end."""
    match = re.search(rf"^message {name} .*?\n(.*?)\nend", dsl, re.DOTALL | re.MULTILINE)
    assert match, f"message {name} not found"
    return match.group(1)


def test_char_field_with_values_is_a_char_enum(tmp_path):
    """A FIX CHAR field with listed values becomes an enum whose underlying type is char, with each value's description
    as the entry's name, and the message's field is of that enum."""
    dsl = _generate(tmp_path)
    assert "enum OrdType : char {" in dsl
    assert "Market = '1'" in dsl and "Limit = '2'" in dsl
    assert "OrdType ord_type" in _message_body(dsl, "DemoOrder")


def test_int_field_with_values_is_an_i32_enum(tmp_path):
    """A FIX INT field with listed values becomes an enum whose underlying type is i32."""
    dsl = _generate(tmp_path)
    assert "enum OrdRejReason : i32 {" in dsl
    assert "Broker = 0" in dsl and "UnknownSymbol = 1" in dsl
    assert "OrdRejReason ord_rej_reason" in _message_body(dsl, "DemoOrder")


def test_string_field_with_values_is_not_an_enum(tmp_path):
    """A FIX STRING field stays a string even when the dictionary lists values for it, because a string's values may be
    longer than one character and a DSL enum's may not."""
    dsl = _generate(tmp_path)
    assert "enum SymbolSfx" not in dsl
    assert "string symbol_sfx" in _message_body(dsl, "DemoOrder")


def test_multiplecharvalue_field_is_not_an_enum(tmp_path):
    """A FIX MULTIPLECHARVALUE field, which holds several values separated by spaces, stays a string."""
    dsl = _generate(tmp_path)
    assert "enum ExecInst" not in dsl
    assert "string exec_inst" in _message_body(dsl, "DemoOrder")


def test_plain_char_field_maps_to_char_not_string(tmp_path):
    """A FIX CHAR field with no listed values becomes a char, not a string, so that it is still shown as a character
    rather than as a number."""
    # Preserves the int-vs-char display distinction: a non-enum CHAR is a `char`.
    dsl = _generate(tmp_path)
    assert "char handl_inst" in _message_body(dsl, "DemoOrder")


def test_component_is_inlined_not_emitted_as_a_message(tmp_path):
    """The fields of a FIX component are written into each message that uses the component; the component does not
    become a message of its own."""
    dsl = _generate(tmp_path)
    assert "message Parties" not in dsl  # the component is spliced in, not its own message


def test_repeating_group_becomes_list_and_nested_group_precedes_parent(tmp_path):
    """A FIX repeating group becomes a list of a message holding one repetition, named after the group without its No
    prefix. A group inside another group is declared before the message of the group that holds it."""
    dsl = _generate(tmp_path)
    # The group appears on the parent as a list of its body message (No-prefix dropped).
    assert "list<PartyIDs> no_party_i_ds" in _message_body(dsl, "DemoOrder")
    # Nested group body message must be defined before the group that references it.
    assert dsl.index("message PartySubIDs ") < dsl.index("message PartyIDs "), "nested group must be declared before its parent"
    assert "list<PartySubIDs>" in _message_body(dsl, "PartyIDs")


def test_required_vs_optional_follows_the_dd(tmp_path):
    """A field the dictionary marks required is a plain field, and one it marks not required is optional."""
    body = _message_body(_generate(tmp_path), "DemoOrder")
    assert re.search(r"^    string cl_ord_id", body, re.MULTILINE)          # required -> no 'optional'
    assert re.search(r"^    optional char handl_inst", body, re.MULTILINE)  # required='N' -> optional


def test_unknown_message_raises(tmp_path):
    """Asking for a message the dictionary does not have is refused."""
    with pytest.raises(GeneratorError):
        _generate(tmp_path, messages=[MessageSpec(name="NoSuchMessage", pdu_id=1)])


def test_cli_all_assigns_ids_from_base(tmp_path, capsys):
    """With --all, the command line converts every message, numbering them upwards from the --id-base given."""
    dd = tmp_path / "demo.xml"
    dd.write_text(DD_XML, encoding="utf-8")
    rc = main(["--dd", str(dd), "--all", "--id-base", "1000", "--stdout"])
    assert rc == 0
    out = capsys.readouterr().out
    assert "DemoOrder = 1000" in out


def test_cli_explicit_message_and_bad_arg(tmp_path, capsys):
    """--message Name:id converts that message with that id; --message without an id is refused with exit status 1."""
    dd = tmp_path / "demo.xml"
    dd.write_text(DD_XML, encoding="utf-8")
    assert main(["--dd", str(dd), "--message", "DemoOrder:2000", "--stdout"]) == 0
    assert "DemoOrder = 2000" in capsys.readouterr().out
    assert main(["--dd", str(dd), "--message", "DemoOrder", "--stdout"]) == 1  # missing :id

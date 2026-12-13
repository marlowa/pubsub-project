# Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
# SPDX-License-Identifier: Apache-2.0
"""Compares the message an external topic carries with the FIX messages it is made from, so that a field of theirs is left
out of it only on purpose (docs/pubsub/oar_external_stream.md, section 5.3).

A field of the external message says which FIX field it holds by a description that begins "FIX <name> (tag <number>)".
"""

import re
from typing import Dict, List, Set, Tuple

from fix_dictionary.model import Dictionary

from .ast import DslFile, ListType, MessageDecl, ReferenceType

_FIX_FIELD = re.compile(r"FIX (\w+) \(tag (\d+)\)")


def fix_fields_of(dictionary: Dictionary, message_name: str) -> Dict[int, str]:
    """The name of every field the FIX message has, by tag number, with those inside its components and repeating groups."""
    numbers = {field.name: number for number, field in dictionary.fields.items()}
    message = next((candidate for candidate in dictionary.messages.values() if candidate.name == message_name), None)
    if message is None:
        raise ValueError(f"the FIX data dictionary has no message {message_name}")
    found: Dict[int, str] = {}
    visited: Set[str] = set()

    def collect(members) -> None:
        for member in members:
            # A group has a field of its own, which counts its entries.
            if member.kind in ("field", "group"):
                found[numbers[member.name]] = member.name
            if member.kind in ("component", "group") and member.name not in visited:
                visited.add(member.name)
                collect(dictionary.components.get(member.name, []))

    collect(message.members)
    return found


def _fields_published(tree: DslFile, message_name: str):
    """Each field of the message and of every message inside it, as the message's name and the field."""
    messages = {declaration.name: declaration for declaration in tree.declarations if isinstance(declaration, MessageDecl)}
    waiting, seen = [message_name], set()
    while waiting:
        name = waiting.pop()
        if name in seen:
            continue
        seen.add(name)
        for field in messages[name].fields:
            yield name, field
            element = field.type
            while isinstance(element, ListType):
                element = element.element_type
            if isinstance(element, ReferenceType) and element.name in messages:
                waiting.append(element.name)


def _published_fix_fields(tree: DslFile, message_name: str, dictionary: Dictionary) -> Tuple[Dict[int, str], List[str]]:
    """Which field of the external message holds each FIX field, by tag number, and what is wrong with the descriptions."""
    published: Dict[int, str] = {}
    problems: List[str] = []
    for owner, field in _fields_published(tree, message_name):
        where = f"{owner}.{field.name}"
        named = _FIX_FIELD.match(field.description)
        if not field.description:
            problems.append(f"{where}: has no description, so the schema does not say what it holds")
        if named is None:
            continue
        name, number = named.group(1), int(named.group(2))
        known = dictionary.fields.get(number)
        if known is None or known.name != name:
            in_dictionary = known.name if known else "not defined"
            problems.append(f"{where}: says it holds FIX {name} (tag {number}); in the data dictionary tag {number} is {in_dictionary}")
        elif number in published:
            problems.append(f"{where}: says it holds FIX {name} (tag {number}), and so does {published[number]}")
        else:
            published[number] = where
    return published, problems


def _problems_with_left_out(left_out: Dict[str, str], published: Dict[str, str], wanted: Set[str], fix_messages: List[str]) -> List[str]:
    """What is wrong with the list of fields left out, given the FIX fields published, by name, and those of the FIX messages."""
    problems = []
    for name, reason in left_out.items():
        if name in published:
            problems.append(f"FIX {name} is listed as left out, and {published[name]} holds it")
        elif name not in wanted:
            problems.append(f"FIX {name} is listed as left out, and none of {', '.join(fix_messages)} has it")
        if not reason.strip():
            problems.append(f"FIX {name} is listed as left out with no reason")
    return problems


def problems_with_fix_fields(tree: DslFile, message_name: str, dictionary: Dictionary, fix_messages: List[str], left_out: Dict[str, str]) -> List[str]:
    """What is wrong with the external message, compared with the FIX messages it is made from.

    @param left_out The FIX fields left out on purpose: the reason, by the field's name.
    """
    published, problems = _published_fix_fields(tree, message_name, dictionary)
    wanted: Dict[int, str] = {}
    for fix_message in fix_messages:
        wanted.update(fix_fields_of(dictionary, fix_message))
    for number, name in sorted(wanted.items()):
        if number not in published and name not in left_out:
            problems.append(f"FIX {name} (tag {number}) is in the venue's {' or '.join(fix_messages)} and not in {message_name}. Add it to the event, or to "
                            f"the list of fields left out, with the reason")
    published_names = {dictionary.fields[number].name: where for number, where in published.items()}
    return problems + _problems_with_left_out(left_out, published_names, set(wanted.values()), fix_messages)

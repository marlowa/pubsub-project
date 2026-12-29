#!/usr/bin/env python3
# Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
# SPDX-License-Identifier: Apache-2.0
"""The high availability tests' end of the test event channel (docs/availability/test_events.md).

The listener itself is that of libraries/tell_the_test, whose python/tell_the_test.py says how it works and what fails a
test. What is here is the venue's part: which events there are, and the questions the tests ask about them.

The test opens a TestEventListener before it starts the venue, and passes its address to each component that is to
send test events, in a [test_events] section of the configuration the component is started with. The events are DSL
messages from libraries/pubsub_itc_fw/include/pubsub_itc_fw/test_events.dsl, and from the DSL files applications keep
for their own events (EVENT_MODULES), decoded here with the Python modules the build generates from those files and
installs into lib/python.
"""

from __future__ import annotations

import importlib
import sys
from pathlib import Path
from typing import Callable, Dict, Optional

_LIBRARY = Path(__file__).resolve().parent.parent / "libraries" / "tell_the_test" / "python"
if str(_LIBRARY) not in sys.path:
    sys.path.insert(0, str(_LIBRARY))
tell_the_test = importlib.import_module("tell_the_test")

# What the tests take from the library, by the names they use.
Hello = tell_the_test.Hello
ReceivedEvent = tell_the_test.ReceivedEvent
TestEventFailure = tell_the_test.TestEventFailure
introduced = tell_the_test.introduced
message_of = tell_the_test.message_of
process_is_running = tell_the_test.process_is_running

# The generated modules whose messages may arrive on a test event connection: the library's first, then each application's.
EVENT_MODULES = ("test_events", "matching_engine_test_events", "sequencer_test_events", "fix_order_gateway_test_events",
                 "order_activity_recorder_test_events", "matching_engine_publisher_test_events")


def load_generated_modules(python_dir: Path, module_names=EVENT_MODULES):
    """Import the generated event modules from the installed lib/python directory.

    Returns the modules by name. Two modules that define the same message id would make a message
    ambiguous, so that is refused here rather than decoded as whichever came first."""
    if str(python_dir) not in sys.path:
        sys.path.insert(0, str(python_dir))
    modules = {name: importlib.import_module(name) for name in module_names}
    owner: Dict[int, str] = {}
    for name, module in modules.items():
        for message_id in module.MESSAGES_BY_ID:
            if message_id in owner:
                raise TestEventFailure(f"message id {message_id} is defined by both {owner[message_id]} and {name}")
            owner[message_id] = name
    return modules


class TestEventListener(tell_the_test.TestEventListener):
    """The library's listener, for the events of the generated modules in an installed lib/python directory."""

    def __init__(self, python_dir: Path, close_grace: float = 5.0, module_names=EVENT_MODULES) -> None:
        self.modules = load_generated_modules(python_dir, module_names)
        super().__init__([message_class for module in self.modules.values() for message_class in module.MESSAGES_BY_ID.values()], close_grace)

    @property
    def messages(self):
        """The generated test_events module, for its message classes and LeadershipRole."""
        return self.modules["test_events"]


def leads(test_events_module, component: Optional[str] = None) -> Callable[[ReceivedEvent], bool]:
    """A predicate: a RoleChanged saying that the instance now leads, from component if one is named."""
    return role_changed(test_events_module, component, test_events_module.LeadershipRole.Leader)


def follows(test_events_module, component: Optional[str] = None) -> Callable[[ReceivedEvent], bool]:
    """A predicate: a RoleChanged saying that the instance now follows, from component if one is named."""
    return role_changed(test_events_module, component, test_events_module.LeadershipRole.Follower)


def role_changed(test_events_module, component: Optional[str] = None, to_role=None) -> Callable[[ReceivedEvent], bool]:
    """A predicate: a RoleChanged, to to_role if one is given, from component if one is named."""
    def predicate(event: ReceivedEvent) -> bool:
        return (isinstance(event.message, test_events_module.RoleChanged) and (to_role is None or event.message.to_role == to_role)
                and (component is None or event.component == component))
    return predicate


def lease_changed(test_events_module, component: Optional[str], change, granted_by=None) -> Callable[[ReceivedEvent], bool]:
    """A predicate: a LeaseChanged of the given kind, by the given voter if one is given, from component if one is named."""
    def predicate(event: ReceivedEvent) -> bool:
        return (isinstance(event.message, test_events_module.LeaseChanged) and event.message.change == change
                and (granted_by is None or event.message.granted_by == granted_by) and (component is None or event.component == component))
    return predicate


def granted_to(test_events_module, component: Optional[str], pair_id: int, instance: int) -> Callable[[ReceivedEvent], bool]:
    """A predicate: a LeaseGrantedTo saying that a third voter (component, if named) granted instance of pair_id a lease."""
    def predicate(event: ReceivedEvent) -> bool:
        return (isinstance(event.message, test_events_module.LeaseGrantedTo) and event.message.pair_id == pair_id
                and event.message.instance == instance and (component is None or event.component == component))
    return predicate


def order_outcome(engine_events_module, component: Optional[str], cl_ord_id: str, outcome=None,
                  during_catch_up: Optional[bool] = None) -> Callable[[ReceivedEvent], bool]:
    """A predicate: an OrderOutcome from the matching engine (component, if named) for cl_ord_id, with the given outcome
    and catch-up flag where those are given."""
    def predicate(event: ReceivedEvent) -> bool:
        return (isinstance(event.message, engine_events_module.OrderOutcome) and event.message.cl_ord_id == cl_ord_id
                and (outcome is None or event.message.outcome == outcome)
                and (during_catch_up is None or bool(event.message.during_catch_up) == during_catch_up)
                and (component is None or event.component == component))
    return predicate


def catch_up(engine_events_module, component: Optional[str], stage) -> Callable[[ReceivedEvent], bool]:
    """A predicate: a CatchUp at the given stage from the matching engine (component, if named)."""
    def predicate(event: ReceivedEvent) -> bool:
        return (isinstance(event.message, engine_events_module.CatchUp) and event.message.stage == stage
                and (component is None or event.component == component))
    return predicate


def connection_made(test_events_module, component: Optional[str], service: str) -> Callable[[ReceivedEvent], bool]:
    """A predicate: component (any, if none is named) made a connection to service."""
    def predicate(event: ReceivedEvent) -> bool:
        return (isinstance(event.message, test_events_module.ConnectionChanged) and event.message.made and event.message.service == service
                and (component is None or event.component == component))
    return predicate

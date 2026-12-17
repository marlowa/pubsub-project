# Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
# SPDX-License-Identifier: Apache-2.0

"""Tests of the high availability tests' end of the test event channel (scripts/test_event_listener.py).

A component is played by a socket in the test, sending what the library's TestEventChannel sends. The generated
test_events module is made from the library's DSL file into the build tree, as the build makes it. python/pytest.ini
puts scripts/ on the import path, so that test_event_listener is imported like any other module.
"""

import os
import socket
import subprocess
import threading
import time
from pathlib import Path

import pytest
import test_event_listener

from dsl.generator_python import PythonGenerator
from dsl.loader import load
from dsl.validator import Validator
from dsl import pdu_framing

_PROJECT_ROOT = Path(__file__).resolve().parent.parent.parent
_PYTHON_DIR = _PROJECT_ROOT / "build" / "test_event_listener_tests"


@pytest.fixture(scope="module", autouse=True)
def generated_modules():
    """test_events.py and matching_engine_test_events.py, generated from their DSL files, beside a copy of pdu_framing.py."""
    _PYTHON_DIR.mkdir(parents=True, exist_ok=True)
    for dsl in (_PROJECT_ROOT / "libraries" / "pubsub_itc_fw" / "include" / "pubsub_itc_fw" / "test_events.dsl",
                _PROJECT_ROOT / "applications" / "matching_engine" / "matching_engine_test_events.dsl",
                _PROJECT_ROOT / "applications" / "sequencer" / "sequencer_test_events.dsl",
                _PROJECT_ROOT / "applications" / "fix_order_gateway" / "fix_order_gateway_test_events.dsl",
                _PROJECT_ROOT / "applications" / "order_activity_recorder" / "order_activity_recorder_test_events.dsl",
                _PROJECT_ROOT / "applications" / "matching_engine_publisher" / "matching_engine_publisher_test_events.dsl"):
        tree = load(dsl)
        Validator(tree).validate()
        (_PYTHON_DIR / f"{dsl.stem}.py").write_text(PythonGenerator(source_name=dsl.name).emit(tree))
    (_PYTHON_DIR / "pdu_framing.py").write_text(Path(pdu_framing.__file__).read_text(encoding="utf-8"))


@pytest.fixture(name="listener")
def listener_fixture():
    """A listener reading the generated modules, closed when the test ends."""
    made = test_event_listener.TestEventListener(_PYTHON_DIR)
    yield made
    made.close()


def _component(listener, name="sequencer_primary", process_id=None):
    """A connected socket that has introduced itself as name's SequencerThread, running as process_id (this process if None)."""
    sock = socket.create_connection((listener.host, listener.port))
    events = listener.messages
    hello = events.TestEventsHello(component=name, instance=1, thread="SequencerThread", process_id=os.getpid() if process_id is None else process_id)
    sock.sendall(pdu_framing.encode_pdu(events.TestEventsHello.MESSAGE_ID, 1, hello.encode()))
    return sock


def _role_changed(listener, to_role, epoch=1):
    """The framed bytes of a RoleChanged event saying the primary sequencer has moved to @p to_role in @p epoch."""
    events = listener.messages
    message = events.RoleChanged(owner="sequencer", instance=1, from_role=events.LeadershipRole.Unknown, to_role=to_role, epoch=epoch)
    return pdu_framing.encode_pdu(events.RoleChanged.MESSAGE_ID, 1, message.encode())


def test_an_event_sent_a_byte_at_a_time_arrives_whole_with_its_sender(listener):
    """An event whose bytes arrive one at a time is put back together, and recorded with the component and thread
    that sent it."""
    sock = _component(listener)
    for byte in _role_changed(listener, listener.messages.LeadershipRole.Leader, epoch=7):
        sock.sendall(bytes([byte]))
    found = listener.wait_for(test_event_listener.leads(listener.messages, "sequencer_primary"), timeout=5.0)
    assert found is not None
    assert found.component == "sequencer_primary" and found.thread == "SequencerThread" and found.message.epoch == 7
    sock.close()


def test_events_joined_in_one_send_all_arrive_in_order(listener):
    """Three events sent together in one write are all recorded, in the order they were sent."""
    sock = _component(listener)
    roles = listener.messages.LeadershipRole
    sock.sendall(_role_changed(listener, roles.Follower, 1) + _role_changed(listener, roles.Leader, 2) + _role_changed(listener, roles.Follower, 3))
    assert listener.wait_for(lambda e: getattr(e.message, "epoch", 0) == 3, timeout=5.0) is not None
    assert [e.message.epoch for e in listener.events if isinstance(e.message, listener.messages.RoleChanged)] == [1, 2, 3]
    sock.close()


def test_mark_and_since_consider_only_later_events(listener):
    """A wait given the position mark() returned looks only at events recorded after that position, so an event that
    arrived before it is not found."""
    sock = _component(listener)
    sock.sendall(_role_changed(listener, listener.messages.LeadershipRole.Leader, 1))
    assert listener.wait_for(lambda e: True, timeout=5.0) is not None
    since = listener.mark()
    assert listener.wait_for(test_event_listener.leads(listener.messages), timeout=0.2, since=since) is None
    sock.close()


def test_an_introduction_is_kept_as_an_event_and_marks_where_the_present_process_began(listener):
    """The hello a component sends when it connects is recorded as an event. When the component connects again, as
    it does after being restarted, since_introduction gives the position of the second hello, so that events from
    before the restart can be left out; for a component never introduced it gives the start."""
    first = _component(listener)
    first.sendall(_role_changed(listener, listener.messages.LeadershipRole.Leader, 1))
    assert listener.wait_for(test_event_listener.leads(listener.messages, "sequencer_primary"), timeout=5.0) is not None
    assert listener.find(test_event_listener.introduced(listener.messages, "sequencer_primary")) is not None
    second = _component(listener)  # the component, started again
    second.sendall(_role_changed(listener, listener.messages.LeadershipRole.Follower, 2))
    assert listener.wait_for(test_event_listener.follows(listener.messages, "sequencer_primary"), timeout=5.0) is not None
    since = listener.since_introduction("sequencer_primary")
    assert listener.find(test_event_listener.leads(listener.messages, "sequencer_primary"), since=since) is None
    assert listener.find(test_event_listener.follows(listener.messages, "sequencer_primary"), since=since) is not None
    assert listener.since_introduction("nobody") == 0
    first.close()
    second.close()


def test_an_engine_order_outcome_arrives_decoded_with_its_sender(listener):
    """An OrderOutcome event from the matching engine is decoded from the engine's own event module, and is found
    only by a search that matches its order id, its outcome and whether it happened during catch up."""
    sock = _component(listener, "matching_engine")
    engine = listener.modules["matching_engine_test_events"]
    outcome = engine.OrderOutcome(comp_id="INJECT-TEST", cl_ord_id="ord-1", outcome=engine.OrderOutcomeKind.RefusedTooLong,
                                  during_catch_up=True, seq_no=42)
    sock.sendall(pdu_framing.encode_pdu(engine.OrderOutcome.MESSAGE_ID, 1, outcome.encode()))
    refused = test_event_listener.order_outcome(engine, "matching_engine", "ord-1", engine.OrderOutcomeKind.RefusedTooLong, during_catch_up=True)
    found = listener.wait_for(refused, timeout=5.0)
    assert found is not None and found.message.seq_no == 42 and found.message.comp_id == "INJECT-TEST"
    assert listener.find(test_event_listener.order_outcome(engine, None, "ord-1", during_catch_up=False)) is None
    assert listener.find(test_event_listener.order_outcome(engine, None, "ord-2")) is None
    sock.close()


def test_a_catch_up_stage_arrives_decoded_and_is_matched_by_its_stage(listener):
    """A CatchUp event from the matching engine is decoded with its counts, and is found only by a search for the
    stage it reports."""
    sock = _component(listener, "matching_engine")
    engine = listener.modules["matching_engine_test_events"]
    stage = engine.CatchUp(stage=engine.CatchUpStage.Completed, through_seq_no=40, records_applied=3, records_sent=3, reports_sent=1, book_size=9)
    sock.sendall(pdu_framing.encode_pdu(engine.CatchUp.MESSAGE_ID, 1, stage.encode()))
    completed = test_event_listener.catch_up(engine, "matching_engine", engine.CatchUpStage.Completed)
    found = listener.wait_for(completed, timeout=5.0)
    assert found is not None and found.message.records_sent == 3 and found.message.through_seq_no == 40
    assert listener.find(test_event_listener.catch_up(engine, "matching_engine", engine.CatchUpStage.Incomplete)) is None
    sock.close()


def test_a_message_is_matched_by_its_type_sender_and_fields(listener):
    """message_of finds an event by its message type, the component that sent it, and the values of chosen fields; an
    event of the right type but with a different field value is not found."""
    sock = _component(listener, "sequencer_primary")
    events = listener.messages
    agree = events.WalsAgree(owner="SequencerThread", instance=1, side=events.WalSide.Follower, through=12)
    sock.sendall(pdu_framing.encode_pdu(events.WalsAgree.MESSAGE_ID, 1, agree.encode()))
    full = listener.modules["sequencer_test_events"].HeldOrdersFull(first_unheld_seq_no=99)
    sock.sendall(pdu_framing.encode_pdu(listener.modules["sequencer_test_events"].HeldOrdersFull.MESSAGE_ID, 1, full.encode()))
    follower_agrees = test_event_listener.message_of(events.WalsAgree, "sequencer_primary", side=events.WalSide.Follower)
    assert listener.wait_for(follower_agrees, timeout=5.0) is not None
    assert listener.find(test_event_listener.message_of(events.WalsAgree, "sequencer_primary", side=events.WalSide.Leader)) is None
    assert listener.wait_for(test_event_listener.message_of(listener.modules["sequencer_test_events"].HeldOrdersFull, first_unheld_seq_no=99),
                             timeout=5.0) is not None
    sock.close()


def test_two_event_modules_defining_one_message_id_are_refused():
    """The listener refuses to start when two of the event modules it reads give the same message id to a message,
    because an event with that id could then not be decoded with certainty.

    The clash is made by copying the library's module under a second name, in the build tree's test directory.
    """
    (_PYTHON_DIR / "test_events_again.py").write_text((_PYTHON_DIR / "test_events.py").read_text())
    try:
        with pytest.raises(test_event_listener.TestEventFailure, match="defined by both test_events and test_events_again"):
            test_event_listener.TestEventListener(_PYTHON_DIR, module_names=("test_events", "test_events_again"))
    finally:
        (_PYTHON_DIR / "test_events_again.py").unlink()


def test_settling_a_component_with_no_connection_needs_no_checkpoint(listener):
    """Settling a component that has no connection succeeds at once, with no failure recorded, because there is
    nothing to wait for."""
    assert listener.settle("sequencer_primary", timeout=0.5)
    assert not listener.failures


def test_a_component_that_connected_while_the_test_was_not_reading_is_known_after_one_question(listener):
    """A component started again connects, introduces itself and sends an event while the test is doing something else. The first
    question the test then asks finds its connection open and its event read, so that a checkpoint is asked of it and nothing it
    sent is missed."""
    sock = _component(listener)
    try:
        sock.sendall(_role_changed(listener, listener.messages.LeadershipRole.Leader))
        time.sleep(0.2)
        assert listener.has_open_connection("sequencer_primary")
        assert listener.find(test_event_listener.leads(listener.messages, "sequencer_primary")) is not None
    finally:
        sock.close()


def test_a_message_id_that_is_not_a_test_event_fails_the_test(listener):
    """An event whose message id no event module defines makes the next wait fail, naming the id."""
    sock = _component(listener)
    sock.sendall(pdu_framing.encode_pdu(999, 1, b"\x00"))
    with pytest.raises(test_event_listener.TestEventFailure, match="999"):
        listener.wait_for(lambda e: False, timeout=2.0)
    sock.close()


def test_a_wrong_canary_fails_the_test(listener):
    """A PDU whose canary, the fixed value in its header, is wrong makes the next wait fail, saying so."""
    sock = _component(listener)
    frame = bytearray(_role_changed(listener, listener.messages.LeadershipRole.Leader))
    frame[16] ^= 0xFF
    sock.sendall(bytes(frame))
    with pytest.raises(test_event_listener.TestEventFailure, match="canary"):
        listener.wait_for(lambda e: False, timeout=2.0)
    sock.close()


def test_a_connection_closing_while_its_process_runs_on_fails_the_test():
    """A component closing its connection while its process is still running fails the test, once a short grace period
    has passed without the process ending, and the failure names the component."""
    short_grace = test_event_listener.TestEventListener(_PYTHON_DIR, close_grace=0.3)
    try:
        sock = _component(short_grace, "sequencer_secondary")  # this test's own process, which goes on running
        short_grace.mark()
        sock.close()
        assert short_grace.wait_for(lambda e: False, timeout=0.1) is None  # within the grace period: not yet a failure
        with pytest.raises(test_event_listener.TestEventFailure, match="sequencer_secondary.*still running"):
            short_grace.wait_for(lambda e: False, timeout=2.0)
    finally:
        short_grace.close()


def test_a_connection_closing_because_its_process_ended_is_expected():
    """A component closing its connection because its process has ended is expected, and is not a failure."""
    short_grace = test_event_listener.TestEventListener(_PYTHON_DIR, close_grace=0.3)
    with subprocess.Popen(["true"]) as finished:
        finished.wait()
    try:
        sock = _component(short_grace, "sequencer_secondary", process_id=finished.pid)
        short_grace.mark()
        sock.close()
        assert short_grace.wait_for(lambda e: False, timeout=1.0) is None
    finally:
        short_grace.close()


def test_a_process_that_has_ended_but_not_been_waited_for_is_not_running():
    """A process that has ended is not running, even before its parent has waited for it, while this process is."""
    with subprocess.Popen(["true"]) as zombie:
        deadline = time.monotonic() + 5.0
        while test_event_listener.process_is_running(zombie.pid) and time.monotonic() < deadline:
            time.sleep(0.01)
        assert not test_event_listener.process_is_running(zombie.pid)
        assert test_event_listener.process_is_running(os.getpid())


def _answer_checkpoints(sock, events, stop):
    """Plays a component's thread: answers each checkpoint request with its number."""
    reader = pdu_framing.PduReader()
    sock.settimeout(0.1)
    while not stop.is_set():
        try:
            data = sock.recv(4096)
        except socket.timeout:
            continue
        if not data:
            return
        for header, body in reader.feed(data):
            if header.pdu_id == events.TestCheckpointRequest.MESSAGE_ID:
                request, _ = events.TestCheckpointRequest.decode(body)
                reached = events.TestCheckpointReached(number=request.number)
                sock.sendall(pdu_framing.encode_pdu(events.TestCheckpointReached.MESSAGE_ID, 1, reached.encode()))


def test_a_checkpoint_is_reached_once_the_component_answers(listener):
    """A checkpoint succeeds once the component answers the checkpoint request with the request's number."""
    sock = _component(listener)
    listener.mark()
    stop = threading.Event()
    answering = threading.Thread(target=_answer_checkpoints, args=(sock, listener.messages, stop))
    answering.start()
    try:
        assert listener.checkpoint("sequencer_primary", timeout=5.0)
    finally:
        stop.set()
        answering.join()
        sock.close()


def test_a_checkpoint_not_answered_fails(listener):
    """A checkpoint the component does not answer fails after the whole timeout, and records that the component did
    not answer."""
    sock = _component(listener)
    listener.mark()
    started = time.monotonic()
    assert not listener.checkpoint("sequencer_primary", timeout=0.5)
    assert time.monotonic() - started >= 0.5
    assert "did not answer" in listener.failures[-1]
    sock.close()


def test_a_checkpoint_of_a_component_with_no_connection_fails(listener):
    """A checkpoint of a component with no connection fails, and records that there is no connection."""
    assert not listener.checkpoint("sequencer_primary", timeout=0.5)
    assert "no open test event connection" in listener.failures[-1]

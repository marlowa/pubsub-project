#!/usr/bin/env python3
# Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
# SPDX-License-Identifier: Apache-2.0
"""
check_tla_models.py -- Run the TLC model checker on each committed TLA+ configuration that finishes within minutes, and fail if any
gives a result other than the one the findings record.

The findings are docs/framework/tla/findings.md, for the framework's allocators, queues and hand-over, and
docs/availability/tla/findings.md, for the design that decides which instance of a pair leads. A configuration is expected either
to hold, with TLC visiting the number of distinct states the findings give, or to break one named property, because it leaves out a
rule to show that the rule is needed. The number of states is checked because a change to a specification can also make it reach
fewer states than it should, and every property then holds of what is left.

A configuration that has given the expected result is not run again until its specification, the configuration, the expected result or
tla2tools.jar changes. A file in the output directory records what it was run with.

Three things are checked elsewhere. scripts/tla_trace_pages.py reruns the counterexamples of the leadership design. The configurations
that take longer, from about twenty minutes to an hour, are run by hand; the findings give the checksum of the files each was run
with, and scripts/check_doc_claims.py fails when one of the files has changed since.

TLC is in tla2tools.jar, which is found from --jar, then the TLA2TOOLS_JAR environment variable, then
$THIRDPARTY_DIR/tla2tools-1.8.0/tla2tools.jar. It needs Java 11 or later.

Usage:
  scripts/check_tla_models.py --output-dir build/tla_models
  scripts/check_tla_models.py --output-dir build/tla_models --only PoolChain --again
"""

from __future__ import annotations

import argparse
import hashlib
import os
import re
import shutil
import subprocess
import sys
import tempfile
import time
from concurrent.futures import ThreadPoolExecutor
from dataclasses import dataclass
from pathlib import Path

from tla_tools import find_jar

_PROJECT_ROOT = Path(__file__).resolve().parent.parent
_FRAMEWORK = _PROJECT_ROOT / 'docs' / 'framework' / 'tla'
_AVAILABILITY = _PROJECT_ROOT / 'docs' / 'availability' / 'tla'
_TLC_TIMEOUT_SECONDS = 1800
_WORKERS = 8


class ModelError(Exception):
    """TLC did not give the result a configuration must give."""


@dataclass(frozen=True)
class Model:
    """One configuration, and the result it must give: either states, the distinct states TLC visits when every property holds, or
    broken, the property it must report broken."""
    config: str             # the configuration, without .cfg
    spec: str               # the specification, without .tla
    directory: Path
    states: int = 0
    broken: str = ''


# The longest first, so that the short ones fill in beside them.
MODELS = [
    Model('PoolChain', 'PoolChain', _FRAMEWORK, states=25_489_848),
    Model('PoolChainTwoNodes', 'PoolChain', _FRAMEWORK, states=16_538_971),
    Model('PoolFreeList', 'PoolFreeList', _FRAMEWORK, states=13_654_140),
    Model('EngineStallLiveHA', 'MajorityLeaseHA', _AVAILABILITY, states=1_380_685),
    Model('RingBuffer', 'RingBuffer', _FRAMEWORK, states=307_084),
    Model('SlabReclaim', 'SlabReclaim', _FRAMEWORK, states=1_140_536),
    Model('FollowerHandOver', 'FollowerHandOver', _FRAMEWORK, states=255_528),
    Model('QueueOfEmptySlabs', 'QueueOfEmptySlabs', _FRAMEWORK, states=170_289),
    Model('PoolFreeValidation', 'PoolFreeList', _FRAMEWORK, states=105_256),
    Model('RingBufferAdversaryWokenForNothing', 'RingBufferAdversary', _FRAMEWORK, states=262_797),
    Model('RingBufferAdversary', 'RingBufferAdversary', _FRAMEWORK, states=256_085),
    Model('RingBufferAdversaryWriterStops', 'RingBufferAdversary', _FRAMEWORK, states=29_151),
    Model('RingBufferAdversaryDamage', 'RingBufferAdversary', _FRAMEWORK, states=280_103),
    Model('RingBufferAdversaryDamageTakingTurns', 'RingBufferAdversary', _FRAMEWORK, states=360_348),
    Model('RingBufferSleep', 'RingBufferSleep', _FRAMEWORK, states=9_258),
    Model('RingBufferDamage', 'RingBufferDamage', _FRAMEWORK, states=134_189),
    Model('RingBufferDamageNoCheckAfterCopy', 'RingBufferDamage', _FRAMEWORK, states=73_338),
    Model('RingBufferReconnect', 'RingBufferReconnect', _FRAMEWORK, states=46_083),
    Model('RingBufferReconnectDamage', 'RingBufferReconnect', _FRAMEWORK, states=590_932),
    Model('RingBufferBothWays', 'RingBufferBothWays', _FRAMEWORK, states=836),
    Model('RingBufferSetUp', 'RingBufferSetUp', _FRAMEWORK, states=57_317),
    Model('RingBufferGiveUp', 'RingBufferGiveUp', _FRAMEWORK, states=1_001),
    Model('SlabReclaimBeforeBug0157', 'SlabReclaim', _FRAMEWORK, broken='NoUseAfterFree'),
    Model('QueueOfEmptySlabsNoKeepBack', 'QueueOfEmptySlabs', _FRAMEWORK, broken='NoUseAfterFree'),
    Model('PoolFreeListNoCounter', 'PoolFreeList', _FRAMEWORK, broken='FreeListSound'),
    Model('FollowerHandOverNoCompare', 'FollowerHandOver', _FRAMEWORK, broken='NothingMissedAtHandOver'),
    Model('PoolChainHandOutBeforeLink', 'PoolChain', _FRAMEWORK, broken='EveryNodeInTheChain'),
    Model('PoolChainPlainStore', 'PoolChain', _FRAMEWORK, broken='NoPoolLost'),
    Model('PoolChainBeyondNeed', 'PoolChain', _FRAMEWORK, broken='NoPoolBeyondNeed'),
    Model('RingBufferTwoWriteAtOnce', 'RingBuffer', _FRAMEWORK, broken='ReceivedInOrderAndWhole'),
    Model('RingBufferNoRoomCheck', 'RingBuffer', _FRAMEWORK, broken='ReceivedInOrderAndWhole'),
    Model('RingBufferMarkFirst', 'RingBuffer', _FRAMEWORK, broken='ReceivedInOrderAndWhole'),
    Model('RingBufferMarkWithoutPosition', 'RingBuffer', _FRAMEWORK, broken='ReceivedInOrderAndWhole'),
    Model('RingBufferMarksAmongMessages', 'RingBuffer', _FRAMEWORK, broken='ReceivedInOrderAndWhole'),
    Model('RingBufferStopAtClose', 'RingBuffer', _FRAMEWORK, broken='NothingCompleteLeftBehind'),
    Model('RingBufferSleepNoSecondLook', 'RingBufferSleep', _FRAMEWORK, broken='ReaderNeverForgotten'),
    Model('RingBufferSleepWritesSeenLate', 'RingBufferSleep', _FRAMEWORK, broken='ReaderNeverForgotten'),
    Model('RingBufferSleepCloseUnsignalled', 'RingBufferSleep', _FRAMEWORK, broken='DeathIsNoticed'),
    Model('RingBufferAdversaryNoSecondLook', 'RingBufferAdversary', _FRAMEWORK, broken='ReaderNeverForgotten'),
    Model('RingBufferAdversaryWritesSeenLate', 'RingBufferAdversary', _FRAMEWORK, broken='ReaderNeverForgotten'),
    Model('RingBufferAdversaryMarkSeenEarly', 'RingBufferAdversary', _FRAMEWORK, broken='NeverClosedForNothing'),
    Model('RingBufferAdversaryTwoWriteAtOnce', 'RingBufferAdversary', _FRAMEWORK, broken='InOrderAndWhole'),
    Model('RingBufferAdversaryDamageContentNotChecked', 'RingBufferAdversary', _FRAMEWORK, broken='InOrderAndWhole'),
    Model('RingBufferAdversaryDamageNoHeaderCheck', 'RingBufferAdversary', _FRAMEWORK, broken='InOrderAndWhole'),
    Model('RingBufferAdversaryDamageOwnPositionNotChecked', 'RingBufferAdversary', _FRAMEWORK, broken='EveryMessageTaken'),
    Model('RingBufferAdversaryDamageNoTimeLimit', 'RingBufferAdversary', _FRAMEWORK, broken='EveryMessageTaken'),
    Model('RingBufferAdversaryDamageNeverWakesByItself', 'RingBufferAdversary', _FRAMEWORK, broken='EveryMessageTaken'),
    Model('RingBufferReconnectShareWhenTold', 'RingBufferReconnect', _FRAMEWORK, broken='NeverUsedAfterRelease'),
    Model('RingBufferReconnectReleaseAtClose', 'RingBufferReconnect', _FRAMEWORK, broken='NeverUsedAfterRelease'),
    Model('RingBufferReconnectDamageSteppedOver', 'RingBufferReconnect', _FRAMEWORK, broken='EachRecordOnceInOrder'),
    Model('RingBufferReconnectSameMemory', 'RingBufferReconnect', _FRAMEWORK, broken='EachRecordOnceInOrder'),
    Model('RingBufferReconnectReadsBoth', 'RingBufferReconnect', _FRAMEWORK, broken='EachRecordOnceInOrder'),
    Model('RingBufferDamageNoHeaderCheck', 'RingBufferDamage', _FRAMEWORK, broken='EveryMessageNextAndWhole'),
    Model('RingBufferDamageContentNotChecked', 'RingBufferDamage', _FRAMEWORK, broken='EveryMessageNextAndWhole'),
    Model('RingBufferDamagePositionShared', 'RingBufferDamage', _FRAMEWORK, broken='EveryMessageNextAndWhole'),
    Model('RingBufferSetUpOffersTooSoon', 'RingBufferSetUp', _FRAMEWORK, broken='NoRefusalAfterARestart'),
    Model('RingBufferSetUpOwnAnswerOnly', 'RingBufferSetUp', _FRAMEWORK, broken='BothSettleOnTheSame'),
    Model('RingBufferSetUpNoTimeLimit', 'RingBufferSetUp', _FRAMEWORK, broken='NeverLeftWaiting'),
    Model('RingBufferSetUpKeepsMemory', 'RingBufferSetUp', _FRAMEWORK, broken='NoMemoryLeftOver'),
    Model('RingBufferSetUpStopsAtClose', 'RingBufferSetUp', _FRAMEWORK, broken='NothingSentIsLeftBehind'),
    Model('RingBufferGiveUpOnlyFinderCounts', 'RingBufferGiveUp', _FRAMEWORK, broken='NeverFailsMoreThanTheLimit'),
    Model('RingBufferGiveUpCountsTwice', 'RingBufferGiveUp', _FRAMEWORK, broken='OnlyGivesUpAtTheLimit'),
    Model('RingBufferGiveUpConnectsTooSoon', 'RingBufferGiveUp', _FRAMEWORK, broken='NeverFailsMoreThanTheLimit'),
    Model('RingBufferGiveUpRemembersAfterRestart', 'RingBufferGiveUp', _FRAMEWORK, broken='OnlyGivesUpAtTheLimit'),
    Model('RingBufferBothWaysSequencerWaits', 'RingBufferBothWays', _FRAMEWORK, broken='NeverStopsForEver'),
    Model('RingBufferBothWaysTooSmall', 'RingBufferBothWays', _FRAMEWORK, broken='ReportsAlwaysHaveRoom'),
    # The limit of the design, not a fault: two overwritten values can hide that a message is missing, though never pass off a wrong one.
    Model('RingBufferDamageTwice', 'RingBufferDamage', _FRAMEWORK, broken='NeverStopsUnnoticed'),
    Model('RingBufferDamageOwnPositionNotChecked', 'RingBufferDamage', _FRAMEWORK, broken='NeverStopsUnnoticed'),
    Model('RingBufferDamageNoTimeLimit', 'RingBufferDamage', _FRAMEWORK, broken='NeverStopsUnnoticed'),
]


def check_result(model: Model, return_code: int, output: str) -> str:
    """What TLC found, in words, when it is what the model must give. Raises ModelError, saying what it found instead, when it is not."""
    violated = re.search(r'^Error: (?:Invariant|Temporal property) (\w+) (?:is|was) violated', output, re.MULTILINE)
    if model.broken:
        if violated is not None and violated.group(1) == model.broken:
            return f'breaks {model.broken}, as it must'
        found = f'{violated.group(1)} broken' if violated is not None else 'no violation'
        raise ModelError(f'{model.config}: TLC was to report {model.broken} broken, and reported {found} (exit code {return_code})')
    if violated is not None:
        raise ModelError(f'{model.config}: every property was to hold, and TLC reports {violated.group(1)} broken')
    if return_code != 0 or 'Model checking completed. No error has been found.' not in output:
        tail = '\n'.join(output.strip().splitlines()[-15:])
        raise ModelError(f'{model.config}: TLC did not complete (exit code {return_code}). The end of its output was:\n{tail}')
    counts = re.findall(r'([\d,]+) distinct states found, 0 states left on queue', output)
    states = int(counts[-1].replace(',', '')) if counts else 0
    if states != model.states:
        raise ModelError(f'{model.config}: every property holds, but over {states:,} distinct states where the findings give {model.states:,}. The '
                         'specification has changed what it covers: see that it is meant to, then correct the findings and this script')
    return f'holds over {states:,} distinct states'


def run_tlc(java: str, jar: Path, model: Model) -> tuple[int, str]:
    """Runs TLC on the model in a scratch directory under the project's tmp/, and returns its exit code and everything it printed."""
    scratch_root = _PROJECT_ROOT / 'tmp'
    scratch_root.mkdir(exist_ok=True)
    with tempfile.TemporaryDirectory(prefix='tla_model_', dir=scratch_root) as scratch:
        work_dir = Path(scratch)
        shutil.copy(model.directory / f'{model.spec}.tla', work_dir)
        shutil.copy(model.directory / f'{model.config}.cfg', work_dir)
        # java.io.tmpdir: TLC unpacks its standard modules into a new directory under Java's temporary directory on every run, and
        # that is /tmp unless it is set.
        command = [java, '-Xmx3g', '-XX:+UseParallelGC', f'-Djava.io.tmpdir={work_dir}', '-cp', str(jar), 'tlc2.TLC', '-deadlock',
                   '-workers', str(min(_WORKERS, os.cpu_count() or 1)), '-metadir', str(work_dir / 'states'),
                   '-config', f'{model.config}.cfg', f'{model.spec}.tla']
        try:
            result = subprocess.run(command, cwd=work_dir, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True,
                                    timeout=_TLC_TIMEOUT_SECONDS, check=False)
        except subprocess.TimeoutExpired as expired:
            raise ModelError(f'{model.config}: TLC had not finished after {_TLC_TIMEOUT_SECONDS} seconds') from expired
    return result.returncode, result.stdout


def fingerprint(model: Model, jar: Path) -> str:
    """A checksum of everything the model's result depends on: the specification, the configuration, tla2tools.jar and the expected result."""
    digest = hashlib.sha256(f'{model.states} {model.broken}'.encode())
    for path in (model.directory / f'{model.spec}.tla', model.directory / f'{model.config}.cfg', jar):
        digest.update(hashlib.sha256(path.read_bytes()).digest())
    return digest.hexdigest()


def check_model(java: str, jar: Path, model: Model, output_dir: Path, again: bool) -> str:
    """Checks one model, unless it has already passed with the same files, and returns the line to print. Raises ModelError if it fails."""
    record = output_dir / f'{model.config}.passed'
    wanted = fingerprint(model, jar)
    if not again and record.is_file() and record.read_text(encoding='utf-8').strip() == wanted:
        return f'{model.config}: unchanged since it last passed'
    started = time.monotonic()
    found = check_result(model, *run_tlc(java, jar, model))
    record.write_text(wanted + '\n', encoding='utf-8')
    return f'{model.config}: {found} ({time.monotonic() - started:.0f}s)'


def main() -> int:
    """Checks every model, several at a time, and returns 0 when each gave the result it must, otherwise 1."""
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[1], formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--output-dir', required=True, type=Path, help='where to keep the record of what has passed')
    parser.add_argument('--jar', help='path to tla2tools.jar')
    parser.add_argument('--java', default='java', help='Java executable (default: %(default)s)')
    parser.add_argument('--only', metavar='CONFIG', action='append', choices=[model.config for model in MODELS],
                        help='check this configuration only; may be given more than once')
    parser.add_argument('--again', action='store_true', help='run every check, whether or not it has already passed with the same files')
    arguments = parser.parse_args()
    try:
        jar = find_jar(arguments.jar)
    except FileNotFoundError as error:
        print(f'check_tla_models.py: {error}', file=sys.stderr)
        return 1
    arguments.output_dir.mkdir(parents=True, exist_ok=True)
    chosen = [model for model in MODELS if not arguments.only or model.config in arguments.only]
    failures = 0
    with ThreadPoolExecutor(max_workers=max(1, (os.cpu_count() or 1) // _WORKERS)) as pool:
        checks = [pool.submit(check_model, arguments.java, jar, model, arguments.output_dir, arguments.again) for model in chosen]
        for check in checks:
            try:
                print(check.result(), flush=True)
            except (ModelError, OSError) as error:
                failures += 1
                print(f'FAILED: {error}', file=sys.stderr, flush=True)
    print(f'{len(chosen) - failures} of {len(chosen)} TLA+ configurations gave the result the findings record')
    return 1 if failures else 0


if __name__ == '__main__':
    sys.exit(main())

#!/usr/bin/env python3
# Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
# SPDX-License-Identifier: Apache-2.0

"""
check_shared_memory_failures.py -- Refuse the table of failures of shared memory if any combination has no answer.

docs/framework/shared_memory_failures.toml lists the things that can fail, the ways each can fail, and what the threads may be doing at the
time. This takes every combination, and fails if one has no answer or two, if a value in the shared memory is not listed, if a test or a
model that is named does not exist, or if a combination of a finished stage has only a plan.

It cannot tell that something is missing from the lists of ways and situations, nor that a test shows what the answer says.

Usage, from any directory:
  scripts/check_shared_memory_failures.py
"""

import argparse
import re
import sys
from itertools import product
from pathlib import Path

import tomllib

_PROJECT_ROOT = Path(__file__).resolve().parent.parent
_TABLE = _PROJECT_ROOT / 'docs' / 'framework' / 'shared_memory_failures.toml'
_LIBRARY = _PROJECT_ROOT / 'libraries' / 'pubsub_itc_fw'
_HEADERS = ('SharedRingBufferSenderPart.hpp', 'SharedRingBufferReaderPart.hpp')
_MEMBER = re.compile(r'^\s*(?:alignas\([^)]*\)\s*)?std::(?:array<\s*std::)?atomic<\w+>(?:\s*,\s*\w+>)?\s+(\w+)\s*(?:\{[^}]*\})?;', re.MULTILINE)
_ARRAY = re.compile(r'\]\]\s*std::atomic<\w+>\*\s+(\w+)\(')
_TEST = re.compile(r'^TEST(?:_[FP])?\(\s*(\w+),\s*(\w+)\s*\)', re.MULTILINE)
_ANSWER_KEYS = {'things', 'ways', 'situations', 'must_happen', 'tests', 'models', 'stage', 'planned', 'cannot_happen'}


def values_in_the_headers(texts: list[str]) -> set[str]:
    """The names of the atomic values, and of the functions that give the arrays of them."""
    return {name for text in texts for pattern in (_MEMBER, _ARRAY) for name in pattern.findall(text)}


def problems_with_values(table: dict, values: set[str]) -> list[str]:
    """Values in the memory that the table does not list, and the other way round."""
    listed = {name.split(':')[0] for name, kind in table['things'].items() if kind == 'value'}
    return ([f'{name} is in the shared memory and not in the table' for name in sorted(values - listed)]
            + [f'{name} is in the table and not in the shared memory' for name in sorted(listed - values)])


def problems_with_answer(answer: dict, where: str, stages_finished: int, tests: set[str], models: set[str]) -> list[str]:
    """What is wrong with one answer by itself."""
    problems = [f'{where}: unknown key {key}' for key in sorted(set(answer) - _ANSWER_KEYS)]
    shown = bool(answer.get('tests')) or bool(answer.get('models'))
    forms = [shown, 'stage' in answer or 'planned' in answer, 'cannot_happen' in answer]
    if sum(forms) != 1:
        problems.append(f'{where}: must have exactly one of tests or models, a stage with a plan, and cannot_happen')
    if 'cannot_happen' not in answer and not answer.get('must_happen'):
        problems.append(f'{where}: does not say what must happen')
    if 'cannot_happen' in answer and not answer['cannot_happen']:
        problems.append(f'{where}: does not say why it cannot happen')
    if shown and not answer.get('tests'):
        problems.append(f'{where}: names a model and no test, and a model does not check the code')
    if forms[1]:
        if not answer.get('stage') or not answer.get('planned'):
            problems.append(f'{where}: a plan needs both stage and planned')
        elif answer['stage'] <= stages_finished:
            problems.append(f'{where}: stage {answer["stage"]} is finished, and this has only a plan')
    problems += [f'{where}: there is no test {name}' for name in answer.get('tests', []) if name not in tests]
    problems += [f'{where}: check_tla_models.py runs no model {name}' for name in answer.get('models', []) if name not in models]
    return problems


def names_chosen(answer: dict, where: str, known: dict[str, set[str]]) -> tuple[dict[str, set[str]], list[str]]:
    """The things, ways and situations an answer is for, and what is wrong with the names it gives."""
    chosen = {key: names if answer.get(key) == 'every' else set(answer.get(key, [])) for key, names in known.items()}
    problems = [f'{where}: there is no {name} among the {key}' for key, names in known.items() for name in sorted(chosen[key] - names)]
    return chosen, problems


def problems_with_table(table: dict, tests: set[str], models: set[str]) -> list[str]:
    """Combinations with no answer or more than one, and answers that are wrong by themselves."""
    things, kinds = table['things'], table['kinds']
    problems = [f'{name}: there is no kind {kind}' for name, kind in things.items() if kind not in kinds]
    if problems:
        return problems
    wanted = {combination for thing, kind in things.items() for combination in product([thing], kinds[kind], table['situations'])}
    known = {'things': set(things), 'ways': set().union(*kinds.values()), 'situations': set(table['situations'])}
    answered: dict[tuple[str, str, str], str] = {}
    for number, answer in enumerate(table['answer'], 1):
        where = f'answer {number}'
        chosen, wrong_names = names_chosen(answer, where, known)
        problems += wrong_names + problems_with_answer(answer, where, table['stages_finished'], tests, models)
        for combination in wanted & set(product(*chosen.values())):
            if combination in answered:
                problems.append(f'{", ".join(combination)}: both {answered[combination]} and {where}')
            answered[combination] = where
    return problems + [f'{", ".join(combination)}: no answer' for combination in sorted(wanted - set(answered))]


def main() -> int:
    """Checks the table, prints what is wrong, and returns the exit status."""
    argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter).parse_args()
    table = tomllib.loads(_TABLE.read_text(encoding='utf-8'))
    include = _LIBRARY / 'include' / 'pubsub_itc_fw'
    values = values_in_the_headers([(include / name).read_text(encoding='utf-8') for name in _HEADERS])
    tests = {f'{suite}.{name}' for path in sorted((_LIBRARY / 'tests').glob('SharedRingBuffer*.cpp'))
             for suite, name in _TEST.findall(path.read_text(encoding='utf-8')) if not name.startswith('DISABLED_')}
    models = set(re.findall(r"Model\('(\w+)'", (_PROJECT_ROOT / 'scripts' / 'check_tla_models.py').read_text(encoding='utf-8')))
    problems = problems_with_values(table, values) + problems_with_table(table, tests, models)
    if problems:
        print(f'{_TABLE.name}: {len(problems)} problem(s)', file=sys.stderr)
        for problem in problems:
            print(f'  {problem}', file=sys.stderr)
        return 1
    combinations = sum(len(table['kinds'][kind]) for kind in table['things'].values()) * len(table['situations'])
    planned = sum(1 for answer in table['answer'] if 'stage' in answer)
    print(f'{_TABLE.name}: every one of {combinations} combinations has one answer ({planned} of {len(table["answer"])} answers are plans for a later stage)')
    return 0


if __name__ == '__main__':
    sys.exit(main())

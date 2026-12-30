# Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
# SPDX-License-Identifier: Apache-2.0

"""Tests of check_shared_memory_failures.py: each way in which the table can be wrong is refused."""

import copy

import check_shared_memory_failures as checker

TESTS = {'Suite.Test'}
MODELS = {'Model'}
TABLE = {
    'stages_finished': 1,
    'situations': {'awake': '', 'asleep': ''},
    'kinds': {'value': ['wrong', 'hostile'], 'event': ['happens']},
    'things': {'mark': 'value', 'loss': 'event'},
    'answer': [
        {'things': ['mark'], 'ways': 'every', 'situations': 'every', 'must_happen': 'refused', 'tests': ['Suite.Test'], 'models': ['Model']},
        {'things': ['loss'], 'ways': 'every', 'situations': ['awake'], 'must_happen': 'noticed', 'stage': 2, 'planned': 'a test'},
        {'things': ['loss'], 'ways': 'every', 'situations': ['asleep'], 'cannot_happen': 'a reason'},
    ],
}


def problems(change=None) -> list[str]:
    """What is found wrong after the change has been made to a copy of the table."""
    table = copy.deepcopy(TABLE)
    if change is not None:
        change(table)
    return checker.problems_with_table(table, TESTS, MODELS)


def test_a_table_with_one_answer_for_every_combination_is_accepted():
    """The table the other tests change has nothing wrong with it."""
    assert problems() == []


def test_a_combination_without_an_answer_is_refused():
    """Taking an answer away leaves its combination without one."""
    assert problems(lambda table: table['answer'].pop()) == ['loss, happens, asleep: no answer']


def test_a_new_situation_needs_answers():
    """Adding to a list asks for an answer to each new combination."""
    found = problems(lambda table: table['situations'].update(closing=''))
    assert found == ['loss, happens, closing: no answer']


def test_a_combination_with_two_answers_is_refused():
    """Two answers could contradict one another."""
    found = problems(lambda table: table['answer'][1].update(situations='every'))
    assert found == ['loss, happens, asleep: both answer 2 and answer 3']


def test_a_plan_for_a_finished_stage_is_refused():
    """When a stage is finished, its plans must have become tests."""
    assert problems(lambda table: table.update(stages_finished=2)) == ['answer 2: stage 2 is finished, and this has only a plan']


def test_a_test_or_model_that_does_not_exist_is_refused():
    """A test that is renamed or removed no longer shows anything."""
    found = problems(lambda table: table['answer'][0].update(tests=['Suite.Gone'], models=['Gone']))
    assert found == ['answer 1: there is no test Suite.Gone', 'answer 1: check_tla_models.py runs no model Gone']


def test_a_model_alone_is_not_enough():
    """A model checks the design, and the code needs a test."""
    assert problems(lambda table: table['answer'][0].pop('tests')) == ['answer 1: names a model and no test, and a model does not check the code']


def test_a_name_that_is_in_no_list_is_refused():
    """A misspelt name would answer for nothing."""
    assert problems(lambda table: table['answer'][0].update(things=['mark', 'flag'])) == ['answer 1: there is no flag among the things']


def test_an_answer_must_say_what_must_happen():
    """A test is named to show that something happens, so it has to be said."""
    assert problems(lambda table: table['answer'][0].pop('must_happen')) == ['answer 1: does not say what must happen']


def test_every_value_in_the_headers_is_found():
    """Each way in which the headers declare a shared value is recognised."""
    header = '''
        [[nodiscard]] std::atomic<int64_t>* marks() {
        std::atomic<int64_t> version{current};
        std::atomic<int64_t> made;
        alignas(64) std::atomic<bool> sleeps{false};
        alignas(slot_bytes) std::array<std::atomic<bool>, most_writers> waits{};
    '''
    assert checker.values_in_the_headers([header]) == {'marks', 'version', 'made', 'sleeps', 'waits'}


def test_a_value_the_table_does_not_list_is_refused():
    """The table and the memory must have the same values."""
    assert checker.problems_with_values(TABLE, {'mark', 'flag'}) == ['flag is in the shared memory and not in the table']
    assert checker.problems_with_values(TABLE, set()) == ['mark is in the table and not in the shared memory']

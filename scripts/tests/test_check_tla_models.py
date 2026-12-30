# Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
# SPDX-License-Identifier: Apache-2.0
"""Tests of check_tla_models.py: what it makes of each thing TLC can report, and when it runs a check again."""
from pathlib import Path

import pytest

import check_tla_models
from check_tla_models import Model, ModelError, check_model, check_result

_HOLDS = Model('Holds', 'Example', Path('.'), states=1234)
_BREAKS = Model('Breaks', 'Example', Path('.'), broken='NothingLost')
_CLEAN = 'Model checking completed. No error has been found.\n5000 states generated, 1,234 distinct states found, 0 states left on queue.\n'
_VIOLATED = 'Error: Invariant NothingLost is violated.\nError: The behavior up to this point is:\n'


def test_the_result_each_model_must_give_is_accepted():
    """A model that must hold holds over the states expected, and one that must break a property breaks that one."""
    assert '1,234' in check_result(_HOLDS, 0, _CLEAN)
    assert 'NothingLost' in check_result(_BREAKS, 12, _VIOLATED)


@pytest.mark.parametrize('model, return_code, output, said', [
    (_HOLDS, 12, _VIOLATED, 'every property was to hold'),
    (_HOLDS, 0, _CLEAN.replace('1,234', '12'), 'the findings give 1,234'),
    (_HOLDS, 1, 'Error: Java ran out of memory.', 'did not complete'),
    (_HOLDS, 0, '', 'did not complete'),
    (_BREAKS, 0, _CLEAN, 'no violation'),
    (_BREAKS, 12, _VIOLATED.replace('NothingLost', 'TypeOK'), 'TypeOK broken'),
    (_BREAKS, 1, 'Error: Java ran out of memory.', 'no violation'),
])
def test_any_other_result_is_a_failure(model, return_code, output, said):
    """Each other result is refused, saying what was found."""
    with pytest.raises(ModelError, match=said):
        check_result(model, return_code, output)


def test_a_check_is_repeated_only_when_something_it_depends_on_changes(tmp_path, monkeypatch):
    """A model that has passed is not run again until its specification, its configuration or the jar changes, and a failure is not recorded."""
    model = Model('Holds', 'Example', tmp_path, states=1234)
    files = [tmp_path / name for name in ('Example.tla', 'Holds.cfg', 'tla2tools.jar')]
    for path in files:
        path.write_text('first', encoding='utf-8')
    jar = files[2]
    output = _CLEAN
    runs = []

    def run(_java, _jar, ran):
        runs.append(ran.config)
        return 0, output

    monkeypatch.setattr(check_tla_models, 'run_tlc', run)
    check_model('java', jar, model, tmp_path, False)
    assert 'unchanged' in check_model('java', jar, model, tmp_path, False)
    assert len(runs) == 1
    check_model('java', jar, model, tmp_path, True)
    assert len(runs) == 2
    for number, path in enumerate(files):
        path.write_text('second', encoding='utf-8')
        check_model('java', jar, model, tmp_path, False)
        assert len(runs) == 3 + number
    output = ''
    files[0].write_text('third', encoding='utf-8')
    for _ in range(2):
        with pytest.raises(ModelError):
            check_model('java', jar, model, tmp_path, False)
    assert len(runs) == 7


def test_every_model_names_files_that_exist_and_one_result():
    """Each entry's specification and configuration are committed, and it expects one result, not both or neither."""
    for model in check_tla_models.MODELS:
        assert (model.directory / f'{model.spec}.tla').is_file()
        assert (model.directory / f'{model.config}.cfg').is_file()
        assert bool(model.states) != bool(model.broken)


def test_every_framework_configuration_is_checked():
    """A configuration added for the framework is checked by the build, or this says that it is missing."""
    framework = Path(__file__).resolve().parent.parent.parent / 'docs' / 'framework' / 'tla'
    assert {path.stem for path in framework.glob('*.cfg')} <= {model.config for model in check_tla_models.MODELS}

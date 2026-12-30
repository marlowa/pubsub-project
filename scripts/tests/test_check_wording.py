# Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
# SPDX-License-Identifier: Apache-2.0

"""Tests of check_wording.py, which refuses documents that use wording already corrected."""

import pytest

import check_wording

_LIST = """
[[wording]]
pattern = '\\bcells?\\b'
instead = "slot"
reason = "slot is the usual word"

[[wording]]
pattern = '\\bMEs?\\b'
match_case = true
instead = "matching engine"
reason = "it reads as the word me"
allowed_in = ["glossary.md"]
"""


@pytest.fixture(name='wordings')
def fixture_wordings(tmp_path):
    """The entries of a small list."""
    path = tmp_path / 'list.toml'
    path.write_text(_LIST, encoding='utf-8')
    return check_wording.read_list(path)


def test_a_word_on_the_list_is_refused_with_its_line_and_what_to_write(wordings):
    """The fault names the document, the line, the word and the replacement."""
    faults = check_wording.faults_in('a.md', 'First.\nTwo Cells are free.\n', wordings)
    assert len(faults) == 1
    assert faults[0].startswith('a.md:2: "Cells" -- write: slot')


def test_letter_case_counts_only_where_the_entry_says_so(wordings):
    """ME is refused and me is not."""
    assert len(check_wording.faults_in('a.md', 'the ME told me', wordings)) == 1


def test_an_entry_does_not_apply_where_the_word_is_allowed(wordings):
    """allowed_in takes the document out."""
    assert not check_wording.faults_in('glossary.md', 'the ME', wordings)


@pytest.mark.parametrize('text', [
    '```\na cell\n```\n',
    'the `cell` variable', 'it said `a\ncell here` then', '[here](cell.md)', '\\begin{verbatim}\ncell\n\\end{verbatim}\n', '\\texttt{cell}',
])
def test_code_and_link_targets_are_not_looked_at(wordings, text):
    """They hold what something is really called."""
    assert not check_wording.faults_in('a.md', text, wordings)


def test_prose_after_a_code_block_is_looked_at(wordings):
    """The end of the block is noticed."""
    assert len(check_wording.faults_in('a.md', '```\ncell\n```\na cell\n', wordings)) == 1


@pytest.mark.parametrize('text', ['', '[[wording]]\npattern = "a"\ninstead = "b"\n', '[[wording]]\npattern = "a"\ninstead = "b"\nreason = "c"\nonlyin = []\n'])
def test_a_list_that_is_empty_or_mistaken_is_refused(tmp_path, text):
    """A mistake in the list must not turn an entry off."""
    path = tmp_path / 'list.toml'
    path.write_text(text, encoding='utf-8')
    with pytest.raises(ValueError):
        check_wording.read_list(path)

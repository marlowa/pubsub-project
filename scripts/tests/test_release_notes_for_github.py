# Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
# SPDX-License-Identifier: Apache-2.0
"""Tests for release_notes_for_github.py, which makes the relative links in a release's notes into full addresses of the
files at the release's tag, so that they work on the GitHub release page."""

import json

import release_notes_for_github

REPOSITORY = "https://github.com/owner/name"
NOTES_DIRECTORY = "docs/history/releases"


def rewrite(notes: str, existing: set[str] | None = None) -> tuple[str, list[str]]:
    """The notes @p notes rewritten for tag v1.2.3, as if only the files in @p existing were in the repository at the
    tag; every file exists when @p existing is not given."""
    def exists(tag: str, path: str) -> bool:
        assert tag == "v1.2.3"
        return existing is None or path in existing
    return release_notes_for_github.rewrite_links(notes, NOTES_DIRECTORY, "v1.2.3", REPOSITORY, exists=exists)


def test_a_relative_link_becomes_the_address_of_the_file_at_the_tag():
    """A link relative to the notes file names the same file, at the release's tag, by its full address."""
    text, faults = rewrite("[Project status](../../project_status.md) says what works.")
    assert not faults
    assert text == "[Project status](https://github.com/owner/name/blob/v1.2.3/docs/project_status.md) says what works."


def test_a_link_to_a_part_of_a_file_keeps_the_part():
    """The part of the file after # is kept on the end of the full address."""
    text, faults = rewrite("([BUG-0048](../../bug_list.md#bug_0048))")
    assert not faults
    assert text == "([BUG-0048](https://github.com/owner/name/blob/v1.2.3/docs/bug_list.md#bug_0048))"


def test_full_addresses_and_links_within_the_notes_are_left_alone():
    """A full address, a link to a part of the notes themselves and a mail address are not changed."""
    notes = "[a](https://example.org/page) [b](#bug_0048) [c](mailto:someone@example.org)"
    assert rewrite(notes) == (notes, [])


def test_a_title_after_the_target_is_kept():
    """A title in quotes after the link's target stays where it is."""
    text, faults = rewrite('[plan](../../design_principles.md "The plan")')
    assert not faults
    assert text == '[plan](https://github.com/owner/name/blob/v1.2.3/docs/design_principles.md "The plan")'


def test_a_link_to_a_file_missing_at_the_tag_is_reported_and_not_rewritten():
    """A link to a file the tag does not hold is reported, and the link is left as it was."""
    notes = "[gone](../../no_such_file.txt) and [kept](../../bug_list.md)"
    text, faults = rewrite(notes, existing={"docs/bug_list.md"})
    assert faults == ["../../no_such_file.txt: docs/no_such_file.txt does not exist at v1.2.3"]
    assert "[gone](../../no_such_file.txt)" in text


def test_a_link_that_leads_outside_the_repository_is_reported():
    """A link that climbs above the top of the repository is reported."""
    _, faults = rewrite("[out](../../../../elsewhere.md)")
    assert faults == ["../../../../elsewhere.md: leads outside the repository"]


COMMIT = "0123456789abcdef0123456789abcdef01234567"
STAGES = ["git-clean", "build-local", "tsan", "ha"]


def record(commit: str = COMMIT, stages: list[str] | None = None) -> str:
    """The text of a release check's record of commit @p commit that lists the stages @p stages, all of STAGES if not
    given."""
    names = STAGES if stages is None else stages
    return json.dumps({"commit": commit, "checked_at": "2026-12-24T17:00:00+00:00",
                       "stages": [{"name": name, "seconds": 1.0} for name in names]})


def test_a_commit_without_a_record_of_a_full_release_check_is_refused():
    """With no record of a release check of the tagged commit, nothing may be written, and the reason names the commit."""
    faults = release_notes_for_github.release_check_faults(None, COMMIT, STAGES)
    assert len(faults) == 1
    assert COMMIT in faults[0] and "release_check.py" in faults[0]


def test_a_record_that_lists_every_stage_of_the_commit_is_accepted():
    """A record of the tagged commit that lists every stage of the release check lets the notes be written."""
    assert not release_notes_for_github.release_check_faults(record(), COMMIT, STAGES)


def test_a_record_without_the_thread_sanitizer_stage_is_refused():
    """A release check that left out a stage, here the race check, does not count, and the fault names the stage."""
    faults = release_notes_for_github.release_check_faults(record(stages=["git-clean", "build-local", "ha"]), COMMIT, STAGES)
    assert len(faults) == 1
    assert "tsan" in faults[0]


def test_a_record_of_another_commit_is_refused():
    """A record whose text names a different commit does not show that the tagged commit was checked."""
    faults = release_notes_for_github.release_check_faults(record(commit="f" * 40), COMMIT, STAGES)
    assert len(faults) == 1
    assert "f" * 40 in faults[0]


def test_a_record_that_cannot_be_read_is_refused():
    """A damaged record is reported as one that cannot be read, not taken as a pass."""
    faults = release_notes_for_github.release_check_faults("{not json", COMMIT, STAGES)
    assert len(faults) == 1
    assert "cannot be read" in faults[0]

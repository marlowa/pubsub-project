#!/usr/bin/env python3
# Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
# SPDX-License-Identifier: Apache-2.0
"""
release_notes_for_github.py -- writes a copy of a release's notes whose links work on the GitHub release page.

A release's notes are kept in the repository as docs/history/releases/v<version>.md. Their links are written relative to
that file, so that they work when the file is read in the repository: ../../project_status.md is docs/project_status.md.
The text of a GitHub release is not a file in the repository. GitHub reads a relative link there as relative to the
release's own page, https://github.com/<owner>/<repository>/releases/tag/v<version>, so every such link leads to a page
that does not exist.

This script writes a copy of the notes in which each relative link is a full address of the file it names, as the file
is at the release's tag: ../../project_status.md becomes
https://github.com/<owner>/<repository>/blob/v<version>/docs/project_status.md. A link to a part of a file keeps its
part (#bug_0048). Links that are already full addresses, and links to a part of the notes themselves, are left alone.
Each file a link names must exist at the tag, or the script writes nothing and says which links are wrong.

The copy is what is pasted into the release's description, or given to gh release create or gh release edit with
--notes-file. The notes in the repository are not changed.

Before it writes anything, the script checks that every stage of scripts/release_check.py has passed on the commit the
tag names, in one run or several: the release check writes a record for that commit once they have, and without the
record the script stops and says why. So a release cannot be made from a commit that was not fully checked. In particular, the
ThreadSanitizer stage, the race check, cannot be forgotten.
"""

from __future__ import annotations

import argparse
import json
import posixpath
import re
import subprocess
import sys
from pathlib import Path

import release_check

PROJECT_ROOT = Path(__file__).resolve().parent.parent

# An inline Markdown link or image: the text in square brackets, then the target in round brackets. The target may be
# followed by a title in quotes, which is kept as it is.
_LINK = re.compile(r"(\]\()([^)\s]+)((?:\s+\"[^\"]*\")?\))")

# A target that is already a full address, or a link to a part of the notes themselves, is not rewritten.
_NOT_RELATIVE = re.compile(r"^(?:[a-zA-Z][a-zA-Z0-9+.-]*:|#|/)")


def repository_address() -> str:
    """The address of the repository on GitHub, read from the origin remote, written as https://github.com/<owner>/<repository>
    whether the remote is reached over HTTPS or SSH."""
    remote = subprocess.run(["git", "remote", "get-url", "origin"], cwd=PROJECT_ROOT, check=True, capture_output=True,
                            text=True).stdout.strip()
    match = re.match(r"^(?:https://github\.com/|git@github\.com:)(.+?)(?:\.git)?$", remote)
    if not match:
        sys.exit(f"error: the origin remote, {remote}, is not a GitHub repository; give --repository")
    return f"https://github.com/{match.group(1)}"


def exists_at_tag(tag: str, path_in_repository: str) -> bool:
    """Whether @p path_in_repository, a file or a directory, exists in the commit the tag @p tag names."""
    return subprocess.run(["git", "cat-file", "-e", f"{tag}:{path_in_repository}"], cwd=PROJECT_ROOT,
                          capture_output=True, check=False).returncode == 0


def rewrite_links(notes: str, notes_directory: str, tag: str, repository: str,
                  exists=exists_at_tag) -> tuple[str, list[str]]:
    """The notes @p notes, kept in @p notes_directory (relative to the top of the repository, with forward slashes), with
    each relative link replaced by the full address of the file at @p tag in @p repository. Also returns a description
    of each link whose file does not exist at the tag, or that leads outside the repository; the text is only usable
    when there are none. @p exists is how a file's existence is checked, given the tag and the path."""
    faults: list[str] = []

    def replace(match: re.Match) -> str:
        target = match.group(2)
        if _NOT_RELATIVE.match(target):
            return match.group(0)
        path, hash_mark, part = target.partition("#")
        in_repository = posixpath.normpath(posixpath.join(notes_directory, path))
        if in_repository.startswith(".."):
            faults.append(f"{target}: leads outside the repository")
            return match.group(0)
        if not exists(tag, in_repository):
            faults.append(f"{target}: {in_repository} does not exist at {tag}")
            return match.group(0)
        address = f"{repository}/blob/{tag}/{in_repository}{hash_mark}{part}"
        return f"{match.group(1)}{address}{match.group(3)}"

    return _LINK.sub(replace, notes), faults


def release_check_faults(record_text: str | None, commit: str, required_stages: list[str]) -> list[str]:
    """What is wrong with the record of the release check of the commit @p commit, whose text is @p record_text, or None
    if there is no record; an empty list if the record shows that every stage in @p required_stages ran and passed on
    that commit."""
    if record_text is None:
        return [f"not every stage of the release check has passed on commit {commit}: run scripts/release_check.py on "
                "that commit, with --only for the stages that have not passed, before making the release"]
    try:
        record = json.loads(record_text)
        recorded_commit = record["commit"]
        recorded_stages = {stage["name"] for stage in record["stages"]}
    except (ValueError, KeyError, TypeError) as error:
        return [f"the record of the release check of commit {commit} cannot be read ({error!r}): run "
                "scripts/release_check.py again"]
    faults = []
    if recorded_commit != commit:
        faults.append(f"the record of the release check names commit {recorded_commit}, not {commit}")
    missing = [stage for stage in required_stages if stage not in recorded_stages]
    if missing:
        faults.append(f"the release check of commit {commit} did not run these stages, which it has now: "
                      f"{', '.join(missing)}; run scripts/release_check.py again")
    return faults


def build_parser() -> argparse.ArgumentParser:
    """Command-line interface."""
    parser = argparse.ArgumentParser(
        description="Write a copy of a release's notes, docs/history/releases/v<version>.md, in which every relative link "
                    "is the full address of the file as it is at the release's tag, so that the links work on the "
                    "GitHub release page. The notes themselves are not changed.")
    parser.add_argument("version", help="the release, such as 0.7.0 or v0.7.0; its tag must already exist")
    parser.add_argument("output", type=Path, help="the file to write the copy to")
    parser.add_argument("--repository", help="the repository's address on GitHub, such as "
                        "https://github.com/owner/name; by default, read from the origin remote")
    return parser


def main() -> int:
    """Writes the copy, or says which links are wrong and writes nothing."""
    arguments = build_parser().parse_args()
    tag = "v" + arguments.version.removeprefix("v")
    notes_path = PROJECT_ROOT / "docs" / "history" / "releases" / f"{tag}.md"
    if not notes_path.exists():
        sys.exit(f"error: {notes_path.relative_to(PROJECT_ROOT)} does not exist")
    if subprocess.run(["git", "rev-parse", "--verify", "--quiet", f"refs/tags/{tag}"], cwd=PROJECT_ROOT,
                      capture_output=True, check=False).returncode != 0:
        sys.exit(f"error: there is no tag {tag}; tag the release first, because the links name the files at the tag")
    commit = subprocess.run(["git", "rev-list", "-n", "1", tag], cwd=PROJECT_ROOT, check=True, capture_output=True,
                            text=True).stdout.strip()
    record = release_check.record_path(commit)
    required_stages = [name for name, _, _ in release_check.STAGES]
    check_faults = release_check_faults(record.read_text(encoding="utf-8") if record.exists() else None, commit,
                                        required_stages)
    if check_faults:
        print(f"error: {tag} names commit {commit}, which has not passed a full release check; nothing was written:",
              file=sys.stderr)
        for fault in check_faults:
            print(f"  {fault}", file=sys.stderr)
        return 1
    repository = (arguments.repository or repository_address()).rstrip("/")
    notes_directory = notes_path.parent.relative_to(PROJECT_ROOT).as_posix()
    text, faults = rewrite_links(notes_path.read_text(encoding="utf-8"), notes_directory, tag, repository)
    if faults:
        print(f"error: {len(faults)} link(s) in {notes_path.relative_to(PROJECT_ROOT)} name nothing at {tag}; "
              "nothing was written:", file=sys.stderr)
        for fault in faults:
            print(f"  {fault}", file=sys.stderr)
        return 1
    arguments.output.write_text(text, encoding="utf-8")
    print(f"wrote {arguments.output}: the notes for {tag}, with their links as addresses at {repository}/blob/{tag}/")
    return 0


if __name__ == "__main__":
    sys.exit(main())

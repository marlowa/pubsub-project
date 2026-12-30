#!/usr/bin/env python3
# Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
# SPDX-License-Identifier: Apache-2.0

"""
check_wording.py -- Refuse documents that use a word or phrase already corrected in this project.

scripts/wording_not_to_use.toml lists them, each with what to write instead and why. This looks for them in the text of every tracked
Markdown and LaTeX document under docs/, and in README.md. It does not look in code blocks, in text marked as code, or in the
targets of links, because those hold what a program printed or what something is really called.

It finds only words on the list. It cannot tell that a new word is unclear.

Usage, from any directory:
  scripts/check_wording.py
"""

import argparse
import re
import subprocess
import sys
from dataclasses import dataclass, field
from pathlib import Path

import tomllib

_PROJECT_ROOT = Path(__file__).resolve().parent.parent
_LIST = Path(__file__).resolve().parent / 'wording_not_to_use.toml'
_KEYS = {'pattern', 'instead', 'reason', 'match_case', 'only_in', 'allowed_in'}
# What is not prose: text marked as code in Markdown and LaTeX, the target of a link, an anchor, and LaTeX labels and file names.
_NOT_PROSE = re.compile(r'`(?:[^`\n]|\n(?!\s*\n))*`|\]\([^)]*\)|\{#[^}]*\}|<[^>]*>|https?://\S+'
                        r'|\\(?:texttt|code|verb|lstinline|label|cref|Cref|ref|reqref|input|include|url|path|covers|gls)\{[^}]*\}')
_LATEX_CODE = re.compile(r'\\(begin|end)\{(verbatim|lstlisting|Verbatim|minted)\}')


@dataclass(frozen=True)
class Wording:
    """One word or phrase not to use."""
    pattern: re.Pattern
    instead: str
    reason: str
    only_in: list[str] = field(default_factory=list)
    allowed_in: list[str] = field(default_factory=list)

    def applies_to(self, document: str) -> bool:
        """Whether the word is refused in this document."""
        return document not in self.allowed_in and (not self.only_in or document in self.only_in)


def read_list(path: Path) -> list[Wording]:
    """The list's entries. Raises ValueError, naming the entry, for one that lacks a key or has one that is not known."""
    with path.open('rb') as file:
        entries = tomllib.load(file).get('wording', [])
    result = []
    for number, entry in enumerate(entries, start=1):
        missing = {'pattern', 'instead', 'reason'} - entry.keys()
        unknown = entry.keys() - _KEYS
        if missing or unknown:
            raise ValueError(f'{path.name}: entry {number} lacks {sorted(missing)} and has the unknown {sorted(unknown)}')
        flags = 0 if entry.get('match_case', False) else re.IGNORECASE
        result.append(Wording(re.compile(entry['pattern'], flags), entry['instead'], entry['reason'], entry.get('only_in', []),
                              entry.get('allowed_in', [])))
    if not result:
        raise ValueError(f'{path.name} has no entries, so nothing would be checked')
    return result


def prose_lines(text: str) -> list[tuple[int, str]]:
    """The lines of a document that are prose, numbered from 1, with everything marked as code blanked out."""
    in_code = False
    blocks_removed = []
    for line in text.splitlines():
        if line.lstrip().startswith(('```', '~~~')):
            in_code = not in_code
            blocks_removed.append('')
            continue
        latex = _LATEX_CODE.search(line)
        if latex is not None:
            in_code = latex.group(1) == 'begin'
            blocks_removed.append('')
            continue
        blocks_removed.append('' if in_code else line)
    # Code in a sentence may run over the end of a line, so it is taken out of the whole text, keeping the line ends for the numbers.
    prose = _NOT_PROSE.sub(lambda found: ' ' + '\n' * found.group(0).count('\n'), '\n'.join(blocks_removed))
    return list(enumerate(prose.split('\n'), start=1))


def faults_in(document: str, text: str, wordings: list[Wording]) -> list[str]:
    """What is wrong in one document, a line for each use."""
    faults = []
    for number, line in prose_lines(text):
        for wording in wordings:
            if wording.applies_to(document):
                faults.extend(f'{document}:{number}: "{found.group(0)}" -- write: {wording.instead} ({wording.reason})'
                              for found in wording.pattern.finditer(line))
    return faults


def documents() -> list[str]:
    """Every tracked document, by its path from the project's root."""
    listed = subprocess.run(['git', 'ls-files', 'README.md', 'docs/*.md', 'docs/*.tex'], cwd=_PROJECT_ROOT, stdout=subprocess.PIPE, text=True,
                            check=True).stdout.splitlines()
    return [name for name in listed if (_PROJECT_ROOT / name).exists()]


def main() -> int:
    """Checks every document and prints what is wrong. Returns 1 if anything is."""
    argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter).parse_args()
    wordings = read_list(_LIST)
    names = documents()
    faults = [fault for name in names for fault in faults_in(name, (_PROJECT_ROOT / name).read_text(encoding='utf-8'), wordings)]
    for fault in faults:
        print(fault)
    if faults:
        print(f'\n{len(faults)} use(s) of wording that {_LIST.name} says not to use')
        return 1
    print(f'Wording: none of the {len(wordings)} entries of {_LIST.name} is used in {len(names)} documents')
    return 0


if __name__ == '__main__':
    sys.exit(main())

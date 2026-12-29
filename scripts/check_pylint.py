#!/usr/bin/env python3
# Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
# SPDX-License-Identifier: Apache-2.0
"""
check_pylint.py -- run pylint over all the Python in the project, which is under scripts/, db/ and python/, and fail on every
message it reports except those the written list of exceptions names. python/ holds the DSL code generator, the FIX
dictionary generator, the FIX data dictionary converter, the tools, and the tests of all of these.

Every pylint check is on, as .pylintrc leaves them, and a message pylint reports fails this check unless
scripts/pylint_exceptions.toml lists it. The list names, for each exception, the file, the function or class pylint
names (its "obj"), the check, and a reason; for a check that counts, such as too-many-locals, it names the count the
function may reach, and a function whose count grows past it fails the check. The list can only shrink: an entry that
pylint no longer reports, because the function was restructured or removed, is reported too, so that it is taken off.

The list holds the size messages of a function or class whose code would be no better for being restructured to meet
pylint's count, each with its reason, and those of functions an entry in docs/bug_list.md will split. It also holds the
imports made inside a function because what they import is optional, such as matplotlib, and the processes and files
opened outside a with block because they outlive the function that opens them.

A comment in the code that switches a check off, a pylint comment naming disable, disable-next or skip-file, fails the
check in every file, whatever pylint would otherwise report there: what such a comment hides, pylint never reports, so
the check could not see it and the list would not name it.

A file named in _ERRORS_ONLY is checked for pylint's errors alone, such as a call with an argument the function does
not have or a name that is never defined, and not for its style or size, until the bug entry named beside it
restructures the file. ha_test.py is one, under BUG-0267: it is one file of over 17,000 lines, and holding it to the
size limits only meant listing its every function and adjusting the counts with each change.

Exit status: 0 when every message pylint reports is listed and within its count, and every entry is still reported;
1 otherwise, listing each fault; 2 when pylint could not be run or the list could not be read.
"""

from __future__ import annotations

import argparse
import json
import os
import re
import subprocess
import sys
from pathlib import Path
from toml_parser import toml_module

_PROJECT_ROOT = Path(__file__).resolve().parent.parent
_EXCEPTIONS_FILE = _PROJECT_ROOT / "scripts" / "pylint_exceptions.toml"
# The directories checked, relative to the project root. Between them they hold every Python file in the project.
_CHECKED_DIRECTORIES = ("scripts", "db", "python", "libraries")
# The directories whose modules the checked files import, which pylint is given so that it can follow the imports.
_IMPORTED_FROM = ("python", "libraries/tell_the_test/python", "libraries/tell_the_test/example")
# A count in a message such as "Too many local variables (16/15)": the count pylint found, then its limit.
_COUNT = re.compile(r"\((\d+)/(\d+)\)")
# Files checked for pylint's error and fatal messages only, each with the bug entry that will restructure it; when that
# entry is closed, its file is taken off here and checked in full.
_ERRORS_ONLY = {"scripts/ha_test.py": "BUG-0267"}
# The pylint messages that report a comment switching a check off: a pylint comment naming disable or disable-next, for
# a line or what follows it, and one naming skip-file, for a whole file. They are reported in every file, those in
# _ERRORS_ONLY included.
_SWITCH_OFF_COMMENTS = ("locally-disabled", "file-ignored")


def python_files(root: Path) -> list[Path]:
    """Every Python file under scripts/, db/, python/ and libraries/ in @p root, but not the copies a package build or a virtual environment
    leaves there."""
    not_source = {"__pycache__", "build", ".venv", "venv"}
    return sorted(path for top in _CHECKED_DIRECTORIES if (root / top).is_dir() for path in (root / top).rglob("*.py")
                  if not_source.isdisjoint(path.relative_to(root).parts))


def read_exceptions(path: Path) -> dict[tuple[str, str, str], dict]:
    """The list of exceptions, by (file, name, check): each entry's count, when it has one, and its reason."""
    with open(path, "rb") as handle:
        entries = toml_module().load(handle).get("exception", [])
    listed = {}
    for entry in entries:
        key = (entry["file"], entry["name"], entry["check"])
        if not entry.get("reason", "").strip():
            raise ValueError(f"{path}: the exception for {key} gives no reason")
        listed[key] = entry
    return listed


def pylint_messages(root: Path, files: list[Path]) -> list[dict]:
    """Every message pylint reports for @p files, each with its file relative to @p root."""
    # The dsl, dd_to_dsl and fix_dictionary packages are in python/, and tell_the_test in its library. pylint is given those directories on PYTHONPATH, as the
    # build gives it to the code generators, so that it can follow imports of those packages and check how they are used.
    environment = {**os.environ, "PYTHONPATH": os.pathsep.join(str(root / directory) for directory in _IMPORTED_FROM)}
    # locally-disabled and file-ignored report a comment in the code that switches a check off, for a line, a block or a
    # whole file. pylint leaves them off, and does not report what such a comment hides; turned on, each comment is a
    # message like any other, so that it fails this check and the list of exceptions stays the one place a message is let
    # through.
    completed = subprocess.run([sys.executable, "-m", "pylint", f"--rcfile={root / '.pylintrc'}", "--disable=import-error",
                                f"--enable={','.join(_SWITCH_OFF_COMMENTS)}", "--output-format=json", *[str(path) for path in files]],
                               cwd=root, env=environment, capture_output=True, text=True, check=False)
    # pylint's own exit status is a set of flags saying what kinds of message it found; 32 means it could not run.
    if completed.returncode & 32:
        raise RuntimeError(f"pylint could not run: {completed.stderr.strip()[-500:]}")
    messages = json.loads(completed.stdout or "[]")
    for message in messages:
        message["file"] = str(Path(message["path"]).resolve().relative_to(root))
    return [message for message in messages
            if message["file"] not in _ERRORS_ONLY or message["type"] in ("error", "fatal") or message["symbol"] in _SWITCH_OFF_COMMENTS]


def faults(messages: list[dict], listed: dict[tuple[str, str, str], dict]) -> list[str]:
    """Each message not listed or past its listed count, and each listed exception pylint no longer reports."""
    found = []
    reported = set()
    for message in messages:
        key = (message["file"], message["obj"] or "(module)", message["symbol"])
        where = f"{message['file']}:{message['line']}: {message['symbol']} in {key[1]}"
        entry = listed.get(key)
        if entry is None:
            found.append(f"{where}: {message['message']}")
            continue
        reported.add(key)
        count = _COUNT.search(message["message"])
        if "count" in entry and count is not None and int(count.group(1)) > entry["count"]:
            found.append(f"{where}: {message['message']}, past the {entry['count']} the list of exceptions allows")
    for key in sorted(set(listed) - reported):
        found.append(f"{key[0]}: {key[2]} in {key[1]} is listed as an exception but pylint no longer reports it: take it off the list")
    return found


def _shown(path: Path) -> str:
    """@p path, an absolute path, relative to the project root when it is inside it, and as it is otherwise."""
    try:
        return str(path.relative_to(_PROJECT_ROOT))
    except ValueError:
        return str(path)


def main() -> int:
    """Runs pylint over scripts/, db/ and python/, compares what it reports with the list of exceptions, and returns the exit
    status the module's docstring describes."""
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--exceptions", type=Path, default=_EXCEPTIONS_FILE, metavar="PATH",
                        help=f"the list of exceptions (default: {_EXCEPTIONS_FILE.relative_to(_PROJECT_ROOT)})")
    args = parser.parse_args()
    # Absolute, so that the summary below can name it relative to the project root whichever directory it was given from.
    args.exceptions = args.exceptions.resolve()
    try:
        listed = read_exceptions(args.exceptions)
        messages = pylint_messages(_PROJECT_ROOT, python_files(_PROJECT_ROOT))
    except (OSError, ValueError, KeyError, RuntimeError, json.JSONDecodeError) as error:
        print(f"check_pylint: {error}", file=sys.stderr)
        return 2
    found = faults(messages, listed)
    for fault in found:
        print(fault)
    if found:
        print(f"\n{len(found)} fault(s). A message is fixed in the code, or, for a size message whose code would be no better "
              f"for it, listed in {_shown(args.exceptions)} with its reason.")
        return 1
    print(f"pylint: every message is fixed or listed ({len(listed)} listed exception(s), each still reported)")
    return 0


if __name__ == "__main__":
    sys.exit(main())

# Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
# SPDX-License-Identifier: Apache-2.0
"""
toml_parser.py -- the TOML parser every script uses: tomllib, which is in the standard library from Python 3.11, or
the tomli package, the same parser under another name, on an older Python, such as the Python 3.8 of the Rocky 8 build
host.

The parser is imported when a script first reads a TOML file, not when the script starts, so that a script's --help
works on a Python that has neither, as build.py requires (docs/bug_list.md, BUG-0219).
"""

from __future__ import annotations

import sys
from pathlib import Path


def toml_module():
    """The TOML parser, tomllib or tomli. A script run on a Python that has neither stops with a message saying so."""
    # Deferred, and in this order, for the reasons the module's docstring gives.
    try:
        import tomllib  # pylint: disable=import-outside-toplevel
    except ModuleNotFoundError:
        try:
            import tomli as tomllib  # type: ignore[no-redef]  # pylint: disable=import-outside-toplevel
        except ModuleNotFoundError:
            sys.exit("error: Python 3.11+ or the 'tomli' package is required to parse TOML")
    return tomllib


def read_toml(path: Path) -> dict:
    """The TOML file at @p path, parsed."""
    with open(path, "rb") as handle:  # binary, as the parser requires
        return toml_module().load(handle)

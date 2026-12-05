# Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
# SPDX-License-Identifier: Apache-2.0
"""
toml_parser.py -- the TOML parser every script uses, tomllib from the standard library, and a function that reads and
parses a TOML file with it.
"""

from __future__ import annotations

from pathlib import Path

import tomllib


def toml_module():
    """The TOML parser, tomllib, for a script that wants its load function or its TOMLDecodeError."""
    return tomllib


def read_toml(path: Path) -> dict:
    """The TOML file at @p path, parsed."""
    with open(path, "rb") as handle:  # binary, as the parser requires
        return tomllib.load(handle)

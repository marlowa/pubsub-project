# Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
# SPDX-License-Identifier: Apache-2.0
"""Lets the tests import the scripts they test, from scripts/ and from db/, as modules: pytest reads this file before
it collects any test in this directory, so each test imports at its top like any other module."""

import sys
from pathlib import Path

_PROJECT_ROOT = Path(__file__).resolve().parent.parent.parent
for directory in (_PROJECT_ROOT / "scripts", _PROJECT_ROOT / "db"):
    if str(directory) not in sys.path:
        sys.path.insert(0, str(directory))

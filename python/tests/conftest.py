# Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
# SPDX-License-Identifier: Apache-2.0
"""Lets the tests import the message framing the generated Python is used with, which is in libraries/tell_the_test:
pytest reads this file before it collects any test in this directory."""

import sys
from pathlib import Path

_FRAMING = Path(__file__).resolve().parent.parent.parent / "libraries" / "tell_the_test" / "python"
if str(_FRAMING) not in sys.path:
    sys.path.insert(0, str(_FRAMING))

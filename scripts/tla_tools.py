# Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
# SPDX-License-Identifier: Apache-2.0
"""
tla_tools.py -- finds tla2tools.jar, the TLA+ tools, for the scripts that run the TLA+ model checker:
check_pool_free_list_tla.py and tla_trace_pages.py.
"""

from __future__ import annotations

import os
from pathlib import Path
from typing import Optional

# The version of the TLA+ tools the project uses. CMakeLists.txt looks for the same version, in the same place under
# THIRDPARTY_DIR.
TLA_TOOLS_VERSION = '1.8.0'


def find_jar(explicit: Optional[str]) -> Path:
    """The path of tla2tools.jar: @p explicit, given on the command line, if it is a file; otherwise the TLA2TOOLS_JAR
    environment variable's, if that is a file; otherwise tla2tools-<version>/tla2tools.jar under the THIRDPARTY_DIR
    environment variable's directory. Raises FileNotFoundError, naming every place looked in, if none of them is."""
    candidates = []
    if explicit:
        candidates.append(Path(explicit))
    if os.environ.get('TLA2TOOLS_JAR'):
        candidates.append(Path(os.environ['TLA2TOOLS_JAR']))
    if os.environ.get('THIRDPARTY_DIR'):
        candidates.append(Path(os.environ['THIRDPARTY_DIR']) / f'tla2tools-{TLA_TOOLS_VERSION}' / 'tla2tools.jar')
    for candidate in candidates:
        if candidate.is_file():
            return candidate.resolve()
    searched = ', '.join(str(candidate) for candidate in candidates) or 'nowhere: no --jar, TLA2TOOLS_JAR or THIRDPARTY_DIR was given'
    raise FileNotFoundError(f'tla2tools.jar not found. Looked in: {searched}')

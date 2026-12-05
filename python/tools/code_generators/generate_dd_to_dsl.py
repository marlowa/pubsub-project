#!/usr/bin/env python3
# Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
# SPDX-License-Identifier: Apache-2.0

"""Generate a serialisation .dsl by expanding FIX messages from a data dictionary.

A thin wrapper, like generate_cpp_from_dsl.py and generate_fix_dictionary.py, so that the build can run the
generator without setting PYTHONPATH; the work is done by the dd_to_dsl package. See `python -m dd_to_dsl --help`
for the arguments.
"""

import sys

# The dd_to_dsl package is in the python directory. The build runs this script with that directory on PYTHONPATH; to run it by
# hand, set PYTHONPATH the same way, for example PYTHONPATH=python from the project root.
from dd_to_dsl.__main__ import main as dd_to_dsl_main

if __name__ == "__main__":
    sys.exit(dd_to_dsl_main())

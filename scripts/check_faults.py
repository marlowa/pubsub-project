# Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
# SPDX-License-Identifier: Apache-2.0
"""
check_faults.py -- prints the faults a checking script found, one to a line, and how many there were, in the form
check_bug_list.py, check_docs.py and check_doxyfile.py share.
"""

from __future__ import annotations


def print_faults(faults: list[str], where: str = "") -> bool:
    """Prints each of @p faults on a line of its own, then a blank line and how many were found, followed by @p where
    when it is given, such as "across 312 documents". Prints nothing when there are none. Returns whether there were
    any."""
    for fault in faults:
        print(fault)
    if faults:
        print(f"\n{len(faults)} fault(s) found{' ' + where if where else ''}.")
    return bool(faults)

# Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
# SPDX-License-Identifier: Apache-2.0
"""
sca_common.py -- what sca_summary.py and sca_diff.py, which summarise and compare clang-tidy's output, share: the
exception each raises when it cannot finish, and how each runs its work and turns the outcome into its exit status.
"""

from __future__ import annotations

import logging
import sys
from typing import Callable, NoReturn

LOGGER = logging.getLogger(__name__)


class ScaError(Exception):
    """Raised by a static analysis script when it cannot finish, so that the failure is told apart from a fault in the
    script itself, which raises something else and stops it with a traceback."""


def run_and_exit(work: Callable[[], None], success: str, failure: str) -> NoReturn:
    """Calls @p work, then logs @p success and exits with status 0; or, if @p work raises ScaError, logs the error's
    message, when it has one, and @p failure, and exits with status 255."""
    try:
        work()
    except ScaError as error:
        if str(error):
            LOGGER.error(str(error))
        LOGGER.error(failure)
        sys.exit(-1)
    LOGGER.info(success)
    sys.exit(0)

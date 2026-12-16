# Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
# SPDX-License-Identifier: Apache-2.0
"""What scripts/deploy.py and scripts/devenv.py both have to know about the components an environment file lists: which of them the
environment runs, and the passwords it supplies for them."""

from __future__ import annotations

import os


def is_switched_on(env: dict, name: str) -> bool:
    """Whether the environment runs component name.

    A component whose entry says only_with = "oar" is run only when the environment's [oar] section says enabled = true. A component
    with no only_with is not affected by any such switch."""
    section = env["components"][name].get("only_with")
    return section is None or env.get(section, {}).get("enabled") is True


def password(env: dict, variable: str) -> str | None:
    """The password held in an environment variable or, when that is not set, the one the environment file gives under
    [development_passwords], which only a development environment has. None when there is neither."""
    return os.environ.get(variable) or env.get("development_passwords", {}).get(variable)

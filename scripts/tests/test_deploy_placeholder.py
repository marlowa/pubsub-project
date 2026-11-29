# Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
# SPDX-License-Identifier: Apache-2.0
"""Tests for deploy.py's refusal of a placeholder environment file."""

from pathlib import Path

import pytest


import deploy


SCRIPTS_DIRECTORY = Path(__file__).resolve().parent.parent

ENVIRONMENTS = SCRIPTS_DIRECTORY.parent / "environments"


@pytest.mark.parametrize("name", ["prod", "preprod", "test-1"])
def test_each_placeholder_environment_is_refused_unless_asked_for(name):
    """deploy.py stops on an environment file marked as a placeholder, unless --placeholder-environment asks for it."""
    path = ENVIRONMENTS / f"{name}.toml"
    environment = deploy.load_env(path)
    with pytest.raises(SystemExit):
        deploy.refuse_a_placeholder_environment(environment, path, allowed=False)
    deploy.refuse_a_placeholder_environment(environment, path, allowed=True)


def test_the_development_environment_is_not_a_placeholder():
    """deploy.py accepts the development environment without being asked to, because it is a real, tested configuration."""
    path = ENVIRONMENTS / "dev.toml"
    environment = deploy.load_env(path)
    deploy.refuse_a_placeholder_environment(environment, path, allowed=False)

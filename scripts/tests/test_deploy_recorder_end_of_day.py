# Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
# SPDX-License-Identifier: Apache-2.0
"""Tests for how deploy.py fills in how long the leading order activity recorder goes on after the end-of-day end, for the external
messaging system to confirm every event of the day (docs/pubsub/oar_external_stream.md, section 13.6)."""

from pathlib import Path

import pytest


import deploy


ENVIRONMENTS = Path(__file__).resolve().parent.parent.parent / "environments"


def test_an_environment_without_the_recorder_needs_no_wait():
    """With no [oar] section, or one that says enabled = false, the recorder's configuration is still given a time, which nothing reads."""
    assert deploy.recorder_end_of_day_namespace({}) == {"recorder_end_of_day_wait": "60s"}
    assert deploy.recorder_end_of_day_namespace({"oar": {"enabled": False}}) == {"recorder_end_of_day_wait": "60s"}


def test_an_environment_with_the_recorder_gives_its_wait():
    """With the recorder enabled, the recorder is given the environment's time as it is written."""
    assert deploy.recorder_end_of_day_namespace({"oar": {"enabled": True, "end_of_day_wait": "45s"}}) == {"recorder_end_of_day_wait": "45s"}


@pytest.mark.parametrize("oar", [{"enabled": True}, {"enabled": True, "end_of_day_wait": ""}, {"enabled": True, "end_of_day_wait": 60}])
def test_an_environment_with_the_recorder_and_no_wait_is_refused(oar):
    """An environment that runs the recorder and does not say how long it goes on after the end of the day, as a string such as "60s",
    stops the deployment, rather than giving the recorder a time nobody chose for those machines."""
    with pytest.raises(SystemExit):
        deploy.recorder_end_of_day_namespace({"oar": oar})


def test_the_development_environment_says_how_long():
    """The development environment runs the recorder, so it says how long the recorder goes on after the end of the day."""
    assert deploy.recorder_end_of_day_namespace(deploy.load_env(ENVIRONMENTS / "dev.toml")) == {"recorder_end_of_day_wait": "60s"}

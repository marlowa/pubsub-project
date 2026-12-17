# Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
# SPDX-License-Identifier: Apache-2.0
"""Tests for how deploy.py fills in the matching engine publisher's [recorder_backlog] section, which says whether the publisher measures
how far behind the order activity recorder is, and the age at which it reports it (docs/pubsub/oar_external_stream.md, section 13.2)."""

from pathlib import Path

import pytest


import deploy


ENVIRONMENTS = Path(__file__).resolve().parent.parent.parent / "environments"


def test_an_environment_without_the_recorder_does_not_measure_its_backlog():
    """With no [oar] section, or one that says enabled = false, the publisher is told not to measure, and needs no age."""
    assert deploy.recorder_backlog_namespace({})["recorder_backlog_enabled"] == "false"
    assert deploy.recorder_backlog_namespace({"oar": {"enabled": False}})["recorder_backlog_enabled"] == "false"


def test_an_environment_with_the_recorder_gives_its_age():
    """With the recorder enabled, the publisher measures, and is given the environment's age as it is written."""
    values = deploy.recorder_backlog_namespace({"oar": {"enabled": True, "backlog_alarm_after": "90s"}})
    assert values == {"recorder_backlog_enabled": "true", "recorder_backlog_alarm_after": "90s"}


@pytest.mark.parametrize("oar", [{"enabled": True}, {"enabled": True, "backlog_alarm_after": ""}, {"enabled": True, "backlog_alarm_after": 120}])
def test_an_environment_with_the_recorder_and_no_age_is_refused(oar):
    """An environment that runs the recorder and does not say how long a report may wait, as a string such as "120s", stops the
    deployment, rather than giving the publisher an age nobody chose for those machines."""
    with pytest.raises(SystemExit):
        deploy.recorder_backlog_namespace({"oar": oar})


def test_the_development_environment_measures_the_backlog():
    """The development environment runs the recorder, so its publishers measure the backlog."""
    values = deploy.recorder_backlog_namespace(deploy.load_env(ENVIRONMENTS / "dev.toml"))
    assert values["recorder_backlog_enabled"] == "true"

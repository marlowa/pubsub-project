# Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
# SPDX-License-Identifier: Apache-2.0
"""Tests of the alerts Prometheus raises about the venue (environments/alert_rules.yml), and of the configuration devenv.py writes for it.

They need promtool, which comes with Prometheus. Prometheus is optional, so they are skipped where it is not installed."""
import shutil
import subprocess
from pathlib import Path

import pytest

import devenv

_ENVIRONMENTS = Path(__file__).resolve().parent.parent.parent / "environments"

pytestmark = pytest.mark.skipif(shutil.which("promtool") is None, reason="promtool is not installed")


def _promtool(*arguments: str) -> subprocess.CompletedProcess:
    return subprocess.run(["promtool", *arguments], capture_output=True, text=True, check=False)


def test_each_alert_is_raised_when_it_should_be_and_not_otherwise():
    """Runs the rules' own tests, in environments/alert_rules_test.yml."""
    result = _promtool("test", "rules", str(_ENVIRONMENTS / "alert_rules_test.yml"))
    assert result.returncode == 0, result.stdout + result.stderr


def test_the_configuration_written_for_prometheus_loads_the_alerts(tmp_path, monkeypatch):
    """The configuration names the rules file, and has Prometheus look at the rules as often as it collects the figures."""
    environments = tmp_path / "environments"
    environments.mkdir()
    shutil.copy2(_ENVIRONMENTS / devenv.ALERT_RULES_FILE, environments)
    monkeypatch.setattr(devenv, "discover_scrape_targets", lambda env, install_dir: [("sequencer_primary", "127.0.0.1", 9101)])
    config = devenv.write_prometheus_scrape_config({}, tmp_path, tmp_path)
    result = _promtool("check", "config", str(config))
    assert result.returncode == 0, result.stdout + result.stderr
    assert "1 rule files found" in result.stdout + result.stderr
    assert "evaluation_interval: 5s" in config.read_text(encoding="utf-8")

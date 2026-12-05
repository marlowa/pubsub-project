# Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
# SPDX-License-Identifier: Apache-2.0
"""Tests of deploy.py's flattening of an environment's TOML file into the values that fill placeholders.

deploy.py lives in scripts/, which python/pytest.ini puts on the import path, so it is imported like any other module;
importing it runs nothing.

flatten_toml turns each value in an environment file into the text that replaces a placeholder in a component's
configuration. An array is turned into a TOML array, so that a value several components must agree on, such as the
bucket bounds of the order round trip histogram, is declared once in the environment file and copied into each
gateway's configuration.
"""

from pathlib import Path

import pytest

import deploy

_REPOSITORY_ROOT = Path(__file__).resolve().parents[2]


def test_integer_array_renders_as_toml_array():
    """The bucket-bounds case: bare integers, substituted into a component file verbatim."""
    flat = deploy.flatten_toml({"shared": {"metrics_order_round_trip_buckets": [10000, 25000, 50000]}})
    assert flat["shared_metrics_order_round_trip_buckets"] == "[10000, 25000, 50000]"


def test_float_array_keeps_its_decimals():
    """An array of floating point numbers keeps each number's decimal places."""
    flat = deploy.flatten_toml({"shared": {"bounds": [1.5, 2.25]}})
    assert flat["shared_bounds"] == "[1.5, 2.25]"


def test_string_array_elements_are_quoted():
    """The rendered text is substituted straight in, so it must be valid TOML by itself."""
    flat = deploy.flatten_toml({"shared": {"hosts": ["alpha", "beta"]}})
    assert flat["shared_hosts"] == '["alpha", "beta"]'


def test_boolean_array_uses_toml_literals():
    """Not Python's True/False, which TOML does not accept."""
    flat = deploy.flatten_toml({"shared": {"flags": [True, False]}})
    assert flat["shared_flags"] == "[true, false]"


def test_empty_array_renders_as_empty_brackets():
    """An empty array becomes an empty pair of square brackets."""
    flat = deploy.flatten_toml({"shared": {"nothing": []}})
    assert flat["shared_nothing"] == "[]"


def test_array_of_tables_is_still_skipped():
    """A component file needs its own [[section]] headers; no substitution can produce them."""
    flat = deploy.flatten_toml({"credential": [{"comp_id": "ALPHA"}]})
    assert "credential" not in flat


def test_scalars_and_nesting_are_unaffected():
    """A value that is not an array becomes its text, a TOML boolean in lower case, and a value in a nested table
    becomes a placeholder named by the table and the key joined by an underscore."""
    flat = deploy.flatten_toml(
        {"shared": {"metrics_enabled": False, "metrics_application": "pubsub"}, "witness": {"metrics_listen_port": 9200}}
    )
    assert flat["shared_metrics_enabled"] == "false"
    assert flat["shared_metrics_application"] == "pubsub"
    assert flat["witness_metrics_listen_port"] == "9200"


# Both gateway histograms take their bounds from a shared placeholder, and both are
# meaningless if the two gateways disagree, so both are guarded the same way.
_SHARED_BUCKET_PLACEHOLDERS = (
    "shared_metrics_order_round_trip_buckets",
    "shared_metrics_order_ingress_to_forward_buckets",
)


@pytest.mark.parametrize("placeholder", _SHARED_BUCKET_PLACEHOLDERS)
def test_every_environment_file_defines_the_shared_bucket_placeholder(placeholder):
    """Each environment must resolve every shared bucket placeholder.

    An undefined placeholder makes deploy.py exit, so a missing entry here would stop a
    deployment rather than merely losing a metric.
    """
    environments_dir = _REPOSITORY_ROOT / "environments"
    environment_files = sorted(environments_dir.glob("*.toml"))
    assert environment_files, "no environment files found"

    for environment_file in environment_files:
        flat = deploy.flatten_toml(deploy.load_env(environment_file))
        rendered = flat.get(placeholder)
        assert rendered is not None, f"{environment_file.name} does not define {placeholder}"
        assert rendered.startswith("[") and rendered.endswith("]"), f"{environment_file.name}: {rendered}"


@pytest.mark.parametrize("placeholder", _SHARED_BUCKET_PLACEHOLDERS)
def test_the_bucket_bounds_agree_across_environments(placeholder):
    """Not required for correctness, but a difference between environments is worth knowing.

    A histogram is only comparable against another with the same bounds, so dev and preprod
    diverging would mean a latency figure measured in one could not be checked in the other.
    """
    environments_dir = _REPOSITORY_ROOT / "environments"
    bounds_by_environment = {
        environment_file.name: deploy.flatten_toml(deploy.load_env(environment_file))[placeholder]
        for environment_file in sorted(environments_dir.glob("*.toml"))
    }
    assert len(set(bounds_by_environment.values())) == 1, \
        f"{placeholder} differs between environments: {bounds_by_environment}"


def test_the_two_histograms_do_not_share_bounds():
    """The decode-and-forward histogram measures a part of what the round trip measures.

    Giving it the round trip's bounds would put every observation in the lowest bucket and
    report the same percentile whatever the truth was, which is the failure the bounds exist
    to avoid. They are therefore required to differ.
    """
    flat = deploy.flatten_toml(deploy.load_env(_REPOSITORY_ROOT / "environments" / "dev.toml"))
    assert flat["shared_metrics_order_round_trip_buckets"] != flat["shared_metrics_order_ingress_to_forward_buckets"]

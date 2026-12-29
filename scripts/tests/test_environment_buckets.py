# Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
# SPDX-License-Identifier: Apache-2.0
"""Checks that every environment gives its histograms the same bucket boundaries.

Percentiles worked out from different boundaries cannot be compared, so a figure measured in one environment would say
nothing about another.
"""

from pathlib import Path

import pytest

from environment_file import read_environment

ENVIRONMENTS = sorted((Path(__file__).resolve().parents[2] / "environments").glob("*.toml"))


def bucket_lists(environment: Path) -> dict[str, list[int]]:
    """The bucket boundaries of each histogram that the environment file configures, by the setting's name."""
    shared = read_environment(environment).settings["shared"]
    return {name: value for name, value in shared.items() if name.endswith("_buckets")}


def test_there_is_more_than_one_environment_to_compare() -> None:
    """Otherwise the comparison below would pass and check nothing."""
    assert len(ENVIRONMENTS) > 1
    assert "metrics_order_round_trip_buckets" in bucket_lists(ENVIRONMENTS[0])


@pytest.mark.parametrize("environment", ENVIRONMENTS[1:], ids=lambda path: path.stem)
def test_the_boundaries_are_the_same_in_every_environment(environment: Path) -> None:
    """Names the settings that differ, and not their values, which are long."""
    first, other = bucket_lists(ENVIRONMENTS[0]), bucket_lists(environment)
    differing = sorted(name for name in first.keys() | other.keys() if first.get(name) != other.get(name))
    assert not differing, f"{environment.name} and {ENVIRONMENTS[0].name} differ in {', '.join(differing)}"


@pytest.mark.parametrize("environment", ENVIRONMENTS, ids=lambda path: path.stem)
def test_the_order_path_has_every_round_trip_boundary_between_100_and_2500_microseconds(environment: Path) -> None:
    """A stage of an order's path is compared with its whole round trip, so the two need the same boundaries where orders land."""
    def where_orders_land(boundaries: list[int]) -> set[int]:
        return {boundary for boundary in boundaries if 100_000 <= boundary <= 2_500_000 and boundary != 250_000}
    lists = bucket_lists(environment)
    assert where_orders_land(lists["metrics_order_round_trip_buckets"]) == where_orders_land(lists["metrics_order_path_elapsed_buckets"])

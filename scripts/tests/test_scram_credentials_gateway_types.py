# Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
# SPDX-License-Identifier: Apache-2.0
"""Tests for the gateway types that scram_credentials.write_scram_credential gives the credentials it writes."""

import tomllib

from scram_credentials import write_scram_credential


def gateway_types_in(path) -> dict:
    """Each comp id's gateway types in the credentials file at @p path."""
    with open(path, "rb") as handle:
        return {entry["comp_id"]: entry.get("gateway_types") for entry in tomllib.load(handle)["credential"]}


def test_a_new_comp_id_may_use_the_order_gateways_unless_told_otherwise(tmp_path):
    """A comp id the file does not hold is given the order gateways by default, or the kinds it is given."""
    path = tmp_path / "credentials.toml"
    write_scram_credential(path, "TRADER", "secret")
    write_scram_credential(path, "WATCHER", "secret", ("drop_copy",))
    assert gateway_types_in(path) == {"TRADER": ["order"], "WATCHER": ["drop_copy"]}


def test_a_comp_id_the_export_wrote_keeps_its_gateway_types(tmp_path):
    """A credential the file already holds keeps the gateway types the export wrote, so a drop copy session's comp id
    given a new password by a test still cannot use the order gateways."""
    path = tmp_path / "credentials.toml"
    path.write_text('[[credential]]\ncomp_id    = "DROPCOPY1"\nstored_key = "ab"\nserver_key = "cd"\nsalt       = "ef"\n'
                    'iterations = 4096\ngateway_types = ["drop_copy"]\n', encoding="utf-8")
    write_scram_credential(path, "DROPCOPY1", "secret")
    assert gateway_types_in(path) == {"DROPCOPY1": ["drop_copy"]}


def throttle_limits_in(path) -> dict:
    """Each comp id's three throttle limits in the credentials file at @p path, None for any it leaves out."""
    with open(path, "rb") as handle:
        return {entry["comp_id"]: tuple(entry.get(name) for name in ("max_place_per_second", "max_amend_per_second", "max_cancel_per_second"))
                for entry in tomllib.load(handle)["credential"]}


def test_a_new_comp_id_is_given_every_throttle_limit(tmp_path):
    """A comp id the file does not hold is given all three throttle limits, as 0 for no limit, because the
    authentication service refuses a credential that leaves one out."""
    path = tmp_path / "credentials.toml"
    write_scram_credential(path, "TRADER", "secret")
    assert throttle_limits_in(path) == {"TRADER": (0, 0, 0)}


def test_a_comp_id_the_export_wrote_keeps_its_throttle_limits(tmp_path):
    """A credential the file already holds keeps the throttle limits the export wrote, and none is written twice."""
    path = tmp_path / "credentials.toml"
    path.write_text('[[credential]]\ncomp_id    = "TRADER"\nstored_key = "ab"\nserver_key = "cd"\nsalt       = "ef"\n'
                    'iterations = 4096\nmax_place_per_second = 10\nmax_amend_per_second = 20\nmax_cancel_per_second = 30\n'
                    'gateway_types = ["order"]\n', encoding="utf-8")
    write_scram_credential(path, "TRADER", "secret")
    assert throttle_limits_in(path) == {"TRADER": (10, 20, 30)}


def test_a_new_comp_id_has_its_orders_cancelled_when_a_session_is_lost(tmp_path):
    """A comp id the file does not hold is given cancel_on_disconnect_enabled = true, as the database gives a new comp id,
    because the authentication service refuses a credential that leaves it out."""
    path = tmp_path / "credentials.toml"
    write_scram_credential(path, "TRADER", "secret")
    with open(path, "rb") as handle:
        assert tomllib.load(handle)["credential"][0]["cancel_on_disconnect_enabled"] is True

# Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
# SPDX-License-Identifier: Apache-2.0
"""Tests for the gateway types that db/export_credentials.py writes with each comp id's credential: the kinds of gateway
the comp id may log on to, from the database's comp_id_gateway_permission table."""

import tomllib

import export_credentials


def credential(comp_id: str, gateway_types: str) -> dict:
    """A row as the export's query gives it, for @p comp_id with the gateway types @p gateway_types, comma-separated."""
    return {"comp_id": comp_id, "stored_key": "ab", "server_key": "cd", "salt": "ef", "iterations": "4096",
            "cancel_on_disconnect_enabled": "", "cancel_on_disconnect_grace_period_seconds": "",
            "max_place_per_second": "0", "max_amend_per_second": "0", "max_cancel_per_second": "0",
            "firm_id": "TEST", "gateway_types": gateway_types}


def test_each_comp_id_is_written_with_its_gateway_types_and_one_with_none_gets_an_empty_list(tmp_path):
    """A comp id's gateway types are written as a list, and a comp id with none is written with an empty list, which the
    gateways read as permission to log on nowhere."""
    path = tmp_path / "credentials.toml"
    export_credentials.write_credentials_toml(path, [credential("TRADER", "order"), credential("DROPCOPY", "drop_copy"),
                                                     credential("BOTH", "drop_copy,order"), credential("NONE", "")])
    with open(path, "rb") as handle:
        written = {entry["comp_id"]: entry["gateway_types"] for entry in tomllib.load(handle)["credential"]}
    assert written == {"TRADER": ["order"], "DROPCOPY": ["drop_copy"], "BOTH": ["drop_copy", "order"], "NONE": []}

# Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
# SPDX-License-Identifier: Apache-2.0
"""Tests for the file of firms' shares that db/export_credentials.py writes for the leading sequencer.

docs/availability/the_record_of_commands_never_stops_trading.md, section 5.
"""

from pathlib import Path
import sys
import tomllib

PROJECT_ROOT = Path(__file__).resolve().parent.parent.parent
sys.path.insert(0, str(PROJECT_ROOT / "db"))

import export_credentials  # noqa: E402

FIRMS = [
    {"firm_id": "CAM", "most_new_orders_in_a_day": "5000000"},
    {"firm_id": "BNPP", "most_new_orders_in_a_day": ""},
]
COMP_IDS = [
    {"comp_id": "CAM001", "firm_id": "CAM", "stored_key": "ab", "server_key": "cd", "salt": "ef", "iterations": "4096"},
    {"comp_id": "CAM002", "firm_id": "CAM", "stored_key": "ab", "server_key": "cd", "salt": "ef", "iterations": "4096"},
    {"comp_id": "BNPP078", "firm_id": "BNPP", "stored_key": "ab", "server_key": "cd", "salt": "ef", "iterations": "4096"},
]


def written(tmp_path):
    path = tmp_path / "firm_shares.toml"
    export_credentials._write_firm_shares_toml(path, FIRMS, COMP_IDS)  # pylint: disable=protected-access
    return path


def test_a_firm_with_a_share_has_it_written_and_one_without_has_none(tmp_path):
    with open(written(tmp_path), "rb") as handle:
        content = tomllib.load(handle)
    shares = {firm["firm_id"]: firm.get("most_new_orders_in_a_day") for firm in content["firm"]}
    assert shares == {"CAM": 5_000_000, "BNPP": None}


def test_every_comp_id_is_written_with_its_firm(tmp_path):
    with open(written(tmp_path), "rb") as handle:
        content = tomllib.load(handle)
    firms = {entry["comp_id"]: entry["firm_id"] for entry in content["comp_id"]}
    assert firms == {"CAM001": "CAM", "CAM002": "CAM", "BNPP078": "BNPP"}


def test_the_file_holds_no_password_material(tmp_path):
    text = written(tmp_path).read_text(encoding="utf-8")
    for key in ("stored_key", "server_key", "salt", "iterations"):
        assert key not in text

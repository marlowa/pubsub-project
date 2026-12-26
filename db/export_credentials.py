#!/usr/bin/env python3
# Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
# SPDX-License-Identifier: Apache-2.0
"""
export_credentials.py — Export SCRAM credentials from the database to the
authentication service credentials.toml file.

Reads all enabled, unlocked comp_ids (whose firm is also enabled) from the
database and writes them as [[credential]] TOML entries to the credentials
file that the authentication service reads at startup.

Disabled comp_ids, locked comp_ids, and comp_ids belonging to a disabled firm
are silently excluded.  The auth service will return Denied for any comp_id not
present in the file.

Run this script after making credential changes via the Java admin service and
before (re)starting the authentication service.  Live credential updates while
the service is already running go via SetCredentialRequest (PDU 510) and do not
require a restart.

Usage:
    python3 db/export_credentials.py [options]

Environment:
    PUBSUB_APP_DB_PASSWORD   Password for the pubsub_app database role.
                             Falls back to 'pubsub_dev' if not set.
"""

from __future__ import annotations


import argparse
import csv
import io
import os
import subprocess
import sys
from pathlib import Path

DEFAULT_DB_NAME      = "pubsub"
# libpq's own environment variables supply the default, so a host whose cluster is not on
# 5432 needs PGHOST/PGPORT exported and nothing else. An explicit --db-host/--db-port still
# wins, and that is what deploy.py and devenv.py pass from the [db] section of the env TOML.
DEFAULT_DB_HOST      = os.environ.get("PGHOST", "localhost")
DEFAULT_DB_PORT      = int(os.environ.get("PGPORT", "5432"))
DEFAULT_DB_USER      = "pubsub_app"
DEFAULT_APP_PASS_ENV = "PUBSUB_APP_DB_PASSWORD"
DEFAULT_DEV_PASSWORD = "pubsub_dev"
DEFAULT_TABLE_PREFIX = "pubsub_"

_SCRIPT_DIR    = Path(__file__).resolve().parent
_PROJECT_ROOT  = _SCRIPT_DIR.parent
_DEFAULT_CREDS = (
    _PROJECT_ROOT / "applications" / "authentication_service" / "credentials.toml"
)


def _query_credentials(host: str, port: int, username: str, password: str,
                        db_name: str, *, table_prefix: str) -> list[dict]:
    firm_table    = f"{table_prefix}firm"
    comp_id_table = f"{table_prefix}comp_id"
    permission_table = f"{table_prefix}comp_id_gateway_permission"
    inner_sql = (
        f"SELECT ci.comp_id, ci.stored_key, ci.server_key, ci.salt, ci.iterations, "
        f"       ci.cancel_on_disconnect_enabled, ci.cancel_on_disconnect_grace_period_seconds, "
        f"       ci.max_place_per_second, ci.max_amend_per_second, ci.max_cancel_per_second, ci.firm_id, "
        # The kinds of gateway the comp id may log on to, as one comma-separated text, in order so that the file is the
        # same from one export to the next. Empty when the comp id has none.
        f"       COALESCE((SELECT string_agg(p.gateway_type, ',' ORDER BY p.gateway_type) "
        f"                 FROM {permission_table} p WHERE p.comp_id = ci.comp_id AND p.enabled), '') "
        f"FROM {comp_id_table} ci "
        f"JOIN {firm_table} f ON ci.firm_id = f.firm_id "
        f"WHERE ci.enabled = true "
        f"  AND f.enabled  = true "
        f"  AND ci.locked  = false "
        f"ORDER BY ci.comp_id"
    )
    # COPY TO STDOUT WITH (FORMAT CSV) has been available since PostgreSQL 8,
    # unlike psql --csv which was added in PostgreSQL 12.
    sql = f"COPY ({inner_sql}) TO STDOUT WITH (FORMAT CSV)"
    env = {**os.environ, "PGPASSWORD": password}
    result = subprocess.run(
        ["psql",
         "--host", host, "--port", str(port),
         "--username", username, "--dbname", db_name,
         "--command", sql],
        capture_output=True, text=True, check=True, env=env,
    )
    reader = csv.DictReader(
        io.StringIO(result.stdout),
        fieldnames=["comp_id", "stored_key", "server_key", "salt", "iterations",
                    "cancel_on_disconnect_enabled", "cancel_on_disconnect_grace_period_seconds",
                    "max_place_per_second", "max_amend_per_second", "max_cancel_per_second", "firm_id",
                    "gateway_types"],
    )
    return list(reader)


def _query_firm_shares(host: str, port: int, username: str, password: str,
                       db_name: str, *, table_prefix: str) -> list[dict]:
    """Each enabled firm and its share of the record of command identifiers; an empty share means the default."""
    firm_table = f"{table_prefix}firm"
    inner_sql = (
        f"SELECT f.firm_id, f.most_new_orders_in_a_day "
        f"FROM {firm_table} f "
        f"WHERE f.enabled = true "
        f"ORDER BY f.firm_id"
    )
    sql = f"COPY ({inner_sql}) TO STDOUT WITH (FORMAT CSV)"
    env = {**os.environ, "PGPASSWORD": password}
    result = subprocess.run(
        ["psql",
         "--host", host, "--port", str(port),
         "--username", username, "--dbname", db_name,
         "--command", sql],
        capture_output=True, text=True, check=True, env=env,
    )
    reader = csv.DictReader(io.StringIO(result.stdout), fieldnames=["firm_id", "most_new_orders_in_a_day"])
    return list(reader)


def write_firm_shares_toml(path: Path, firms: list[dict], rows: list[dict]) -> None:
    """Write the file the leading sequencer reads at start: each firm's share, and each comp id's firm.

    It holds no password material, which is why it is a file of its own rather than part of credentials.toml
    (docs/availability/the_record_of_commands_never_stops_trading.md, section 5).
    """
    lines = [
        "# Each firm's share of the record of command identifiers, and the firm of each comp id, for the\n",
        "# leading sequencer. Generated by db/export_credentials.py -- do not edit by hand.\n",
        "#\n",
        "# A firm's share is the most new orders its comp ids together may place in one trading day. A\n",
        "# firm with no most_new_orders_in_a_day has the default, [commands] default_firm_new_orders_in_a_day.\n",
        "# A comp id this file does not name counts as a firm of its own, with the default share.\n",
        "# See docs/availability/the_record_of_commands_never_stops_trading.md, section 5.\n",
        "\n",
    ]
    for firm in firms:
        lines.append("[[firm]]\n")
        lines.append(f'firm_id = "{firm["firm_id"]}"\n')
        if firm.get("most_new_orders_in_a_day", "") != "":
            lines.append(f"most_new_orders_in_a_day = {int(firm['most_new_orders_in_a_day'])}\n")
        lines.append("\n")
    for row in rows:
        lines.append("[[comp_id]]\n")
        lines.append(f'comp_id = "{row["comp_id"]}"\n')
        lines.append(f'firm_id = "{row["firm_id"]}"\n')
        lines.append("\n")
    path.parent.mkdir(parents=True, exist_ok=True)
    tmp = path.with_suffix(".tmp")
    tmp.write_text("".join(lines), encoding="utf-8")
    tmp.replace(path)


def gateway_types_toml(joined: str) -> str:
    """The TOML list of the gateway types in @p joined, which names them separated by commas, as the query gives them:
    for example '["drop_copy", "order"]', or '[]' when @p joined is empty."""
    names = [name for name in joined.split(",") if name]
    return "[" + ", ".join(f'"{name}"' for name in names) + "]"


def write_credentials_toml(path: Path, rows: list[dict]) -> None:
    """Writes the authentication service's credentials file at @p path from @p rows, one credential for each comp id the
    query returned, with its session settings and the kinds of gateway it may log on to."""
    lines = [
        "# SCRAM-SHA-256 credentials for the authentication service.\n",
        "#\n",
        "# Generated by db/export_credentials.py — do not edit by hand.\n",
        "# Re-run whenever credentials change in the database.\n",
        "#\n",
        "#   comp_id    -- identity string sent in AuthenticationRequest\n",
        "#   stored_key -- hex SHA-256(HMAC-SHA-256(SaltedPassword, \"Client Key\"))\n",
        "#   server_key -- hex HMAC-SHA-256(SaltedPassword, \"Server Key\")\n",
        "#   salt       -- hex random salt used during PBKDF2 derivation\n",
        "#   iterations -- PBKDF2 iteration count\n",
        "#\n",
        "# Cancel-on-disconnect, per comp id.\n",
        "#\n",
        "#   cancel_on_disconnect_enabled       -- always written; false leaves resting orders\n",
        "#                                         alone when a session is lost\n",
        "#   cancel_on_disconnect_grace_period  -- how long they wait for a reconnect first;\n",
        "#                                         left out when the comp id has no grace period\n",
        "#                                         of its own, so that the gateway's own grace\n",
        "#                                         period applies; 0 means cancel immediately\n",
        "#\n",
        "# The kinds of gateway the comp id may log on to, from the comp_id_gateway_permission\n",
        "# table: \"order\" for the FIX and binary order gateways, \"drop_copy\" for the drop\n",
        "# copy service. Always written; an empty list means the comp id may log on nowhere.\n",
        "#\n",
        "#   gateway_types\n",
        "#\n",
        "# Gateway throttles, per comp id: the most commands of each kind that one session\n",
        "# may send in any one second. Always written; 0 means no limit, and the largest\n",
        "# permitted value is 100000.\n",
        "#\n",
        "#   max_place_per_second  -- new orders\n",
        "#   max_amend_per_second  -- amends to open orders\n",
        "#   max_cancel_per_second -- cancels of open orders\n",
        "\n",
    ]
    for row in rows:
        lines.append("[[credential]]\n")
        lines.append(f'comp_id    = "{row["comp_id"]}"\n')
        lines.append(f'stored_key = "{row["stored_key"]}"\n')
        lines.append(f'server_key = "{row["server_key"]}"\n')
        lines.append(f'salt       = "{row["salt"]}"\n')
        lines.append(f'iterations = {row["iterations"]}\n')
        # The column is NOT NULL, so every row has it, and the authentication service refuses a credential without it.
        lines.append(f"cancel_on_disconnect_enabled = {'true' if row['cancel_on_disconnect_enabled'] == 't' else 'false'}\n")
        # COPY renders a SQL NULL as the empty string, which is how "this comp id has no grace period of its own" arrives
        # here. Only a row that set one gets a key written, so an absent key means the gateway's grace period, not zero.
        grace = row.get("cancel_on_disconnect_grace_period_seconds", "")
        if grace != "":
            lines.append(f'cancel_on_disconnect_grace_period = "{int(grace)}s"\n')
        # The throttle columns are NOT NULL with a default of 0, so every row has all three, and
        # they are written even when 0: the authentication service then never has to guess.
        lines.append(f"max_place_per_second = {int(row['max_place_per_second'])}\n")
        lines.append(f"max_amend_per_second = {int(row['max_amend_per_second'])}\n")
        lines.append(f"max_cancel_per_second = {int(row['max_cancel_per_second'])}\n")
        lines.append(f"gateway_types = {gateway_types_toml(row.get('gateway_types', ''))}\n")
        lines.append("\n")

    # Atomic write: temp file then rename so the auth service never sees
    # a partial file if it re-reads credentials.
    path.parent.mkdir(parents=True, exist_ok=True)
    tmp = path.with_suffix(".tmp")
    tmp.write_text("".join(lines), encoding="utf-8")
    tmp.replace(path)


def main() -> None:
    """Reads the arguments, then writes the authentication service's credentials file from the database, and the file of
    firms' shares when one is asked for."""
    parser = argparse.ArgumentParser(
        description=__doc__,
        formatter_class=argparse.RawDescriptionHelpFormatter,
    )
    parser.add_argument(
        "--credentials-file", type=Path, default=_DEFAULT_CREDS,
        metavar="PATH",
        help=f"credentials.toml to write (default: {_DEFAULT_CREDS})",
    )
    parser.add_argument(
        "--firm-shares-file", type=Path, default=None, metavar="PATH",
        help="also write each firm's share of the record of command identifiers, and each comp id's firm, to this "
             "file, which the leading sequencer reads at start (default: not written)",
    )
    parser.add_argument(
        "--db-host", default=DEFAULT_DB_HOST,
        help=f"PostgreSQL host (default: {DEFAULT_DB_HOST})",
    )
    parser.add_argument(
        "--db-port", type=int, default=DEFAULT_DB_PORT,
        help=f"PostgreSQL port (default: {DEFAULT_DB_PORT})",
    )
    parser.add_argument(
        "--db-name", default=DEFAULT_DB_NAME,
        help=f"Database name (default: {DEFAULT_DB_NAME})",
    )
    parser.add_argument(
        "--db-user", default=DEFAULT_DB_USER,
        help=f"Database role to connect as (default: {DEFAULT_DB_USER})",
    )
    parser.add_argument(
        "--table-prefix", default=DEFAULT_TABLE_PREFIX,
        help=f"Table prefix (default: {DEFAULT_TABLE_PREFIX})",
    )
    args = parser.parse_args()

    password = os.environ.get(DEFAULT_APP_PASS_ENV, DEFAULT_DEV_PASSWORD)

    print("=== export credentials ===")
    print(f"  source  : {args.db_host}:{args.db_port}/{args.db_name}"
          f"  (user: {args.db_user})")
    print(f"  password: from {DEFAULT_APP_PASS_ENV}" + (
        "" if DEFAULT_APP_PASS_ENV in os.environ else " (not set — using dev default)"))
    print(f"  output  : {args.credentials_file}")
    print()

    print("--- Querying database ---")
    rows = _query_credentials(
        args.db_host, args.db_port, args.db_user, password,
        args.db_name, table_prefix=args.table_prefix,
    )
    print(f"  found {len(rows)} active credential(s)")
    for row in rows:
        print(f"    {row['comp_id']}")
    print()

    if not rows:
        print("warning: no credentials to export — output file will contain no entries",
              file=sys.stderr)

    print("--- Writing credentials file ---")
    write_credentials_toml(args.credentials_file, rows)
    print(f"  written: {args.credentials_file}")
    print()

    if args.firm_shares_file is not None:
        print("--- Writing firm shares file ---")
        firms = _query_firm_shares(args.db_host, args.db_port, args.db_user, password, args.db_name, table_prefix=args.table_prefix)
        write_firm_shares_toml(args.firm_shares_file, firms, rows)
        print(f"  {len(firms)} firm(s), {len(rows)} comp id(s): {args.firm_shares_file}")
        print()
    print("=== Done ===")


if __name__ == "__main__":
    try:
        main()
    except subprocess.CalledProcessError as exc:
        print(f"\nerror: command failed with exit code {exc.returncode}", file=sys.stderr)
        if exc.stderr:
            print(exc.stderr, file=sys.stderr)
        sys.exit(exc.returncode)

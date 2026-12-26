# Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
# SPDX-License-Identifier: Apache-2.0
"""
scram_credentials.py -- writes a member's SCRAM credential into the authentication service's credentials file, for the
scripts that start the venue and log members on to it: perf_run.py, callgrind_run.py and ha_test.py.

Each of those scripts exports the credentials from the database first, with db/export_credentials.py, and then writes
the credential of each comp id its own clients log on with, so that a run authenticates whatever the database holds
for those comp ids. ha_test.py, for example, gives the member comp ids CLIENT and CLIENT-RECOVERY a password of its
own, and perf_run.py gives its load clients' comp ids another.
"""

from __future__ import annotations

import hashlib
import hmac
import re
import secrets
from pathlib import Path

# The number of times PBKDF2 applies its hash to derive the salted password, as the authentication service expects.
SCRAM_ITERATIONS = 4096

# The settings of a credential that write_scram_credential writes, and therefore replaces. Any other setting a comp
# id's credential already has, such as cancel_on_disconnect_enabled, which db/export_credentials.py writes from the
# database, is carried across unchanged: dropping it would make the gateway use its default for that comp id, and a
# test that checks the setting would then report a fault in the venue that is really in the script.
_SCRAM_SETTINGS = ("comp_id", "stored_key", "server_key", "salt", "iterations")

# The settings every credential must give besides its SCRAM ones and its gateway types, with what the database gives a new
# comp id: its orders cancelled when a session is lost, and no limit on the commands of each kind one session may send.
_REQUIRED_SETTINGS = (("cancel_on_disconnect_enabled", "true"), ("max_place_per_second", "0"), ("max_amend_per_second", "0"),
                      ("max_cancel_per_second", "0"))


def _settings_to_keep(credential: str) -> list[str]:
    """The lines of the existing credential @p credential that set something other than the SCRAM settings."""
    kept = []
    for line in credential.splitlines():
        stripped = line.strip()
        if not stripped:
            continue
        key = stripped.split("=", 1)[0].strip()
        if key and key not in _SCRAM_SETTINGS:
            kept.append(line.rstrip() + "\n")
    return kept


def _is_credential_for(credential: str, comp_id: str) -> bool:
    """Whether the text of one credential, @p credential, is the credential of @p comp_id."""
    return f'comp_id    = "{comp_id}"' in credential or f'comp_id = "{comp_id}"' in credential


def _scram_settings(comp_id: str, password: str) -> str:
    """The [[credential]] line and the SCRAM settings of a credential for @p comp_id with @p password, with a new random
    salt."""
    salt = secrets.token_bytes(16)
    salted_password = hashlib.pbkdf2_hmac("sha256", password.encode("utf-8"), salt, SCRAM_ITERATIONS)
    client_key = hmac.new(salted_password, b"Client Key", hashlib.sha256).digest()
    stored_key = hashlib.sha256(client_key).digest()
    server_key = hmac.new(salted_password, b"Server Key", hashlib.sha256).digest()
    return (
        f"[[credential]]\n"
        f"comp_id    = \"{comp_id}\"\n"
        f"stored_key = \"{stored_key.hex()}\"\n"
        f"server_key = \"{server_key.hex()}\"\n"
        f"salt       = \"{salt.hex()}\"\n"
        f"iterations = {SCRAM_ITERATIONS}\n"
    )


def write_scram_credential(credentials_file: Path, comp_id: str, password: str, gateway_types: tuple[str, ...] = ("order",)) -> None:
    """Writes into @p credentials_file a SCRAM-SHA-256 credential for @p comp_id with @p password, with a new random salt.

    A credential the file already holds for @p comp_id is replaced, keeping its settings other than the SCRAM ones,
    including its throttle limits and the kinds of gateway it may log on to, which the database export wrote. A comp id
    the file does not hold yet is given @p gateway_types, by default only the order gateways, and what the database gives a
    new comp id for the other required settings: cancel-on-disconnect on, and throttle limits of 0, meaning no limit. The
    authentication service refuses a credential that leaves out any of them. The credentials
    of every other comp id are left as they are. The file is created if it does not exist.
    """
    new_credential = _scram_settings(comp_id, password)

    existing = credentials_file.read_text(encoding="utf-8") if credentials_file.is_file() else ""
    # The text before the first credential, then the text of each credential after its [[credential]] line.
    header, *credentials = re.split(r"\[\[credential\]\]", existing)
    kept: list[str] = []
    for credential in credentials:
        if _is_credential_for(credential, comp_id):
            kept = _settings_to_keep(credential)
            break
    for name, value in _REQUIRED_SETTINGS:
        if not any(line.strip().split("=", 1)[0].strip() == name for line in kept):
            kept.append(f"{name} = {value}\n")
    if not any(line.strip().startswith("gateway_types") for line in kept):
        kept.append("gateway_types = [" + ", ".join(f'"{name}"' for name in gateway_types) + "]\n")
    new_credential += "".join(kept)
    others = "".join(f"[[credential]]{credential}" for credential in credentials if not _is_credential_for(credential, comp_id))
    credentials_file.write_text(header + others + new_credential, encoding="utf-8")

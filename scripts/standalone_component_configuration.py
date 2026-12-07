# Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
# SPDX-License-Identifier: Apache-2.0
"""
standalone_component_configuration.py -- configurations for tests that start a component of the venue on its own, in a
temporary directory of the test's own, rather than through a deployed installation.

auth_service_test.py and fix_capture_test.py both start the authentication service this way, and fix_capture_test.py
starts a FIX order gateway too. This module writes what they need: the authentication service's configuration and
credentials file, a self-signed certificate for its listener for administrators, and the sections every component's
configuration has, with the processor registry kept in the test's directory.
"""

from __future__ import annotations

import subprocess
from pathlib import Path

# The members every such test's authentication service knows, each with the same stored credential.
TEST_COMP_IDS = ["TEST_GATEWAY", "GATEWAY_ALPHA", "GATEWAY_BETA", "CLIENT_ONE", "CLIENT_TWO", "CLIENT_THREE"]

# The stored SCRAM credential for the password STUB_PASSWORD: the stored key and the server key derived from it with
# STUB_SALT over STUB_ITERATIONS rounds, each written in hexadecimal.
STUB_PASSWORD = "stubpassword"
STUB_STORED_KEY = "e0eaf13bf630627621a7f47e378fb8c62c5b4bb709d42767d0193dc537f34be2"
STUB_SERVER_KEY = "c016b7864891fe5bad757b60de234df09dde5a4be4deb015e158ca1aae9bec7d"
STUB_SALT = "0102030405060708090a0b0c0d0e0f10"
STUB_ITERATIONS = 4096


def credential_block(comp_id: str) -> str:
    """The credentials file's entry for @p comp_id, with the stored credential for STUB_PASSWORD, permitted to log on to
    the order gateways and the drop copy service, so that a test of any one component can log on to it."""
    return (f'[[credential]]\n'
            f'comp_id    = "{comp_id}"\n'
            f'stored_key = "{STUB_STORED_KEY}"\n'
            f'server_key = "{STUB_SERVER_KEY}"\n'
            f'salt       = "{STUB_SALT}"\n'
            f'iterations = {STUB_ITERATIONS}\n'
            f'gateway_types = ["order", "drop_copy"]\n')


def generate_self_signed_certificate(directory: Path, organisation: str) -> tuple[Path, Path]:
    """Writes a self-signed certificate for localhost, valid for one day, and its private key into @p directory, with
    @p organisation as the certificate's organisation, and returns the certificate's path and the key's."""
    certificate_path = directory / "test_admin.crt"
    key_path = directory / "test_admin.key"
    subprocess.run(["openssl", "req", "-x509", "-newkey", "rsa:2048", "-keyout", str(key_path), "-out", str(certificate_path),
                    "-days", "1", "-nodes", "-subj", f"/CN=localhost/O={organisation}"],
                   check=True, capture_output=True)
    return certificate_path, key_path


def common_sections(directory: Path) -> str:
    """The sections every component's configuration has: its logging, its reactor and its two queue pools, for a
    component started by a test in @p directory."""
    return (f'[logging]\n'
            f'applog_level     = "debug"\n'
            f'syslog_level     = "critical"\n'
            f'mode             = "none"\n'
            f'max_file_size    = 10240000\n'
            f'max_backup_files = 10\n'
            f'\n'
            f'[reactor]\n'
            f'cpu_pinning_enabled = false\n'
            f'cpu_pinning_reserve_cpu0 = true\n'
            f'# In this test run\'s own temp directory, never the deployed install tree:\n'
            f'# a test must not contend with a running system for the registry lock.\n'
            f'cpu_registry_shm_path = "{directory / "cpu_registry"}"\n'
            f'cpu_registry_lock_file = "{directory / "cpu_registry.lock"}"\n'
            f'connect_retry_warning_interval = "15m"\n'
            f'\n'
            f'[event_queue_pool]\n'
            f'objects_per_slab = 64\n'
            f'initial_slabs    = 1\n'
            f'\n'
            f'[command_queue_pool]\n'
            f'objects_per_slab = 64\n'
            f'initial_slabs    = 1\n')


def end_of_day_section(directory: Path, component: str) -> str:
    """The end of day section for @p component started by a test in @p directory: its last trading state file, in that
    directory, so that a test never reads or writes the state of a deployed component."""
    return (f'[end_of_day]\n'
            f'last_state_file = "{directory / (component + ".last_state")}"\n')


def no_technical_events_section() -> str:
    """The technical events section naming no publisher. A component started on its own by a test has no matching
    engine publisher to subscribe to; an empty host tells it not to connect, and its port is then not used."""
    return ('[technical_events]\n'
            'primary_host   = ""\n'
            'primary_port   = 0\n'
            'secondary_host = ""\n'
            'secondary_port = 0\n')


def write_authentication_service_toml(path: Path, listen_port: int, admin_port: int, certificate_path: Path | None,
                                      key_path: Path | None, *, connection_inactivity_limit: str = "600s") -> None:
    """Writes the authentication service's configuration to @p path, and its credentials file, for every member in
    TEST_COMP_IDS, beside it.

    The service listens for gateways on @p listen_port and for administrators, over TLS with @p certificate_path and
    @p key_path, on @p admin_port. Its loader requires the administrators' section even when a test never connects to
    it, so a test that does not gives no certificate, and the paths are left empty. @p connection_inactivity_limit is
    how long a gateway's connection may stay silent, as the configuration writes a duration; the service requires it,
    and its default is the deployed configuration's "600s"."""
    credentials_path = path.parent / "credentials.toml"
    credentials_path.write_text("".join(credential_block(comp_id) + "\n" for comp_id in TEST_COMP_IDS))
    path.write_text(f'credentials_file = "{credentials_path}"\n'
                    f'\n'
                    f'[network]\n'
                    f'listen_host = "127.0.0.1"\n'
                    f'listen_port = {listen_port}\n'
                    f'connection_inactivity_limit = "{connection_inactivity_limit}"\n'
                    f'\n'
                    f'[admin]\n'
                    f'listen_port                    = {admin_port}\n'
                    f'tls_certificate_path           = "{certificate_path or ""}"\n'
                    f'tls_private_key_path           = "{key_path or ""}"\n'
                    f'tls_ca_path                    = ""\n'
                    f'tls_require_client_certificate = false\n'
                    f'\n'
                    + common_sections(path.parent)
                    + '\n' + no_technical_events_section()
                    + '\n' + end_of_day_section(path.parent, "authentication_service"))

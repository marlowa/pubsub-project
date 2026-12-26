# Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
# SPDX-License-Identifier: Apache-2.0
"""
standalone_component_configuration.py -- configurations for tests that start a component of the venue on its own, in a
temporary directory of the test's own, rather than through a deployed installation.

auth_service_test.py and fix_capture_test.py both start the authentication service this way, and fix_capture_test.py
starts a FIX order gateway too. This module writes what they need: the authentication service's configuration and
credentials file, the certificates of its listener for administrators and of the clients that connect to it, and the
sections every component's configuration has, with the processor registry kept in the test's directory.
"""

from __future__ import annotations

from dataclasses import dataclass
from pathlib import Path

from certificates import generate_certificate_authority, generate_signed_certificate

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
    """The credentials file's entry for @p comp_id, with the stored credential for STUB_PASSWORD, its orders cancelled
    when a session is lost, no throttle limits,
    and permitted to log on to the order gateways and the drop copy service, so that a test of any one component can log
    on to it."""
    return (f'[[credential]]\n'
            f'comp_id    = "{comp_id}"\n'
            f'stored_key = "{STUB_STORED_KEY}"\n'
            f'server_key = "{STUB_SERVER_KEY}"\n'
            f'salt       = "{STUB_SALT}"\n'
            f'iterations = {STUB_ITERATIONS}\n'
            f'cancel_on_disconnect_enabled = true\n'
            f'max_place_per_second = 0\n'
            f'max_amend_per_second = 0\n'
            f'max_cancel_per_second = 0\n'
            f'gateway_types = ["order", "drop_copy"]\n')


@dataclass(frozen=True)
class AdministrationCertificates:
    """The certificates of a test's authentication service's listener for administration, and of its clients.

    The service accepts only a client whose certificate the authority signed, as the deployed service accepts only one
    the operator's certificate authority signed, because a client that connects can set any member's password. The
    operator's certificate is such a client's; the stranger's was signed by another authority, and must be refused.
    The service's certificate names localhost and 127.0.0.1, so a client can check that it reached the right host."""
    authority: Path
    service_certificate: Path
    service_key: Path
    operator_certificate: Path
    operator_key: Path
    stranger_certificate: Path
    stranger_key: Path


def generate_administration_certificates(directory: Path) -> AdministrationCertificates:
    """Makes, in @p directory, an authority standing in for the operator's certificate authority, the service's and an
    operator's certificates signed by it, and a stranger's certificate signed by another authority."""
    certificates = AdministrationCertificates(
        authority=directory / "operator_ca.crt",
        service_certificate=directory / "admin.crt", service_key=directory / "admin.key",
        operator_certificate=directory / "operator.crt", operator_key=directory / "operator.key",
        stranger_certificate=directory / "stranger.crt", stranger_key=directory / "stranger.key")
    authority_key = directory / "operator_ca.key"
    generate_certificate_authority(certificates.authority, authority_key, "test operator certificate authority")
    generate_signed_certificate(certificates.service_certificate, certificates.service_key, "authentication service",
                                ["basicConstraints=CA:FALSE", "keyUsage=critical,digitalSignature,keyEncipherment", "extendedKeyUsage=serverAuth",
                                 "subjectAltName=DNS:localhost,IP:127.0.0.1"],
                                certificates.authority, authority_key=authority_key)
    generate_signed_certificate(certificates.operator_certificate, certificates.operator_key, "operator",
                                ["basicConstraints=CA:FALSE", "keyUsage=critical,digitalSignature,keyEncipherment", "extendedKeyUsage=clientAuth"],
                                certificates.authority, authority_key=authority_key)
    stranger_authority = directory / "stranger_ca.crt"
    stranger_authority_key = directory / "stranger_ca.key"
    generate_certificate_authority(stranger_authority, stranger_authority_key, "a certificate authority the service does not trust")
    generate_signed_certificate(certificates.stranger_certificate, certificates.stranger_key, "stranger",
                                ["basicConstraints=CA:FALSE", "keyUsage=critical,digitalSignature,keyEncipherment", "extendedKeyUsage=clientAuth"],
                                stranger_authority, authority_key=stranger_authority_key)
    return certificates


def common_sections(directory: Path, *, more_reactor_settings: str) -> str:
    """The sections every component's configuration has: its logging, its reactor, its two queue pools and its
    metrics, switched off, for a component started by a test in @p directory.

    @p more_reactor_settings holds the lines of the reactor settings that only some components read, such as the FIX
    order gateway's limits on what may wait to be sent, so that each component's file holds what it reads and no
    more; an empty string for a component that reads none of them."""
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
            f'{more_reactor_settings}'
            f'\n'
            f'[event_queue_pool]\n'
            f'objects_per_slab = 64\n'
            f'initial_slabs    = 1\n'
            f'\n'
            f'[command_queue_pool]\n'
            f'objects_per_slab = 64\n'
            f'initial_slabs    = 1\n'
            f'\n'
            f'[metrics]\n'
            f'enabled     = false\n'
            f'application = "venue"\n'
            f'component   = "standalone_test"\n'
            f'listen_host = "127.0.0.1"\n'
            f'listen_port = 0\n')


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


def write_authentication_service_toml(path: Path, listen_port: int, admin_port: int, certificates: AdministrationCertificates, *,
                                      connection_inactivity_limit: str = "600s") -> None:
    """Writes the authentication service's configuration to @p path, and its credentials file, for every member in
    TEST_COMP_IDS, beside it.

    The service listens for gateways on @p listen_port and for administrators, over TLS with the service's certificate
    in @p certificates, on @p admin_port, and accepts only an administrator whose certificate their authority signed.
    Its loader requires the administrators' section even when a test never connects to it. @p connection_inactivity_limit is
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
                    f'tls_certificate_path           = "{certificates.service_certificate}"\n'
                    f'tls_private_key_path           = "{certificates.service_key}"\n'
                    f'tls_ca_path                    = "{certificates.authority}"\n'
                    f'\n'
                    + common_sections(path.parent, more_reactor_settings="")
                    + '\n' + no_technical_events_section()
                    + '\n' + end_of_day_section(path.parent, "authentication_service"))

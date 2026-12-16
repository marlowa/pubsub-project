#!/usr/bin/env python3
# Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
# SPDX-License-Identifier: Apache-2.0
"""
kerberos_server.py -- runs a Kerberos server of its own, for tests.

A Kerberos server, also called a key distribution centre, knows a key for each program, and gives a program that proves it has its
key a ticket that other programs accept. This one needs no special permission: it listens on a port of this machine only, and
everything about it is under one directory. It neither reads nor changes the machine's own settings in /etc/krb5.conf.

It needs MIT Kerberos: the packages krb5-kdc, krb5-admin-server and krb5-user on Mint, and krb5-server and krb5-workstation on
Rocky 8.

kafka_recorder_test.py imports it. It does nothing when run.
"""

from __future__ import annotations

import argparse
import contextlib
import os
import shutil
import subprocess
import time
from collections.abc import Iterator
from pathlib import Path

REALM = "PUBSUB.TEST"
# The name of the file, in the server's directory, that tells a program where the server is. Java reads it as well as Kerberos itself.
SETTINGS_FILE = "krb5.conf"


class KerberosError(Exception):
    """The server could not be set up, with the reason."""


def _program(name: str) -> str:
    """Where a program of MIT Kerberos is. Those for an administrator are in directories that are not on every user's PATH."""
    found = shutil.which(name, path=f"{os.environ.get('PATH', '')}:/usr/sbin:/sbin")
    if found is None:
        raise KerberosError(f"there is no program {name}: install krb5-kdc, krb5-admin-server and krb5-user on Mint, or krb5-server and "
                            f"krb5-workstation on Rocky 8")
    return found


class KerberosServer:
    """One Kerberos server, whose tickets last ticket_seconds."""

    def __init__(self, directory: Path, port: int, ticket_seconds: int) -> None:
        self._directory = directory
        directory.mkdir(parents=True)
        self.settings_file = directory / SETTINGS_FILE
        # No name of a machine is looked up or added to, so that "localhost" stays that. TCP is used because the server is on this machine.
        self.settings_file.write_text(
            f"[libdefaults]\n default_realm = {REALM}\n dns_lookup_realm = false\n dns_lookup_kdc = false\n"
            f" dns_canonicalize_hostname = false\n rdns = false\n qualify_shortname = \"\"\n udp_preference_limit = 1\n"
            f"[realms]\n {REALM} = {{\n  kdc = 127.0.0.1:{port}\n }}\n", encoding="utf-8")
        server_settings = directory / "kdc.conf"
        server_settings.write_text(
            f"[realms]\n {REALM} = {{\n  database_name = {directory}/principal\n  key_stash_file = {directory}/stash\n"
            f"  acl_file = {directory}/acl\n  kdc_listen = 127.0.0.1:{port}\n  kdc_tcp_listen = 127.0.0.1:{port}\n"
            f"  max_life = {ticket_seconds}s\n }}\n", encoding="utf-8")
        self._environment = {**os.environ, "KRB5_CONFIG": str(self.settings_file), "KRB5_KDC_PROFILE": str(server_settings)}
        self._run("kdb5_util", "create", "-s", "-r", REALM, "-P", "a password for tests only")

    def add_principal(self, name: str) -> None:
        """Gives the server a program to know, with a key nobody has yet."""
        self._run("kadmin.local", "-q", f"addprinc -randkey {name}")

    def write_key(self, name: str, keytab: Path) -> None:
        """Makes a new key for a program and writes it to a file. The keys written for it before stop working."""
        self._run("kadmin.local", "-q", f"ktadd -k {keytab} {name}")
        if not keytab.is_file():
            raise KerberosError(f"no key was written for {name}")

    @contextlib.contextmanager
    def running(self) -> Iterator[None]:
        """Starts the server, waits until it has its port, and stops it at the end."""
        output_file = self._directory / "server.out"
        command = [_program("krb5kdc"), "-n", "-P", str(self._directory / "server.pid")]
        with open(output_file, "wb") as output, subprocess.Popen(command, env=self._environment, stdout=output, stderr=output) as process:
            try:
                deadline = time.monotonic() + 10
                while "starting..." not in output_file.read_text(encoding="utf-8"):
                    if process.poll() is not None or time.monotonic() > deadline:
                        raise KerberosError(f"the Kerberos server did not start; see {output_file}")
                    time.sleep(0.05)
                yield
            finally:
                process.terminate()

    def _run(self, program: str, *arguments: str) -> None:
        result = subprocess.run([_program(program), *arguments], env=self._environment, check=False, capture_output=True, text=True)
        if result.returncode != 0:
            raise KerberosError(f"{program} failed: {result.stderr.strip()}")


def main() -> None:
    """Says what this module is."""
    argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter).parse_args()


if __name__ == "__main__":
    main()

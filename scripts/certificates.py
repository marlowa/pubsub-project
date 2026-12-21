# Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
# SPDX-License-Identifier: Apache-2.0
"""Makes certificate authorities, and certificates they sign, with the openssl command. scripts/deploy.py uses it for the certificates
of operators, and scripts/development_kafka.py for those of the development environment's Kafka."""

from __future__ import annotations

import os
import secrets
import subprocess
from pathlib import Path


# The configuration openssl req is given to make a certificate authority. It names every extension the authority has, once each.
# Without a configuration of its own, openssl req -x509 takes the system's, whose default section of extensions for a certificate
# authority already holds basicConstraints. OpenSSL 1.1, the version Red Hat 8 and Rocky 8 have, then adds a second basicConstraints
# for an -addext that names it, and Java, and so Kafka, refuses a certificate with an extension given twice.
_AUTHORITY_CONFIGURATION = """[req]
distinguished_name = authority_name
x509_extensions = authority_extensions
prompt = no

[authority_name]

[authority_extensions]
basicConstraints = critical,CA:TRUE
keyUsage = critical,keyCertSign,cRLSign
subjectKeyIdentifier = hash
authorityKeyIdentifier = keyid:always
"""


def generate_certificate_authority(certificate_path: Path, key_path: Path, common_name: str) -> None:
    """Make a self-signed certificate authority named common_name, whose key signs other certificates."""
    configuration_path = certificate_path.with_suffix(".cnf")
    try:
        configuration_path.write_text(_AUTHORITY_CONFIGURATION, encoding="utf-8")
        subprocess.run(
            [
                "openssl", "req", "-x509",
                "-config", str(configuration_path),
                "-newkey", "rsa:2048", "-nodes",
                "-keyout", str(key_path),
                "-out",    str(certificate_path),
                "-days",   "3650",
                "-subj",   f"/CN={common_name}",
            ],
            check=True,
            capture_output=True,
        )
        os.chmod(key_path, 0o600)
    finally:
        configuration_path.unlink(missing_ok=True)


def generate_signed_certificate(certificate_path: Path, key_path: Path, common_name: str, extensions: list[str],
                                authority_certificate: Path, *, authority_key: Path) -> None:
    """Make a key and a certificate for it signed by the certificate authority, with the X.509 extensions given."""
    request_path = certificate_path.with_suffix(".csr")
    extensions_path = certificate_path.with_suffix(".ext")
    try:
        subprocess.run(
            ["openssl", "req", "-newkey", "rsa:2048", "-nodes", "-keyout", str(key_path), "-out", str(request_path), "-subj", f"/CN={common_name}"],
            check=True,
            capture_output=True,
        )
        extensions_path.write_text("\n".join(extensions) + "\n", encoding="utf-8")
        subprocess.run(
            [
                "openssl", "x509", "-req",
                "-in",       str(request_path),
                "-CA",       str(authority_certificate),
                "-CAkey",    str(authority_key),
                "-set_serial", str(secrets.randbits(63)),
                "-days",     "3650",
                "-extfile",  str(extensions_path),
                "-out",      str(certificate_path),
            ],
            check=True,
            capture_output=True,
        )
        os.chmod(key_path, 0o600)
    finally:
        request_path.unlink(missing_ok=True)
        extensions_path.unlink(missing_ok=True)

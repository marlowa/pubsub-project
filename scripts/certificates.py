# Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
# SPDX-License-Identifier: Apache-2.0
"""Makes certificate authorities, and certificates they sign, with the openssl command. scripts/deploy.py uses it for the certificates
of operators, and scripts/development_kafka.py for those of the development environment's Kafka."""

from __future__ import annotations

import os
import secrets
import subprocess
from pathlib import Path


def generate_certificate_authority(certificate_path: Path, key_path: Path, common_name: str) -> None:
    """Make a self-signed certificate authority named common_name, whose key signs other certificates."""
    subprocess.run(
        [
            "openssl", "req", "-x509",
            "-newkey", "rsa:2048", "-nodes",
            "-keyout", str(key_path),
            "-out",    str(certificate_path),
            "-days",   "3650",
            "-subj",   f"/CN={common_name}",
            "-addext", "basicConstraints=critical,CA:TRUE",
            "-addext", "keyUsage=critical,keyCertSign,cRLSign",
        ],
        check=True,
        capture_output=True,
    )
    os.chmod(key_path, 0o600)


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

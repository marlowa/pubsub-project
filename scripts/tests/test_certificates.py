# Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
# SPDX-License-Identifier: Apache-2.0
"""Tests of scripts/certificates.py: a certificate authority it makes has each extension once and may sign certificates, and a
certificate it signs is verified against it."""

from __future__ import annotations

import re
import subprocess
from pathlib import Path

import certificates


def _extensions(certificate: Path) -> list[str]:
    text = subprocess.run(["openssl", "x509", "-in", str(certificate), "-noout", "-text"], check=True, capture_output=True, text=True).stdout
    return re.findall(r"^\s+X509v3 ([A-Za-z ]+?):", text, re.M)


def test_an_authority_names_each_extension_once(tmp_path: Path) -> None:
    """Java, and so Kafka, refuses a certificate that gives an extension twice, which OpenSSL 1.1 made by default."""
    certificates.generate_certificate_authority(tmp_path / "authority.crt", tmp_path / "authority.key", "test authority")
    extensions = _extensions(tmp_path / "authority.crt")
    assert sorted(extensions) == sorted(set(extensions)), extensions
    assert "Basic Constraints" in extensions and "Key Usage" in extensions


def test_an_authority_is_one_and_leaves_nothing_beside_it(tmp_path: Path) -> None:
    """It may sign certificates, its key is readable by its owner only, and the configuration openssl was given is deleted."""
    certificates.generate_certificate_authority(tmp_path / "authority.crt", tmp_path / "authority.key", "test authority")
    text = subprocess.run(["openssl", "x509", "-in", str(tmp_path / "authority.crt"), "-noout", "-text"], check=True, capture_output=True,
                          text=True).stdout
    assert "CA:TRUE" in text and "Certificate Sign" in text
    assert sorted(path.name for path in tmp_path.iterdir()) == ["authority.crt", "authority.key"]
    assert (tmp_path / "authority.key").stat().st_mode & 0o077 == 0


def test_a_certificate_the_authority_signs_is_verified_against_it(tmp_path: Path) -> None:
    """openssl verify accepts the certificate with the authority as the only one trusted."""
    certificates.generate_certificate_authority(tmp_path / "authority.crt", tmp_path / "authority.key", "test authority")
    certificates.generate_signed_certificate(tmp_path / "server.crt", tmp_path / "server.key", "server",
                                             ["basicConstraints=CA:FALSE", "keyUsage=critical,digitalSignature,keyEncipherment",
                                              "extendedKeyUsage=serverAuth", "subjectAltName=DNS:localhost"],
                                             tmp_path / "authority.crt", authority_key=tmp_path / "authority.key")
    verified = subprocess.run(["openssl", "verify", "-CAfile", str(tmp_path / "authority.crt"), str(tmp_path / "server.crt")], capture_output=True,
                              text=True, check=False)
    assert verified.returncode == 0, verified.stdout + verified.stderr

# Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
# SPDX-License-Identifier: Apache-2.0
"""The checksum claim of scripts/check_doc_claims.py, which ties a result to the file it was obtained from."""
import hashlib
from pathlib import Path

import check_doc_claims


def failure_of(directory: Path, checksum: str) -> str | None:
    """Why a claim that model.tla in @p directory has @p checksum does not hold, or None when it does."""
    claim, why = check_doc_claims.parse_marker(Path("findings.md"), 1, f"sha256 model.tla {checksum}")
    assert claim is not None, why
    return check_doc_claims.check(claim, directory)


def test_a_file_that_has_not_changed_passes(tmp_path: Path) -> None:
    """The checksum is that of the file as it is."""
    (tmp_path / "model.tla").write_bytes(b"MODULE model")
    assert failure_of(tmp_path, hashlib.sha256(b"MODULE model").hexdigest()) is None


def test_a_file_that_has_changed_fails(tmp_path: Path) -> None:
    """One character more is a change."""
    (tmp_path / "model.tla").write_bytes(b"MODULE model ")
    assert "has changed" in str(failure_of(tmp_path, hashlib.sha256(b"MODULE model").hexdigest()))


def test_a_checksum_that_is_not_one_is_refused() -> None:
    """A marker with a shortened checksum is not a claim."""
    claim, why = check_doc_claims.parse_marker(Path("findings.md"), 1, "sha256 model.tla abc123")
    assert claim is None and "64 hexadecimal digits" in str(why)

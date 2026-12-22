# Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
# SPDX-License-Identifier: Apache-2.0
"""Tests for how ha_test.py reads a write-ahead log that a running sequencer may be changing."""

import os
import struct
import zlib
from pathlib import Path

import pytest

import ha_test
import wal_reading


def test_a_segment_deleted_after_the_directory_was_listed_reads_as_empty(tmp_path: Path) -> None:
    """A WAL segment that is listed but cannot be read, as one deleted just after the directory was listed, is read as
    holding nothing, by every one of ha_test's readers of the WAL, rather than stopping the scenario."""
    # A symbolic link to nothing is listed by glob and cannot be read, as a segment deleted just after the listing is.
    (tmp_path / "wal_000040.log").symlink_to(tmp_path / "deleted")
    assert len(ha_test.wal_record_ids(tmp_path)) == 0
    assert len(ha_test.wal_records_after(tmp_path, 0)) == 0
    assert len(list(ha_test.wal_entries(tmp_path))) == 0
    assert ha_test.wal_problems(tmp_path)[2] == 0


def test_the_checksum_is_crc32c() -> None:
    """The reader's checksum gives the published CRC-32C values: the check value, and the two of RFC 3720, appendix B.4."""
    assert wal_reading.crc32c_in_python(b"") == 0
    assert wal_reading.crc32c_in_python(b"123456789") == 0xE3069283
    assert wal_reading.crc32c_in_python(bytes(32)) == 0x8A9136AA
    assert wal_reading.crc32c_in_python(bytes(range(32))) == 0x46DD794E


def test_an_entry_is_valid_only_with_its_crc32c() -> None:
    """An entry laid out as WalWriter writes it is accepted when it ends with the CRC-32C of its header and payload, and
    refused when it ends with the CRC-32 that zlib computes, a different checksum."""
    payload = bytes(range(100))
    header = wal_reading.WAL_ENTRY_HEADER.pack(wal_reading.WAL_ENTRY_MAGIC, len(payload), 7, 0)
    with_crc32c = header + payload + struct.pack("<I", wal_reading.crc32c(header + payload))
    with_crc32 = header + payload + struct.pack("<I", zlib.crc32(header + payload))
    assert wal_reading.wal_entry_size_if_valid(with_crc32c, 0) == len(with_crc32c)
    assert wal_reading.wal_entry_size_if_valid(with_crc32, 0) == 0


_INSTALLED = Path(__file__).resolve().parent.parent.parent / "installed"


@pytest.mark.skipif(not (_INSTALLED / "lib" / "libwal_checksum.so").exists(),
                    reason="the installation has no libwal_checksum.so yet; it is there after the next build and deploy")
def test_the_checksum_library_agrees_with_python() -> None:
    """Once use_checksum_library has loaded libwal_checksum.so, crc32c gives what crc32c_in_python gives, for every
    length from nothing to 100 bytes, which reaches both the eight-byte steps and the last bytes, and for a whole
    record of 900 bytes."""
    data = os.urandom(1000)
    try:
        wal_reading.use_checksum_library(_INSTALLED)
        for length in range(101):
            assert wal_reading.crc32c(data[:length]) == wal_reading.crc32c_in_python(data[:length]), f"length {length}"
        assert wal_reading.crc32c(data[:900]) == wal_reading.crc32c_in_python(data[:900])
        assert wal_reading.crc32c(b"123456789") == 0xE3069283
    finally:
        wal_reading.stop_using_checksum_library()

# Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
# SPDX-License-Identifier: Apache-2.0
"""Tests for how ha_test.py reads a write-ahead log that a running sequencer may be changing."""

import os
import struct
import zlib
from pathlib import Path
from types import SimpleNamespace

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


def _wal_entry(record_id: int, wall_time_ns: int, contents: bytes) -> bytes:
    """One entry of a write-ahead log, laid out as WalWriter writes it."""
    payload = wal_reading.WAL_CONTENTS_HEADER.pack(wall_time_ns, 1, 0) + contents
    header = wal_reading.WAL_ENTRY_HEADER.pack(wal_reading.WAL_ENTRY_MAGIC, len(payload), record_id, 0)
    return header + payload + struct.pack("<I", wal_reading.crc32c(header + payload))


def test_the_cancels_still_to_come_and_when_the_last_is_due(tmp_path: Path, monkeypatch: pytest.MonkeyPatch) -> None:
    """Sessions recorded as ended are pending until their cancel or their return is recorded, the time given is the latest
    at which any of their grace periods passes, and none are pending once the log holds the close."""
    class Decoded:
        """A decoded message. Its bytes are its type and one number: a grace period, a phase of the trading day, or the
        last order a cancel may cancel."""
        def __init__(self, contents: bytes) -> None:
            self.pdu_id, number = struct.unpack("<ii", contents)
            self.grace_period_seconds = self.phase = self.orders_placed_through = number
            self.payload = contents

        @classmethod
        def decode(cls, contents: bytes) -> tuple["Decoded", int]:
            """The message in @p contents and how many bytes it takes, as the generated messages give them."""
            return cls(contents), len(contents)

    def message(identifier: int) -> type:
        """A message class of the type @p identifier, as the generated module has one for each message."""
        return type("Message", (Decoded,), {"MESSAGE_ID": identifier})

    ended, cancelled, withdrawn, phase_change, order = 1, 2, 3, 4, 5
    messages = SimpleNamespace(WalRecord=Decoded, SessionEnded=message(ended), CancelSessionOrders=message(cancelled),
                               SessionEndWithdrawn=message(withdrawn), TechnicalEvent=message(phase_change),
                               TradingPhase=SimpleNamespace(Closed=7, EndOfDayBegin=8, EndOfDayEnd=9))
    monkeypatch.setattr(wal_reading.operator_requests, "load_messages", lambda prefix: (messages, None))
    second = wal_reading.NANOSECONDS_PER_SECOND
    segment = tmp_path / "wal_000001.log"

    def pending_after(*records: tuple[int, int, int]) -> tuple[int, int]:
        """What is pending in a log of these records, each a time in seconds, a type and a number."""
        segment.write_bytes(b"".join(_wal_entry(index, at * second, struct.pack("<ii", kind, number))
                                     for index, (at, kind, number) in enumerate(records, start=1)))
        return wal_reading.session_cancels_pending(tmp_path, tmp_path)

    assert pending_after((100, order, 500)) == (0, 0)
    two_ended = ((100, ended, 90), (130, ended, 30), (140, order, 500))
    assert pending_after(*two_ended) == (2, 190 * second)
    assert pending_after(*two_ended, (150, withdrawn, 0)) == (1, 190 * second)
    assert pending_after(*two_ended, (150, withdrawn, 0), (190, cancelled, 5)) == (0, 190 * second)
    # A later command of the same cancel, which carries the first's sequence number, settles nothing more.
    assert pending_after(*two_ended, (190, cancelled, 4), (191, cancelled, 4)) == (1, 190 * second)
    assert pending_after(*two_ended, (150, phase_change, 6)) == (2, 190 * second)
    assert pending_after(*two_ended, (150, phase_change, 7)) == (0, 190 * second)


def test_a_record_overwritten_is_still_whole_and_can_be_put_back(tmp_path: Path) -> None:
    """Overwriting a record changes its contents and nothing else: the log is still whole, with right checksums, and writing back
    what was there gives the log byte for byte as it was. A record the log does not hold, or contents of another length, is refused."""
    segment = tmp_path / "wal_000000.log"
    before = _wal_entry(1, 10, b"first") + _wal_entry(2, 20, b"second") + _wal_entry(3, 30, b"third")
    segment.write_bytes(before)
    assert wal_reading.overwrite_record(tmp_path, 2, b"\xff" * 6) == b"second"
    assert list(wal_reading.wal_entries(tmp_path)) == [(1, 10, b"first"), (2, 20, b"\xff" * 6), (3, 30, b"third")]
    assert wal_reading.wal_entry_size_if_valid(segment.read_bytes(), len(_wal_entry(1, 10, b"first"))) == len(_wal_entry(2, 20, b"second"))
    wal_reading.overwrite_record(tmp_path, 2, b"second")
    assert segment.read_bytes() == before
    with pytest.raises(ValueError):
        wal_reading.overwrite_record(tmp_path, 4, b"")
    with pytest.raises(ValueError):
        wal_reading.overwrite_record(tmp_path, 2, b"short")

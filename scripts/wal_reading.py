# Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
# SPDX-License-Identifier: Apache-2.0
"""
wal_reading.py -- reads a sequencer's write-ahead log as it stands on disk, for ha_test.py: the numbers of its records,
their contents, whether any is out of order or damaged, and how many sessions it records as ended without a cancel.

Every reader here reads a segment from its start and stops at the first entry that is not whole, which is where the
written part of a segment ends. A segment a running sequencer deletes after the directory was listed reads as empty.
Read while a sequencer is still writing, a log can appear to have a gap that is not on disk (docs/bug_list.md,
BUG-0306), so a check of a whole log reads it once the sequencer has stopped.
"""

from __future__ import annotations

import ctypes
import re
import shutil
import struct
import subprocess
from pathlib import Path

import operator_requests


NANOSECONDS_PER_SECOND = 1_000_000_000


def session_cancels_pending(prefix: Path, wal_dir: Path) -> tuple[int, int]:
    """How many sessions the write-ahead log in @p wal_dir records as ended whose orders it has not yet recorded as
    cancelled: its SessionEnded records, less its SessionEndWithdrawn records and the first CancelSessionOrders record of
    each cancel, which carries its own sequence number as the last order it may cancel; and when, in
    nanoseconds of the wall clock, the last of the grace periods it records passes. None are pending once the log holds
    the close.

    A sequencer started on the log carries out each such cancel once the session's grace period has run out, as the
    sequencer that wrote the log would have, had it not been stopped first. From the close on it carries out none, because
    the close cancels every order still open (docs/venue/trading_day_plan.md, section 2.4), so a session that ended before
    the close and was not cancelled by then never will be.

    A grace period runs from the wall-clock time of the SessionEnded record. That of a session since bound again, or
    whose cancel is written, is counted too, so the time returned can be later than the last pending cancel is due, and is
    never earlier.
    """
    venue_messages, _ = operator_requests.load_messages(prefix)
    from_the_close_on = (venue_messages.TradingPhase.Closed, venue_messages.TradingPhase.EndOfDayBegin, venue_messages.TradingPhase.EndOfDayEnd)
    ended = settled = last_due_ns = 0
    for sequence_number, wall_time_ns, contents in wal_entries(wal_dir):
        record = venue_messages.WalRecord.decode(contents)[0]
        if record.pdu_id == venue_messages.SessionEnded.MESSAGE_ID:
            ended += 1
            grace_seconds = venue_messages.SessionEnded.decode(record.payload)[0].grace_period_seconds
            last_due_ns = max(last_due_ns, wall_time_ns + max(0, grace_seconds) * NANOSECONDS_PER_SECOND)
        elif record.pdu_id == venue_messages.SessionEndWithdrawn.MESSAGE_ID:
            settled += 1
        elif record.pdu_id == venue_messages.CancelSessionOrders.MESSAGE_ID:
            if venue_messages.CancelSessionOrders.decode(record.payload)[0].orders_placed_through == sequence_number:
                settled += 1
        elif (record.pdu_id == venue_messages.TechnicalEvent.MESSAGE_ID
              and venue_messages.TechnicalEvent.decode(record.payload)[0].phase in from_the_close_on):
            return 0, last_due_ns
    return max(0, ended - settled), last_due_ns


# The write-ahead log's entry layout, as WalWriter writes it: a 24-byte header of magic (u32),
# payload_size (u32), record_id (i64) and eight reserved bytes, then the payload and a CRC-32C.
WAL_ENTRY_MAGIC = 0xFEEDFACE
WAL_ENTRY_HEADER = struct.Struct("<IIqQ")
# What a write-ahead log entry's contents begin with: the wall-clock time in nanoseconds, the leader's
# epoch, and the message type (WalEntryContents.hpp).
WAL_CONTENTS_HEADER = struct.Struct("<qih")


def wal_segment_bytes(segment_path: Path) -> bytes:
    """The contents of a segment, or nothing if a running sequencer deleted it after its directory was listed."""
    try:
        return segment_path.read_bytes()
    except FileNotFoundError:
        return b""


def wal_record_ids(wal_dir: Path, after: tuple[int, int] = (-1, -1)) -> list[tuple[tuple[int, int], int]]:
    """The sequence numbers in a sequencer's write-ahead log, in the order the entries are written.

    Returns ((segment, offset), record_id) for each entry at or after the position `after`,
    reading each segment from its start and stopping at the first entry whose magic number is
    wrong, which is where a segment's written part ends. The checksum is not checked: this reads
    the numbering, and WalReader decides what is valid.
    """
    entries: list[tuple[tuple[int, int], int]] = []
    for segment_path in sorted(wal_dir.glob("wal_*.log")):
        segment = int(segment_path.stem.split("_")[1])
        if segment < after[0]:
            continue
        data = wal_segment_bytes(segment_path)
        offset = 0
        while offset + WAL_ENTRY_HEADER.size <= len(data):
            magic, size, record_id, _ = WAL_ENTRY_HEADER.unpack_from(data, offset)
            if magic != WAL_ENTRY_MAGIC:
                break
            if (segment, offset) >= after:
                entries.append(((segment, offset), record_id))
            offset += WAL_ENTRY_HEADER.size + size + 4
    return entries


def wal_records_after(wal_dir: Path, after_seq_no: int, from_position: tuple[int, int] = (-1, -1)) -> dict[int, int]:
    """Each record numbered above after_seq_no in a sequencer's write-ahead log, mapped to the checksum stored with it.

    A follower writes the bytes its leader sends it unchanged, so the same record in two logs carries
    the same checksum, and two logs whose maps are equal hold the same records. Reading starts at the
    segment of from_position, which a caller passes to avoid reading a long log from its start.
    """
    records: dict[int, int] = {}
    for segment_path in sorted(wal_dir.glob("wal_*.log")):
        segment = int(segment_path.stem.split("_")[1])
        if segment < from_position[0]:
            continue
        data = wal_segment_bytes(segment_path)
        offset = 0
        while offset + WAL_ENTRY_HEADER.size <= len(data):
            magic, size, record_id, _ = WAL_ENTRY_HEADER.unpack_from(data, offset)
            if magic != WAL_ENTRY_MAGIC:
                break
            checksum_at = offset + WAL_ENTRY_HEADER.size + size
            if record_id > after_seq_no and checksum_at + 4 <= len(data):
                records[record_id] = struct.unpack_from("<I", data, checksum_at)[0]
            offset = checksum_at + 4
    return records


def wal_end_position(wal_dir: Path) -> tuple[int, int]:
    """The position of the last entry in a sequencer's write-ahead log, or (-1, -1) if it has none."""
    entries = wal_record_ids(wal_dir)
    return entries[-1][0] if entries else (-1, -1)


def numbering_goes_backwards(wal_dir: Path, from_position: tuple[int, int]) -> list[tuple[int, int]]:
    """Each place, from the entry at from_position onwards, where a record's number is not above the one before."""
    ids = [record_id for _, record_id in wal_record_ids(wal_dir, from_position)]
    return [(earlier, later) for earlier, later in zip(ids, ids[1:]) if later <= earlier]


def wal_entries(wal_dir: Path):
    """Each entry in a write-ahead log, in the order written: (record number, wall-clock time in nanoseconds, contents).

    The contents are the bytes the writer gave the log, after the entry's own header of wall-clock time,
    leader epoch and message type. Read as wal_record_ids reads, segment by segment, stopping at the first
    entry whose magic number is wrong. A generator, so that a long log is never held in memory whole.
    """
    for segment_path in sorted(wal_dir.glob("wal_*.log")):
        data = wal_segment_bytes(segment_path)
        offset = 0
        while offset + WAL_ENTRY_HEADER.size <= len(data):
            magic, size, record_id, _ = WAL_ENTRY_HEADER.unpack_from(data, offset)
            if magic != WAL_ENTRY_MAGIC:
                break
            payload_at = offset + WAL_ENTRY_HEADER.size
            if payload_at + size > len(data) or size < WAL_CONTENTS_HEADER.size:
                break
            wall_time_ns, _, _ = WAL_CONTENTS_HEADER.unpack_from(data, payload_at)
            yield record_id, wall_time_ns, data[payload_at + WAL_CONTENTS_HEADER.size:payload_at + size]
            offset = payload_at + size + 4


def overwrite_record(wal_dir: Path, seq_no: int, contents: bytes) -> bytes:
    """Overwrites the contents of record seq_no of the write-ahead log in wal_dir, where it lies, and returns what they were.

    The entry's own header, and the wall-clock time, epoch and message type its contents begin with, are kept, and the entry is
    given the right checksum, so that what reads the log finds a whole entry whose contents are these. contents must be as long
    as what they replace, which is any length for a caller that writes back what this returned. Raises ValueError if the log
    does not hold the record, or the length differs.
    """
    for segment_path in sorted(wal_dir.glob("wal_*.log")):
        data = wal_segment_bytes(segment_path)
        offset = 0
        while offset + WAL_ENTRY_HEADER.size <= len(data):
            magic, size, record_id, _ = WAL_ENTRY_HEADER.unpack_from(data, offset)
            if magic != WAL_ENTRY_MAGIC:
                break
            contents_at = offset + WAL_ENTRY_HEADER.size + WAL_CONTENTS_HEADER.size
            checksum_at = offset + WAL_ENTRY_HEADER.size + size
            if record_id == seq_no:
                if len(contents) != checksum_at - contents_at:
                    raise ValueError(f"record {seq_no} holds {checksum_at - contents_at} bytes, and {len(contents)} were given to replace them")
                entry = data[offset:contents_at] + contents
                with open(segment_path, "r+b") as segment:
                    segment.seek(contents_at)
                    segment.write(contents + struct.pack("<I", crc32c(entry)))
                return data[contents_at:checksum_at]
            offset = checksum_at + 4
    raise ValueError(f"{wal_dir} holds no record {seq_no}")


def _crc32c_table() -> list[int]:
    """The 256 entries of the table for computing CRC-32C a byte at a time (the Castagnoli polynomial, reflected)."""
    table = []
    for byte in range(256):
        value = byte
        for _ in range(8):
            value = (value >> 1) ^ 0x82F63B78 if value & 1 else value >> 1
        table.append(value)
    return table


_CRC32C_TABLE = _crc32c_table()


# The function of libwal_checksum.so that computes CRC-32C, under "function", once use_checksum_library has loaded it.
_CHECKSUM_LIBRARY: dict = {}


def use_checksum_library(install_prefix: Path) -> None:
    """From now on compute CRC-32C with libwal_checksum.so from the installation at install_prefix, as the venue's own
    code computes it, instead of a byte at a time in Python, which is about 400 times slower (BUG-0358).

    Raises OSError if the installation has no such library or it cannot be loaded.
    """
    library = ctypes.CDLL(str(install_prefix / "lib" / "libwal_checksum.so"))
    function = library.pubsub_itc_fw_wal_checksum
    function.argtypes = (ctypes.c_char_p, ctypes.c_size_t)
    function.restype = ctypes.c_uint32
    _CHECKSUM_LIBRARY["function"] = function



def stop_using_checksum_library() -> None:
    """From now on compute CRC-32C in Python again, as before use_checksum_library was called. For tests."""
    _CHECKSUM_LIBRARY.clear()


def crc32c(data: bytes) -> int:
    """The CRC-32C of data, the checksum WalWriter ends every entry with (Crc32c.hpp): from libwal_checksum.so once
    use_checksum_library has loaded it, and otherwise from crc32c_in_python."""
    function = _CHECKSUM_LIBRARY.get("function")
    if function is not None:
        return function(data, len(data))
    return crc32c_in_python(data)


def crc32c_in_python(data: bytes) -> int:
    """The CRC-32C of data, computed a byte at a time in Python, since the standard library computes only CRC-32, a
    different checksum. About 20 MB a second: enough for a small WAL and for checking the library against it, and too
    slow for a WAL of millions of records."""
    state = 0xFFFFFFFF
    table = _CRC32C_TABLE
    for byte in data:
        state = table[(state ^ byte) & 0xFF] ^ (state >> 8)
    return state ^ 0xFFFFFFFF


def wal_entry_size_if_valid(data: bytes, offset: int) -> int:
    """The size in bytes of the entry at offset, header, payload and checksum together, if it is a whole entry whose
    checksum is right; otherwise 0. The checksum is the CRC-32C of the header and the payload, as WalWriter computes it."""
    if offset + WAL_ENTRY_HEADER.size > len(data):
        return 0
    magic, size, _, _ = WAL_ENTRY_HEADER.unpack_from(data, offset)
    end = offset + WAL_ENTRY_HEADER.size + size + 4
    if magic != WAL_ENTRY_MAGIC or end > len(data):
        return 0
    stored = struct.unpack_from("<I", data, end - 4)[0]
    return end - offset if crc32c(data[offset:end - 4]) == stored else 0


def wal_problems(wal_dir: Path) -> tuple[list[tuple[int, int]], str, int]:
    """What is wrong with a sequencer's write-ahead log as it stands on disk: (records out of order, damage, records read).

    Read as WalReader reads it. Each segment is read from its start, entry by entry, until an entry that is not whole or
    whose checksum is wrong. Unwritten space, and the unfinished entry a process that was killed while writing leaves at
    the end of the log, stop the reading there and are not damage. An entry that is not valid is damage when a valid entry
    follows it, later in its segment or in a later segment, because the records after it would be lost.

    Records out of order are each place where a record's number is not one more than the number of the record before it,
    given as (the record before, the record). The first record may have any number, because the start of a log can be
    deleted once it is no longer needed.
    """
    out_of_order: list[tuple[int, int]] = []
    previous = None
    records = 0
    stopped_at = ""  # where the last segment read stopped at bytes that were neither a valid entry nor unwritten space
    magic_bytes = struct.pack("<I", WAL_ENTRY_MAGIC)
    for segment_path in sorted(wal_dir.glob("wal_*.log")):
        data = wal_segment_bytes(segment_path)
        offset = 0
        if stopped_at and wal_entry_size_if_valid(data, 0):
            return out_of_order, f"{stopped_at} is not a valid entry, and {segment_path.name} holds valid entries after it", records
        stopped_at = ""
        while True:
            size = wal_entry_size_if_valid(data, offset)
            if size == 0:
                break
            record_id = WAL_ENTRY_HEADER.unpack_from(data, offset)[2]
            if previous is not None and record_id != previous + 1:
                out_of_order.append((previous, record_id))
            previous = record_id
            records += 1
            offset += size
        if offset < len(data) and any(data[offset:offset + WAL_ENTRY_HEADER.size]):
            later = data.find(magic_bytes, offset + 1)
            while later != -1 and not wal_entry_size_if_valid(data, later):
                later = data.find(magic_bytes, later + 1)
            if later != -1:
                return out_of_order, (f"the entry at byte {offset} of {segment_path.name} is not valid, and a valid entry follows "
                                      f"it at byte {later}"), records
            stopped_at = f"the entry at byte {offset} of {segment_path.name}"
    return out_of_order, "", records


def reports_a_replay_produces(prefix: Path, wal_dir: Path, region_capacity: str, secret_file: str) -> tuple[int | None, str]:
    """How many reports a fresh matching engine produces replaying the write-ahead log in @p wal_dir, with the region
    capacity and identifier secret file given, as the install @p prefix's wal_replay_check says; with its output, or
    None in place of the number when wal_replay_check fails or does not say.

    A command at the end of the log whose reports it does not yet hold is counted as the replay produces it, not as a
    fault, so a log with commands written after its last report is counted whole.
    """
    work_dir = wal_dir.parent / f"{wal_dir.name}_replay"
    shutil.rmtree(work_dir, ignore_errors=True)
    work_dir.mkdir(parents=True)
    result = subprocess.run([str(prefix / "bin" / "wal_replay_check"), "--wal", str(wal_dir), "--region-capacity", region_capacity,
                             "--secret-file", secret_file, "--work-dir", str(work_dir)], capture_output=True, text=True, check=False, timeout=600)
    shutil.rmtree(work_dir, ignore_errors=True)
    output = result.stdout + result.stderr
    produced = re.search(r"the replay produced (\d+) report\(s\)", result.stdout)
    return (int(produced.group(1)) if result.returncode == 0 and produced is not None else None), output

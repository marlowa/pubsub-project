# Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
# SPDX-License-Identifier: Apache-2.0
"""Tests for how ha_test.py reads a write-ahead log that a running sequencer may be changing."""

from pathlib import Path


import ha_test


def test_a_segment_deleted_after_the_directory_was_listed_reads_as_empty(tmp_path: Path) -> None:
    """A WAL segment that is listed but cannot be read, as one deleted just after the directory was listed, is read as
    holding nothing, by every one of ha_test's readers of the WAL, rather than stopping the scenario."""
    # A symbolic link to nothing is listed by glob and cannot be read, as a segment deleted just after the listing is.
    (tmp_path / "wal_000040.log").symlink_to(tmp_path / "deleted")
    assert len(ha_test.wal_record_ids(tmp_path)) == 0
    assert len(ha_test.wal_records_after(tmp_path, 0)) == 0
    assert len(list(ha_test.wal_entries(tmp_path))) == 0
    assert ha_test.wal_problems(tmp_path)[2] == 0

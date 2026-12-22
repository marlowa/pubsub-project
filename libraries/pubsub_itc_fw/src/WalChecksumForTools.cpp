// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

/*
 * The one function of libwal_checksum.so, a small library that tools written in other languages load to compute the
 * checksum every WAL record ends with, as the venue computes it (docs/bug_list.md, BUG-0358).
 *
 * scripts/wal_reading.py, which ha_test.py reads the venue's WALs with, checks every record's CRC-32C. Python's
 * standard library computes only CRC-32, and computing CRC-32C a byte at a time in Python takes minutes for a WAL of
 * millions of records, so it loads this library with ctypes and calls the function below. The library holds only this
 * file and Crc32c.cpp, and depends on nothing but the C++ runtime, so loading it brings none of the framework into the
 * tool. The function has C linkage so that its name in the library is the one written here.
 */

#include <cstddef>
#include <cstdint>

#include <pubsub_itc_fw/Crc32c.hpp>

extern "C" {

/**
 * @brief The CRC-32C of @p length bytes at @p data, as `Crc32c::compute` gives it.
 * @param[in] data   The bytes. Not read when @p length is 0.
 * @param[in] length How many bytes.
 * @return The checksum.
 */
uint32_t pubsub_itc_fw_wal_checksum(const void* data, size_t length);

uint32_t pubsub_itc_fw_wal_checksum(const void* data, size_t length) {
    return pubsub_itc_fw::Crc32c::compute(data, length);
}
}

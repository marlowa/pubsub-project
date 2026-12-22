#pragma once

// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <cstddef>
#include <cstdint>

namespace pubsub_itc_fw {

/**
 * @brief Incremental CRC-32C checksum (the Castagnoli polynomial, 0x82F63B78 reflected), the checksum every WAL
 *        record and the WAL's snapshot end with.
 *
 * It is computed with the processor's own `crc32` instruction, part of SSE 4.2, eight bytes at a time and then a byte
 * at a time for whatever is left. That takes a small fraction of the time a table of 256 entries takes a byte at a
 * time, and the WAL is written and read on the threads that handle orders. Every build requires SSE 4.2 already.
 *
 * Typical use -- compute over multiple non-contiguous buffers:
 * @code
 *   Crc32c crc;
 *   crc.feed(header_ptr, header_size);
 *   crc.feed(payload_ptr, payload_size);
 *   uint32_t result = crc.finalize();
 * @endcode
 *
 * For a single contiguous buffer use the static helper:
 * @code
 *   uint32_t result = Crc32c::compute(data, size);
 * @endcode
 */
class Crc32c {
  public:
    Crc32c() = default;

    /** Feed more bytes into the running checksum. */
    void feed(const void* data, size_t length);

    /** Return the final checksum and reset state to initial. */
    [[nodiscard]] uint32_t finalize();

    /** Convenience: compute the CRC-32C of a single contiguous buffer. */
    [[nodiscard]] static uint32_t compute(const void* data, size_t length);

  private:
    uint32_t state_{0xFFFFFFFFU};
};

} // namespaces

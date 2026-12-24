// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <pubsub_itc_fw/Crc32c.hpp>

#include <cstdint>
#include <cstring>

#include <nmmintrin.h>

namespace pubsub_itc_fw {

// The target attribute lets the compiler use the crc32 instruction here even in a build whose compiler options do not
// ask for SSE 4.2, which the ThreadSanitizer and Valgrind builds do not; every other build asks for it already.
__attribute__((target("sse4.2"))) void Crc32c::feed(const void* data, size_t length) {
    const auto* bytes = static_cast<const uint8_t*>(data);
    uint64_t state = state_;
    while (length >= sizeof(uint64_t)) {
        // Copied rather than read through a cast, because the bytes need not be aligned on eight.
        uint64_t eight_bytes = 0;
        std::memcpy(&eight_bytes, bytes, sizeof(eight_bytes));
        state = _mm_crc32_u64(state, eight_bytes);
        bytes += sizeof(uint64_t);
        length -= sizeof(uint64_t);
    }
    auto narrow_state = static_cast<uint32_t>(state);
    while (length > 0) {
        narrow_state = _mm_crc32_u8(narrow_state, *bytes);
        ++bytes;
        --length;
    }
    state_ = narrow_state;
}

uint32_t Crc32c::finalize() {
    const uint32_t result = state_ ^ 0xFFFFFFFFU;
    state_ = 0xFFFFFFFFU;
    return result;
}

uint32_t Crc32c::compute(const void* data, size_t length) {
    Crc32c c;
    c.feed(data, length);
    return c.finalize();
}

} // namespaces

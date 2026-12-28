// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

/*
What one MappedRecordRing::append costs, for a record the size of a usual execution report kept by the matching engine:
a header of the engine's of 80 bytes followed by an encoded report of 220, in a ring of 64 MB, warmed and locked in
memory as the engine's is. This is what keeping each report adds to the engine's ordinary path
(docs/availability/reports_kept_in_the_region.md, section 4).

Run it pinned to one core, three times:

    taskset -c 2 ./build/libraries/pubsub_itc_fw/performance/mapped_record_ring_bench <file> [megabytes]

The ring is 64 MB unless a size in megabytes is given. A ring that fits in the processor's caches, such as 1 MB, shows
what the copy itself costs; one larger than the caches, as the engine's is, adds the cost of writing to main memory.

The file is created, and should be removed afterwards. Each run writes the ring round several times, so that most
appends are made into a ring already full, as the engine's is for most of a day.
*/

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

#include <fmt/format.h> // IWYU pragma: keep

#include <pubsub_itc_fw/MappedRecordRing.hpp>

int main(int argc, char** argv) {
    if (argc != 2 && argc != 3) {
        fmt::print(stderr, "usage: {} <file for the ring> [megabytes]\n", argv[0]);
        return 2;
    }
    const size_t capacity = (argc == 3 ? std::stoul(argv[2]) : 64UL) * 1024 * 1024;
    constexpr size_t batch = 10'000;
    constexpr size_t batches = 1000;
    pubsub_itc_fw::MappedRecordRing ring;
    static_cast<void>(ring.open(argv[1], capacity, 1));
    const int locked = ring.lock_in_memory();
    ring.warm();
    std::array<uint8_t, 80> header{};
    std::array<uint8_t, 220> report{};
    for (size_t i = 0; i < report.size(); ++i) {
        report[i] = static_cast<uint8_t>(i);
    }
    std::vector<double> per_append_ns;
    per_append_ns.reserve(batches);
    int64_t key = 0;
    for (size_t b = 0; b < batches; ++b) {
        const auto start = std::chrono::steady_clock::now();
        for (size_t i = 0; i < batch; ++i) {
            header[0] = static_cast<uint8_t>(i);
            static_cast<void>(ring.append(++key, header.data(), header.size(), report.data(), report.size()));
        }
        const auto elapsed = std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - start).count();
        per_append_ns.push_back(static_cast<double>(elapsed) / static_cast<double>(batch));
    }
    std::sort(per_append_ns.begin(), per_append_ns.end());
    fmt::print("mapped_record_ring_bench: {} appends of {} bytes into a ring of {} MB ({}), written round it {} times\n", batch * batches,
               header.size() + report.size(), capacity / (1024 * 1024), locked == 0 ? "locked in memory" : "not locked: the limit is too low",
               (batch * batches * 320) / capacity);
    fmt::print("  ns per append, over batches of {}: median {:.1f}, 90th percentile {:.1f}, slowest batch {:.1f}\n", batch, per_append_ns[batches / 2],
               per_append_ns[batches * 9 / 10], per_append_ns.back());
    return 0;
}

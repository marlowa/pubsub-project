// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

/*
 * How long Wal::append takes to write one record, for records of the sizes the venue writes (docs/bug_list.md,
 * BUG-0323).
 *
 * Every record a sequencer or a matching engine writes goes through Wal::append on the thread that handles orders, so
 * its cost is part of the time an order takes. The sizes measured are the payload sizes handed to Wal::append:
 *
 *   72     a technical event.
 *   423    a large new order.
 *   498    the largest payload that, with the 14 bytes Wal::append puts before it, comes to 512 bytes.
 *   513    a typical execution report, and the most common size of record in a trading day.
 *   900    a large order of the kind some venues send, with many optional fields.
 *
 * Each repetition writes into a new WAL in a directory of its own, with one segment of 64 MiB, so that every record
 * of the repetition fits in the first segment and no change of segment is timed. The writer's helper thread, which
 * makes the next segment ready, is given a fifth of a second to finish before timing starts, so that it is not writing at the
 * same time. The segment is written to once on every page when it is made, as the venue's are, so the timed appends
 * take no page faults. The benchmark reports, as a counter, how many segments the timed thread had to make itself;
 * a figure other than zero means the run measured something other than the append, and should be discarded.
 *
 * The WAL is kept in the directory given by WAL_APPEND_COST_DIRECTORY, which should be on the filesystem that holds
 * the venue's WALs; without it, ./tmp/wal_append_cost under the current directory. Each repetition's files are removed
 * when it ends. Run it on a machine set up for measuring, pinned to one core, for example:
 *
 *   WAL_APPEND_COST_DIRECTORY=/nvme/mystuff2/wal_append_cost taskset -c 4 bin_benchmarks/wal_append_cost
 */

#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <string>
#include <thread>
#include <vector>

#include <benchmark/benchmark.h>
#include <fmt/format.h>

#include <pubsub_itc_fw/Wal.hpp>

namespace {

// Large enough that every record of one repetition fits in the first segment.
constexpr size_t segment_bytes = 64ULL * 1024 * 1024;
constexpr int64_t records_per_repetition = 50'000;
constexpr int repetitions = 10;
// The message type written: an execution report's. Wal::append does not look at it.
constexpr int16_t execution_report_pdu_id = 1002;

std::string base_directory() {
    const char* given = std::getenv("WAL_APPEND_COST_DIRECTORY");
    return given != nullptr && *given != '\0' ? std::string(given) : std::string("./tmp/wal_append_cost");
}

void append_records(benchmark::State& state) {
    const auto payload_size = static_cast<int>(state.range(0));
    const std::vector<uint8_t> payload(static_cast<size_t>(payload_size), 0x5A);
    static int directory_number = 0;
    const std::string directory = fmt::format("{}/run_{}", base_directory(), ++directory_number);
    std::filesystem::remove_all(directory);
    std::filesystem::create_directories(directory);

    uint64_t segments_made_by_the_timed_thread = 0;
    {
        pubsub_itc_fw::Wal wal;
        wal.set_segments_kept_ready(1);
        wal.open(directory, segment_bytes);
        // Opening makes the first segment on this thread, and that is counted too; only those made while timing matter.
        const uint64_t segments_made_before_timing = wal.segments_filled_inline();
        std::this_thread::sleep_for(std::chrono::milliseconds(200));

        int64_t seq_no = 0;
        for (auto _ : state) { // NOLINT(clang-analyzer-deadcode.DeadStores) -- Google Benchmark's timing loop
            ++seq_no;
            wal.append(seq_no, execution_report_pdu_id, payload.data(), payload_size, seq_no, 1);
        }
        segments_made_by_the_timed_thread = wal.segments_filled_inline() - segments_made_before_timing;
    }
    std::filesystem::remove_all(directory);

    state.counters["segments_made_by_the_timed_thread"] = static_cast<double>(segments_made_by_the_timed_thread);
    state.SetBytesProcessed(state.iterations() * payload_size);
}

} // namespaces

BENCHMARK(append_records)
    ->Arg(72)
    ->Arg(423)
    ->Arg(498)
    ->Arg(513)
    ->Arg(900)
    ->Iterations(records_per_repetition)
    ->Repetitions(repetitions)
    ->ReportAggregatesOnly(true);

BENCHMARK_MAIN();

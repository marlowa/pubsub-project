# Benchmarks for pubsub_itc_fw, written with Google Benchmark.
#
# Each program here measures one thing and is run by hand; none is run by the build or the test
# suites. They are installed into bin_benchmarks, not bin, so they are kept apart from the
# programs a deployment runs, and no release includes them.

if(ENABLE_COVERAGE OR ENABLE_ASAN OR ENABLE_TSAN)
    message(STATUS "Benchmarks disabled (coverage/sanitizer build)")
    return()
endif()

# Google Benchmark is looked for under ${THIRDPARTY_DIR}/installed/benchmark/${BENCHMARK_VERSION}
# (the prefix is added in the top-level CMakeLists.txt) and built by scripts/build_benchmark.sh.
# It is optional: these are measuring tools, not part of the venue, so a host without it builds
# everything else and says here that the benchmarks were left out.
find_package(benchmark CONFIG QUIET)
if(NOT benchmark_FOUND)
    message(STATUS "Benchmarks not built: Google Benchmark not found. Build it with scripts/build_benchmark.sh "
                   "and set BENCHMARK_VERSION (scripts/devsetup.sh does) to build them.")
    return()
endif()

message(STATUS "Building benchmarks for pubsub_itc_fw, with Google Benchmark ${benchmark_VERSION}")

# -----------------------------------------------------------------------------
# prometheus_observe_overhead: what recording one value in a histogram costs, through a virtual
# call and through the concrete handle the framework uses.
#
# HistogramsUnderTest.cpp is a separate source file on purpose: see the comment at the top of
# PrometheusObserveOverhead.cpp.
add_executable(prometheus_observe_overhead
    src/PrometheusObserveOverhead.cpp
    src/HistogramsUnderTest.cpp
)

target_link_libraries(prometheus_observe_overhead PRIVATE
    pubsub_itc_fw
    benchmark::benchmark
    pthread
)

target_include_directories(prometheus_observe_overhead PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src
    ${CMAKE_CURRENT_SOURCE_DIR}/../include
)

# No -O optimisation level here: the benchmark inherits the project's -O2 so that it measures the
# code that actually ships. See "Performance work" in coding-rules-for-ai-chatbots.txt.
target_compile_options(prometheus_observe_overhead PRIVATE
    -g
    -fno-omit-frame-pointer
)

if(CMAKE_CXX_COMPILER_VERSION VERSION_GREATER_EQUAL "11.0")
    target_compile_options(prometheus_observe_overhead PRIVATE -mcx16 -march=x86-64-v2)
else()
    target_compile_options(prometheus_observe_overhead PRIVATE -mcx16 -msse4.2 -mpopcnt)
endif()

message(STATUS "  Added benchmark: prometheus_observe_overhead")

install(TARGETS prometheus_observe_overhead
    RUNTIME DESTINATION bin_benchmarks
)

# -----------------------------------------------------------------------------
# command_check_cost: what the leading sequencer's check of a command against its WAL costs -- making
# the command's number, looking it up in and adding it to a record of the size the venue reserves, and
# reading one WAL record from the page cache and from the disk.
add_executable(command_check_cost
    src/CommandCheckCost.cpp
)

target_link_libraries(command_check_cost PRIVATE
    pubsub_itc_fw
    benchmark::benchmark
    pthread
)

# No -O optimisation level here, for the reason given for prometheus_observe_overhead above.
target_compile_options(command_check_cost PRIVATE
    -g
    -fno-omit-frame-pointer
)

message(STATUS "  Added benchmark: command_check_cost")

install(TARGETS command_check_cost
    RUNTIME DESTINATION bin_benchmarks
)

# -----------------------------------------------------------------------------
# epoch_store_cost: how long recording a new epoch takes, with the disk idle and while another thread writes large
# files beside it, and two other ways of recording it, reporting the tail rather than the mean (BUG-0228).
add_executable(epoch_store_cost
    src/EpochStoreCost.cpp
)

target_link_libraries(epoch_store_cost PRIVATE
    pubsub_itc_fw
    benchmark::benchmark
    pthread
)

# No -O optimisation level here, for the reason given for prometheus_observe_overhead above.
target_compile_options(epoch_store_cost PRIVATE
    -g
    -fno-omit-frame-pointer
)

message(STATUS "  Added benchmark: epoch_store_cost")

install(TARGETS epoch_store_cost
    RUNTIME DESTINATION bin_benchmarks
)

# -----------------------------------------------------------------------------
# wal_append_cost: how long Wal::append takes to write one record, for the record sizes the venue writes
# (BUG-0323).
add_executable(wal_append_cost
    src/WalAppendCost.cpp
)

target_link_libraries(wal_append_cost PRIVATE
    pubsub_itc_fw
    benchmark::benchmark
    pthread
)

# No -O optimisation level here, for the reason given for prometheus_observe_overhead above.
target_compile_options(wal_append_cost PRIVATE
    -g
    -fno-omit-frame-pointer
)

message(STATUS "  Added benchmark: wal_append_cost")

install(TARGETS wal_append_cost
    RUNTIME DESTINATION bin_benchmarks
)

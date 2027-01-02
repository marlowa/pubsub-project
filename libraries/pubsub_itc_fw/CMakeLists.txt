# CMakeLists.txt for pubsub_itc_fw shared library

# ------------------------------------------------------------
# DSL generation
# ------------------------------------------------------------
file(GLOB_RECURSE DSL_SCHEMAS
        ${CMAKE_CURRENT_SOURCE_DIR}/*.dsl
)

set(DSL_OUTPUT_DIR ${CMAKE_CURRENT_BINARY_DIR}/dsl)
file(MAKE_DIRECTORY ${DSL_OUTPUT_DIR})
set(DSL_PYTHON_OUTPUT_DIR ${CMAKE_CURRENT_BINARY_DIR}/python)
file(MAKE_DIRECTORY ${DSL_PYTHON_OUTPUT_DIR})

set(GENERATED_DSL_HEADERS "")

foreach(DSL_FILE ${DSL_SCHEMAS})
    get_filename_component(DSL_NAME ${DSL_FILE} NAME_WE)
    set(OUT_HPP ${DSL_OUTPUT_DIR}/${DSL_NAME}.hpp)

    add_custom_command(
            OUTPUT ${OUT_HPP}
            COMMAND ${GENERATOR_PYTHON}
            ${CMAKE_CURRENT_SOURCE_DIR}/../../python/tools/code_generators/generate_cpp_from_dsl.py
            ${DSL_FILE}
            --cpp ${OUT_HPP}
            --namespace pubsub_itc_fw
            DEPENDS ${DSL_FILE}
            ${CMAKE_CURRENT_SOURCE_DIR}/../../python/tools/code_generators/generate_cpp_from_dsl.py
            ${CMAKE_CURRENT_SOURCE_DIR}/../../python/dsl/generator_cpp.py
            COMMENT "Generating DSL header ${OUT_HPP}"
    )

    list(APPEND GENERATED_DSL_HEADERS ${OUT_HPP})

    # The same messages in plain Python, for the high availability tests to decode the test events with
    # (docs/availability/test_events.md). Installed into lib/python beside the PDU framing they need.
    set(OUT_PY ${DSL_PYTHON_OUTPUT_DIR}/${DSL_NAME}.py)
    add_custom_command(
            OUTPUT ${OUT_PY}
            COMMAND ${GENERATOR_PYTHON}
            ${CMAKE_CURRENT_SOURCE_DIR}/../../python/tools/code_generators/generate_cpp_from_dsl.py
            ${DSL_FILE}
            --python ${OUT_PY}
            DEPENDS ${DSL_FILE}
            ${CMAKE_CURRENT_SOURCE_DIR}/../../python/tools/code_generators/generate_cpp_from_dsl.py
            ${CMAKE_CURRENT_SOURCE_DIR}/../../python/dsl/generator_python.py
            COMMENT "Generating DSL Python module ${OUT_PY}"
    )
    list(APPEND GENERATED_DSL_HEADERS ${OUT_PY})
endforeach()

add_custom_target(pubsub_itc_fw_dsl ALL
        DEPENDS ${GENERATED_DSL_HEADERS}
)

# ------------------------------------------------------------
# Library sources
# ------------------------------------------------------------
set(PUBSUB_ITC_FW_SRC
        src/ApplicationThread.cpp
        src/CpuLayout.cpp
        src/CpuRegistry.cpp
        src/DeadlineTable.cpp
        src/InetAddress.cpp
        src/EmptySlabQueue.cpp
        src/EventMessage.cpp
        src/ExpandableSlabAllocator.cpp
        src/HighResolutionClock.cpp
        src/MillisecondClock.cpp
        src/MetricKey.cpp
        src/InboundConnection.cpp
        src/OutboundConnection.cpp
        src/PduFramer.cpp
        src/PduParser.cpp
        src/TestEventChannel.cpp
        src/PrometheusEndpoint.cpp
        src/QuillLogger.cpp
        src/SingleWriterHistogram.cpp
        src/SingleWriterHistogramRegistry.cpp
        src/LastStateFile.cpp
        src/Reactor.cpp
        src/SlabAllocator.cpp
        src/StringUtils.cpp
        src/ExclusiveUse.cpp
        src/FileSystemUtils.cpp
        src/TcpAcceptor.cpp
        src/TcpConnector.cpp
        src/TcpSocket.cpp
        src/TechnicalEventsSubscription.cpp
        src/TimerHandler.cpp
        src/TomlConfiguration.cpp
        src/MirroredBuffer.cpp
        src/SharedMemory.cpp
        src/UnixSocketFile.cpp
        src/SharedMemoryAgreement.cpp
        src/SharedMemoryConnection.cpp
        src/SharedMemoryFailureCount.cpp
        src/LockedMemory.cpp
        src/MappedSlotStore.cpp
        src/MappedRecordRing.cpp
        src/PduProtocolHandler.cpp
        src/InboundConnectionManager.cpp
        src/OutboundConnectionManager.cpp
        src/RawBytesProtocolHandler.cpp
        src/Crc32c.cpp
        src/Wal.cpp
        src/ReplicatedWal.cpp
        src/WalWriter.cpp
        src/WalReadingThread.cpp
        src/WalFollowerService.cpp
        src/WalHandedOverFollowers.cpp
        src/WalFollowerClient.cpp
        src/WalReader.cpp
        src/WalCursor.cpp
        src/UnansweredCommands.cpp
        src/TlsContext.cpp
        src/TlsState.cpp
        src/TlsRawBytesProtocolHandler.cpp
)

# ------------------------------------------------------------
# Build the shared library
# ------------------------------------------------------------
add_library(pubsub_itc_fw SHARED
        ${PUBSUB_ITC_FW_SRC}
        ${PUBSUB_ITC_FW_PROTO_SRCS}
        ${GENERATED_DSL_HEADERS}
)

add_dependencies(pubsub_itc_fw pubsub_itc_fw_dsl build_info_generated)

# ------------------------------------------------------------
# Include paths
# ------------------------------------------------------------
target_include_directories(pubsub_itc_fw PUBLIC
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
        $<BUILD_INTERFACE:${CMAKE_CURRENT_BINARY_DIR}>
        $<BUILD_INTERFACE:${CMAKE_CURRENT_BINARY_DIR}/dsl>
        $<BUILD_INTERFACE:${BUILD_INFO_INCLUDE_DIR}>
        $<INSTALL_INTERFACE:include>
)

target_include_directories(pubsub_itc_fw SYSTEM PRIVATE
        ${THIRDPARTY_DIR}/installed/tomlplusplus/${TOMLPLUSPLUS_VERSION}/include
)

# ------------------------------------------------------------
# Link dependencies
# ------------------------------------------------------------
target_link_libraries(pubsub_itc_fw PUBLIC
        fmt::fmt
        # What a thread says to the test that started it (TestEventChannel.hpp, a public header). Header only.
        tell_the_test
        # The record of command identifiers the replicated WAL keeps (LoggedCommandIdentifiers.hpp, a public
        # header). Header only.
        tsl::robin_map
        quill::quill
        argparse::argparse
        atomic
        # Use the imported targets from find_package(OpenSSL) (top-level CMakeLists)
        # instead of the bare -lssl/-lcrypto names. The bare names let the linker pick
        # up whatever libssl it finds first on the search path -- and because
        # THIRDPARTY_DIR is prepended to CMAKE_PREFIX_PATH, a Rocky8 thirdparty OpenSSL
        # 1.1 could win over the platform OpenSSL. The imported targets pin the link to
        # the exact OpenSSL find_package resolved for this platform (3.x on Mint, 1.1 on
        # RHEL8), baking the correct SONAME.
        OpenSSL::SSL
        OpenSSL::Crypto
        # Metrics. core is the registry and the metric types; pull is the scrape
        # endpoint, which brings a bundled civetweb with it. PUBLIC because
        # PrometheusEndpoint.hpp is a public header of this library, so anything
        # including it needs the include path and the symbols.
        #
        # ::push is deliberately not linked. It is the pushgateway client, which suits
        # short-lived jobs that die before anyone scrapes them; every component here is
        # a long-running process that can be scraped directly, and linking it would drag
        # in libcurl for nothing.
        prometheus-cpp::core
        prometheus-cpp::pull
        # Stack traces. PUBLIC because PreconditionAssertion.hpp is a public header of this
        # library and captures a trace in its constructor, so anything that throws one needs
        # the include path and the symbols.
        cpptrace::cpptrace
)

# std::filesystem (used by CpuPinning and several tests) needs libstdc++fs on
# GCC < 9 (RHEL 8 / Rocky 8 ship GCC 8.5); on GCC 9+ (e.g. Mint 22.1) it is part
# of libstdc++ and this is a no-op. PUBLIC so tests, integration tests, and
# applications linking this library inherit the flag. Directory creation still
# goes through the POSIX FileSystemUtils wrapper and does not rely on this.
if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU" AND CMAKE_CXX_COMPILER_VERSION VERSION_LESS 9)
    target_link_libraries(pubsub_itc_fw PUBLIC stdc++fs)
endif()

# ------------------------------------------------------------
# Coverage instantiation TU
# ------------------------------------------------------------
if(ENABLE_COVERAGE)
    target_sources(pubsub_itc_fw PRIVATE src/pubsub_itc_fw_coverage.cpp)
    set_source_files_properties(
            src/pubsub_itc_fw_coverage.cpp
            PROPERTIES COMPILE_FLAGS "-O0 -fno-inline -fno-inline-small-functions -fno-default-inline"
    )
endif()

# ------------------------------------------------------------
# Performance benchmark executable
# ------------------------------------------------------------
add_executable(pubsub_itc_fw_bench
        performance/DslBenchMain.cpp
)

add_dependencies(pubsub_itc_fw_bench pubsub_itc_fw_dsl)

target_link_libraries(pubsub_itc_fw_bench PRIVATE pubsub_itc_fw)

target_include_directories(pubsub_itc_fw_bench PRIVATE
        ${CMAKE_CURRENT_BINARY_DIR}
        ${CMAKE_CURRENT_BINARY_DIR}/dsl
)

# ------------------------------------------------------------
# libwal_checksum.so: the WAL's checksum for tools in other languages
# ------------------------------------------------------------
# scripts/wal_reading.py loads it with ctypes to check each WAL record's CRC-32C as the venue does, because
# Python's standard library computes only CRC-32 (BUG-0358). It is built from the two files below alone, so it
# depends on nothing but the C++ runtime. See the comment at the top of src/WalChecksumForTools.cpp.
add_library(wal_checksum SHARED
        src/Crc32c.cpp
        src/WalChecksumForTools.cpp
)

target_include_directories(wal_checksum PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/include
)

install(TARGETS wal_checksum
        LIBRARY DESTINATION "${CMAKE_INSTALL_LIBDIR}"
)

# ------------------------------------------------------------
# Install rules
# ------------------------------------------------------------

# Shared library -> lib or lib64
install(TARGETS pubsub_itc_fw
        LIBRARY DESTINATION "${CMAKE_INSTALL_LIBDIR}"
)

# Public headers -> include/pubsub_itc_fw
install(DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/include/pubsub_itc_fw"
        DESTINATION "${CMAKE_INSTALL_INCLUDEDIR}"
        FILES_MATCHING PATTERN "*.hpp"
)

# The headers of tell_the_test, which TestEventChannel.hpp includes -> include/tell_the_test
install(DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/../tell_the_test/include/tell_the_test"
        DESTINATION "${CMAKE_INSTALL_INCLUDEDIR}"
        FILES_MATCHING PATTERN "*.hpp"
)

# Generated DSL headers -> include/pubsub_itc_fw
install(DIRECTORY "${DSL_OUTPUT_DIR}/"
        DESTINATION "${CMAKE_INSTALL_INCLUDEDIR}/pubsub_itc_fw"
        OPTIONAL
        FILES_MATCHING PATTERN "*.hpp"
)

# Generated Python modules, and the PDU framing they need -> lib/python, for the high availability tests
install(DIRECTORY "${DSL_PYTHON_OUTPUT_DIR}/"
        DESTINATION "${CMAKE_INSTALL_LIBDIR}/python"
        OPTIONAL
        FILES_MATCHING PATTERN "*.py"
)
install(FILES "${CMAKE_CURRENT_SOURCE_DIR}/../tell_the_test/python/pdu_framing.py"
        DESTINATION "${CMAKE_INSTALL_LIBDIR}/python"
)

# Benchmark -> bin
install(TARGETS pubsub_itc_fw_bench
        RUNTIME DESTINATION "${CMAKE_INSTALL_BINDIR}"
)

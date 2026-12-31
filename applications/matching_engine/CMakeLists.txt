add_executable(matching_engine
        DiedApplyingCheck.cpp
        EngineCatchUp.cpp
        EngineReportPacing.cpp
        EngineReportSending.cpp
        NumberedReports.cpp
        EngineRole.cpp
        Ff1Cipher.cpp
        FollowerReportComparison.cpp
        MatchingEngineConfigurationLoader.cpp
        MatchingEngineStateMachine.cpp
        MatchingEngineThread.cpp
        MatchingEngine.cpp
        OrderBook.cpp
        PeerSettingsCheck.cpp
        ReportIdentifiers.cpp
)

target_include_directories(matching_engine PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}
        ${CMAKE_CURRENT_SOURCE_DIR}/../fix_common
        ${FIX_DSL_INCLUDE_DIR}
)

target_link_libraries(matching_engine PRIVATE
        pubsub_itc_fw
        OpenSSL::Crypto
)

add_dependencies(matching_engine fix_orders_generated matching_engine_replication_generated matching_engine_test_events_generated venue_messages_generated)

# Header files listed explicitly so CLion indexes them correctly.
target_sources(matching_engine PRIVATE
        DiedApplyingCheck.hpp
        EngineCatchUp.hpp
        EngineReportPacing.hpp
        EngineReportSending.hpp
        EngineRole.hpp
        Ff1Cipher.hpp
        FollowerReportComparison.hpp
        HeldEngineReport.hpp
        NumberedReports.hpp
        MatchingEngineConfiguration.hpp
        MatchingEngineConfigurationLoader.hpp
        MatchingEngineStateMachine.hpp
        MatchingEngineThread.hpp
        MatchingEngine.hpp
        OrderBook.hpp
        OrderEntry.hpp
        PeerSettingsCheck.hpp
        ReportIdentifiers.hpp
)

install(TARGETS matching_engine
        RUNTIME DESTINATION bin
)

install(FILES
        ${CMAKE_CURRENT_SOURCE_DIR}/matching_engine_primary.toml
        ${CMAKE_CURRENT_SOURCE_DIR}/matching_engine_secondary.toml
        DESTINATION etc/matching_engine
)

# ── wal_replay_check ──────────────────────────────────────────────────────────
# Whether a fresh state machine, given a sequencer's WAL, produces the reports the WAL holds. See
# docs/availability/deterministic_matching_engine.md, section 7.2.
add_executable(wal_replay_check
        tools/WalReplayCheckMain.cpp
        Ff1Cipher.cpp
        MatchingEngineStateMachine.cpp
        OrderBook.cpp
        ReportIdentifiers.cpp
)

target_include_directories(wal_replay_check PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}
        ${CMAKE_CURRENT_SOURCE_DIR}/../fix_common
        ${FIX_DSL_INCLUDE_DIR}
)

target_link_libraries(wal_replay_check PRIVATE
        pubsub_itc_fw
        OpenSSL::Crypto
)

add_dependencies(wal_replay_check fix_orders_generated venue_messages_generated matching_engine_test_events_generated)

install(TARGETS wal_replay_check
        RUNTIME DESTINATION bin
)

# ── identifier_to_position ────────────────────────────────────────────────────
# The position in the WAL an OrderID or ExecID was made from, for support staff. See
# docs/availability/deterministic_matching_engine.md, section 3.4.
add_executable(identifier_to_position
        tools/IdentifierToPositionMain.cpp
        Ff1Cipher.cpp
        ReportIdentifiers.cpp
)

target_include_directories(identifier_to_position PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}
        ${CMAKE_CURRENT_SOURCE_DIR}/../fix_common
)

target_link_libraries(identifier_to_position PRIVATE
        pubsub_itc_fw
        OpenSSL::Crypto
)

install(TARGETS identifier_to_position
        RUNTIME DESTINATION bin
)

# ── Unit tests ────────────────────────────────────────────────────────────────
# The order book key decides which orders are the same order, and got that wrong once
# when a second gateway arrived. It is a plain value type, so it is worth testing on its
# own rather than only through the running engine.
add_executable(matching_engine_tests
        tests/OrderKeyTest.cpp
        tests/Ff1CipherTest.cpp
        tests/OrderBookTest.cpp
        tests/MatchingEngineStateMachineTest.cpp
        tests/MatchingEngineStateMachineFuzzTest.cpp
        tests/ReportIdentifiersTest.cpp
        tests/UnreadableCommandTest.cpp
        tests/EngineReportSendingTest.cpp
        tests/NumberedReportsTest.cpp
        tests/EngineReportSendingHeapUseTest.cpp
        tests/CancelInPiecesTest.cpp
        tests/EngineReportPacingTest.cpp
        tests/FollowerReportComparisonTest.cpp
        tests/EngineCatchUpTest.cpp
        tests/EngineRoleTest.cpp
        tests/DiedApplyingCheckTest.cpp
        tests/PeerSettingsCheckTest.cpp
        DiedApplyingCheck.cpp
        EngineCatchUp.cpp
        EngineRole.cpp
        EngineReportPacing.cpp
        EngineReportSending.cpp
        NumberedReports.cpp
        FollowerReportComparison.cpp
        Ff1Cipher.cpp
        MatchingEngineStateMachine.cpp
        OrderBook.cpp
        PeerSettingsCheck.cpp
        ReportIdentifiers.cpp
        tests/MatchingEngineConfigurationLoaderTest.cpp
        MatchingEngineConfigurationLoader.cpp
)

# EngineReportSendingHeapUseTest.cpp replaces the global operator new and delete to count heap use, as
# applications/fix_common/tests/ThrottleHeapUseTest.cpp does, and for the reason given there Clang must be told that
# their declarations without noexcept are intended.
if(CMAKE_CXX_COMPILER_ID MATCHES "Clang")
    set_source_files_properties(tests/EngineReportSendingHeapUseTest.cpp PROPERTIES COMPILE_OPTIONS "-Wno-implicit-exception-spec-mismatch")
endif()

target_include_directories(matching_engine_tests PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}
        ${CMAKE_CURRENT_SOURCE_DIR}/../fix_common
        ${FIX_DSL_INCLUDE_DIR}
)

target_link_libraries(matching_engine_tests PRIVATE
        pubsub_itc_fw
        pubsub_itc_fw_test_helpers
        OpenSSL::Crypto
        GTest::gtest_main
)

# The same generated headers as the matching_engine target, because the tests compile its sources. Without a dependency
# on a generator, building only this target uses the header from before a change to its DSL file, and in a parallel
# build of everything the order is left to chance.
add_dependencies(matching_engine_tests fix_orders_generated matching_engine_replication_generated matching_engine_test_events_generated
                 venue_messages_generated)

discover_project_tests(matching_engine_tests)

install(TARGETS matching_engine_tests
        RUNTIME DESTINATION "${CMAKE_INSTALL_BINDIR}"
)

# ── Performance harness ───────────────────────────────────────────────────────
# What the open-order region costs the engine, against the book as it was.
add_subdirectory(performance)

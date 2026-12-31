add_executable(sequencer
        SequencerConfigurationLoader.cpp
        CommandChecks.cpp
        EndOfDayCopies.cpp
        EnginePresence.cpp
        HaltAndVoidRequests.cpp
        KeptReports.cpp
        MemberSessions.cpp
        SessionCancelsPending.cpp
        OrderRelease.cpp
        ReportForwarding.cpp
        SequencerThread.cpp
        ServingWalFollowers.cpp
        Sequencer.cpp
        TradingPhaseRequests.cpp
        FirmShares.cpp
        VenueStateFromTheWal.cpp
)

target_include_directories(sequencer PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}
        ${CMAKE_CURRENT_SOURCE_DIR}/../fix_common
        ${FIX_DSL_INCLUDE_DIR}
)

target_link_libraries(sequencer PRIVATE
        pubsub_itc_fw
        tsl::robin_map
)

add_dependencies(sequencer fix_orders_generated venue_messages_generated sequencer_test_events_generated topics_registry_generated)

# Header files listed explicitly so CLion indexes them correctly.
target_sources(sequencer PRIVATE
        CommandChecks.hpp
        EndOfDayCopies.hpp
        EngineAbsenceRule.hpp
        EnginePresence.hpp
        EngineRoutedStamp.hpp
        GatewayOutageRule.hpp
        HaltAndVoidRequests.hpp
        KeptReports.hpp
        MemberSessions.hpp
        OrderRelease.hpp
        ReportForwarding.hpp
        ReportsFromEngines.hpp
        SequencerConfiguration.hpp
        SequencerConfigurationLoader.hpp
        SequencerThread.hpp
        ServingWalFollowers.hpp
        Sequencer.hpp
        StalledEngineRule.hpp
        BarredEngineRule.hpp
        TradingHaltState.hpp
        VenueStateFromTheWal.hpp
        VoidFromWal.hpp
)

install(TARGETS sequencer
        RUNTIME DESTINATION bin
)

install(FILES
        ${CMAKE_CURRENT_SOURCE_DIR}/sequencer_primary.toml
        ${CMAKE_CURRENT_SOURCE_DIR}/sequencer_secondary.toml
        DESTINATION etc/sequencer
)

# ── Test tool ─────────────────────────────────────────────────────────────────
# Hands one order or cancel straight to a sequencer, bypassing the gateways' checks, so that
# ha_test.py can test the matching engine's own refusals (BUG-0101). Not for a live venue.
add_executable(inject_order
        tools/InjectOrderMain.cpp
)

target_include_directories(inject_order PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/../fix_common
        ${FIX_DSL_INCLUDE_DIR}
)

target_link_libraries(inject_order PRIVATE
        pubsub_itc_fw
)

add_dependencies(inject_order fix_orders_generated venue_messages_generated authentication_generated)

install(TARGETS inject_order
        RUNTIME DESTINATION bin
)

# Loaded with LD_PRELOAD into one sequencer by ha_test.py, to stop what it sends to its peer from
# arriving once a flag file appears, so that a leader can be made to die holding records its
# follower never received (BUG-0103). Not for a live venue.
add_library(block_sends_to_ports SHARED
        tools/BlockSendsToPorts.cpp
)

target_link_libraries(block_sends_to_ports PRIVATE
        ${CMAKE_DL_LIBS}
)

# The library defines its own send, write and sendmsg, with parameter names that differ from those of glibc's
# declarations, which use names reserved to the C library. readability-inconsistent-declaration-parameter-name reports
# that at glibc's declarations, where no NOLINT comment can go, so the check is turned off for this one library.
if(CMAKE_CXX_CLANG_TIDY)
    set(block_sends_to_ports_clang_tidy ${CMAKE_CXX_CLANG_TIDY})
    list(TRANSFORM block_sends_to_ports_clang_tidy REPLACE "^--checks=(.*)$" "--checks=\\1,-readability-inconsistent-declaration-parameter-name")
    set_target_properties(block_sends_to_ports PROPERTIES CXX_CLANG_TIDY "${block_sends_to_ports_clang_tidy}")
endif()

install(TARGETS block_sends_to_ports
        LIBRARY DESTINATION lib
)

# Loaded with LD_PRELOAD into a venue's components by ha_test.py, to make syncing chosen files to the disk take seconds,
# as a busy disk does (BUG-0399). Not for a live venue. It defines its own fsync, so the same clang-tidy check is turned
# off for it, for the same reason.
add_library(slow_syncs SHARED
        tools/SlowSyncs.cpp
)

target_link_libraries(slow_syncs PRIVATE
        ${CMAKE_DL_LIBS}
)

if(CMAKE_CXX_CLANG_TIDY)
    set_target_properties(slow_syncs PROPERTIES CXX_CLANG_TIDY "${block_sends_to_ports_clang_tidy}")
endif()

install(TARGETS slow_syncs
        LIBRARY DESTINATION lib
)

# Loaded with LD_PRELOAD by ha_test.py into the sequencer it starts on a copy of a scenario's WAL, to set that process's
# wall clock ahead, so that the grace periods of the sessions the copy records as ended have passed. Not for a live
# venue. It defines its own clock_gettime, so the same clang-tidy check is turned off for it, for the same reason.
add_library(wall_clock_ahead SHARED
        tools/WallClockAhead.cpp
)

target_link_libraries(wall_clock_ahead PRIVATE
        ${CMAKE_DL_LIBS}
)

if(CMAKE_CXX_CLANG_TIDY)
    set_target_properties(wall_clock_ahead PROPERTIES CXX_CLANG_TIDY "${block_sends_to_ports_clang_tidy}")
endif()

install(TARGETS wall_clock_ahead
        LIBRARY DESTINATION lib
)

# ── Unit tests ────────────────────────────────────────────────────────────────
# The configuration loader is the part worth testing here: it grew an array-of-tables
# parse with duplicate detection and an enabled filter, and a mistake in it produces a
# sequencer that starts and then delivers reports nowhere.
add_executable(sequencer_tests
        tests/ReportAnsweringCommandTest.cpp
        tests/SequencerConfigurationLoaderTest.cpp
        tests/EngineOrderRoutingTest.cpp
        tests/EngineAbsenceRuleTest.cpp
        tests/RecoveryLimitRuleTest.cpp
        tests/StalledEngineRuleTest.cpp
        tests/GatewayOutageRuleTest.cpp
        tests/BarredEngineRuleTest.cpp
        tests/KeptReportStoreTest.cpp
        tests/ReportsFromEnginesTest.cpp
        tests/ReportsHeldForUnknownSessionsTest.cpp
        tests/SequencerCommandIdentityTest.cpp
        tests/PublisherRecordFromWalTest.cpp
        tests/WalRecordEncodingTest.cpp
        tests/FullyReportedThroughTest.cpp
        tests/WithholdFromCatchUpTest.cpp
        tests/VoidFromWalTest.cpp
        tests/TradingHaltStateTest.cpp
        tests/WalDiskRoomTest.cpp
        tests/FirmSharesTest.cpp
        tests/VenueStateFromTheWalTest.cpp
        tests/MemberSessionsTest.cpp
        tests/WhereReportsStartTest.cpp
        tests/SessionCancelsPendingTest.cpp
        tests/ReportForwardingTest.cpp
        tests/MembersSentFromTheWalTest.cpp
        tests/KeptReportsTest.cpp
        tests/OrderReleaseTest.cpp
        tests/EnginePresenceTest.cpp
        tests/CommandChecksTest.cpp
        tests/HaltAndVoidRequestsTest.cpp
        tests/EndOfDayCopiesTest.cpp
        tests/TradingPhaseRequestsTest.cpp
        tests/ServingWalFollowersTest.cpp
        CommandChecks.cpp
        EndOfDayCopies.cpp
        EnginePresence.cpp
        HaltAndVoidRequests.cpp
        KeptReports.cpp
        OrderRelease.cpp
        MemberSessions.cpp
        SessionCancelsPending.cpp
        ReportForwarding.cpp
        SequencerConfigurationLoader.cpp
        ServingWalFollowers.cpp
        TradingPhaseRequests.cpp
        FirmShares.cpp
        VenueStateFromTheWal.cpp
)

target_include_directories(sequencer_tests PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}
        ${CMAKE_CURRENT_SOURCE_DIR}/../fix_common
        ${FIX_DSL_INCLUDE_DIR}
)

target_link_libraries(sequencer_tests PRIVATE
        pubsub_itc_fw
        pubsub_itc_fw_test_helpers
        tsl::robin_map
        GTest::gtest_main
)

# The same generated headers as the sequencer target, because the tests compile its sources. Without a dependency on a
# generator, building only this target uses the header from before a change to its DSL file, and in a parallel build of
# everything the order is left to chance.
add_dependencies(sequencer_tests fix_orders_generated venue_messages_generated sequencer_test_events_generated topics_registry_generated)

discover_project_tests(sequencer_tests)

install(TARGETS sequencer_tests
        RUNTIME DESTINATION "${CMAKE_INSTALL_BINDIR}"
)

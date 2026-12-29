add_executable(matching_engine_publisher
        MatchingEnginePublisherConfigurationLoader.cpp
        MatchingEnginePublisherThread.cpp
        MatchingEnginePublisher.cpp
)

target_include_directories(matching_engine_publisher PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/../fix_common
        ${CMAKE_CURRENT_SOURCE_DIR}
        ${FIX_DSL_INCLUDE_DIR}
)

target_link_libraries(matching_engine_publisher PRIVATE
        pubsub_itc_fw
)

add_dependencies(matching_engine_publisher
        venue_messages_generated
        matching_engine_publisher_test_events_generated
        pubsub_itc_fw_dsl
        topics_registry_generated
)

# Header files listed explicitly so CLion indexes them correctly.
target_sources(matching_engine_publisher PRIVATE
        MatchingEnginePublisherConfiguration.hpp
        MatchingEnginePublisherConfigurationLoader.hpp
        MatchingEnginePublisherThread.hpp
        MatchingEnginePublisher.hpp
        RecorderBacklogAlarm.hpp
        EndOfDayStop.hpp
)

install(TARGETS matching_engine_publisher
        RUNTIME DESTINATION bin
)

install(FILES
        ${CMAKE_CURRENT_SOURCE_DIR}/matching_engine_publisher_primary.toml
        ${CMAKE_CURRENT_SOURCE_DIR}/matching_engine_publisher_secondary.toml
        DESTINATION etc/matching_engine_publisher
)

add_executable(matching_engine_publisher_tests
        tests/RecorderBacklogAlarmTest.cpp
        tests/EndOfDayStopTest.cpp
        tests/ReplayStopTest.cpp
        tests/ReplayPaceTest.cpp
        tests/MatchingEnginePublisherConfigurationLoaderTest.cpp
        MatchingEnginePublisherConfigurationLoader.cpp
)

target_include_directories(matching_engine_publisher_tests PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}
)

target_link_libraries(matching_engine_publisher_tests PRIVATE
        pubsub_itc_fw
        pubsub_itc_fw_test_helpers
        GTest::gtest_main
)

discover_project_tests(matching_engine_publisher_tests)

install(TARGETS matching_engine_publisher_tests
        RUNTIME DESTINATION "${CMAKE_INSTALL_BINDIR}"
)

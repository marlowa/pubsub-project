# The order activity recorder, which publishes what happens to each order outside the venue
# (docs/pubsub/oar_external_stream.md).
add_library(order_activity_recorder_core STATIC
        OrderActivityRecorderConfigurationLoader.cpp
        OrderEventEncoder.cpp
        RecorderThread.cpp
)

target_include_directories(order_activity_recorder_core PUBLIC
        ${CMAKE_CURRENT_SOURCE_DIR}
        ${FIX_DSL_INCLUDE_DIR}
)

target_link_libraries(order_activity_recorder_core PUBLIC
        external_messaging
        pubsub_itc_fw
)

# order_events.hpp, fix_orders.hpp and leader_follower.hpp are generated, as are the topic messages; all must exist before this
# compiles.
add_dependencies(order_activity_recorder_core order_events_generated fix_orders_generated leader_follower_generated pubsub_itc_fw_dsl)

add_executable(order_activity_recorder
        OrderActivityRecorder.cpp
)

target_link_libraries(order_activity_recorder PRIVATE
        order_activity_recorder_core
)

# Header files listed explicitly so CLion indexes them correctly.
target_sources(order_activity_recorder PRIVATE
        CannotStoreAlarm.hpp
        EncodedRecord.hpp
        OrderActivityRecorder.hpp
        OrderActivityRecorderConfiguration.hpp
        OrderActivityRecorderConfigurationLoader.hpp
        OrderEventEncoder.hpp
        RecorderThread.hpp
        UnconfirmedEvents.hpp
)

install(TARGETS order_activity_recorder
        RUNTIME DESTINATION bin
)

add_executable(order_activity_recorder_tests
        tests/CannotStoreAlarmTest.cpp
        tests/OrderActivityRecorderConfigurationLoaderTest.cpp
        tests/OrderEventEncoderTest.cpp
        tests/RecorderIntegrationTest.cpp
        tests/UnconfirmedEventsTest.cpp
)

target_include_directories(order_activity_recorder_tests PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/../fix_common
)

target_link_libraries(order_activity_recorder_tests PRIVATE
        order_activity_recorder_core
        pubsub_itc_fw_test_helpers
        GTest::gtest_main
)

# This test reads the events with Avro's own library.
if(avro-cpp_FOUND)
    target_sources(order_activity_recorder_tests PRIVATE tests/OrderEventTest.cpp)
    target_compile_definitions(order_activity_recorder_tests PRIVATE ORDER_EVENT_SCHEMA="${AVRO_SCHEMA_DIR}/OrderEvent.avsc")
    target_link_libraries(order_activity_recorder_tests PRIVATE avro-cpp::avrocpp_shared)
endif()

# Tests with a real Kafka. The build has none, so it does not run these: scripts/kafka_recorder_test.py does.
if(ENABLE_KAFKA)
    add_executable(order_activity_recorder_kafka_test
            tests/RecorderKafkaTest.cpp
    )
    target_include_directories(order_activity_recorder_kafka_test PRIVATE
            ${CMAKE_CURRENT_SOURCE_DIR}/../fix_common
    )
    target_link_libraries(order_activity_recorder_kafka_test PRIVATE
            order_activity_recorder_core
            pubsub_itc_fw_test_helpers
            GTest::gtest_main
    )
endif()

include(GoogleTest)
if(ENABLE_TSAN)
    gtest_discover_tests(order_activity_recorder_tests DISCOVERY_MODE PRE_TEST)
else()
    gtest_discover_tests(order_activity_recorder_tests)
endif()

install(TARGETS order_activity_recorder_tests
        RUNTIME DESTINATION "${CMAKE_INSTALL_BINDIR}"
)

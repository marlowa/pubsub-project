# The order activity recorder, which publishes what happens to each order outside the venue
# (docs/pubsub/oar_external_stream.md). Only the tests of the events it publishes are here: the program is not built yet.

# The tests read the events with Avro's own library, so without that library there is nothing to build.
if(avro-cpp_FOUND)
    add_executable(order_activity_recorder_tests
            tests/OrderEventTest.cpp
    )

    target_include_directories(order_activity_recorder_tests PRIVATE ${FIX_DSL_INCLUDE_DIR})
    target_compile_definitions(order_activity_recorder_tests PRIVATE ORDER_EVENT_SCHEMA="${AVRO_SCHEMA_DIR}/OrderEvent.avsc")

    target_link_libraries(order_activity_recorder_tests PRIVATE
            external_messaging
            avro-cpp::avrocpp_shared
            GTest::gtest_main
    )

    add_dependencies(order_activity_recorder_tests order_events_generated)

    include(GoogleTest)
    if(ENABLE_TSAN)
        gtest_discover_tests(order_activity_recorder_tests DISCOVERY_MODE PRE_TEST)
    else()
        gtest_discover_tests(order_activity_recorder_tests)
    endif()

    install(TARGETS order_activity_recorder_tests
            RUNTIME DESTINATION "${CMAKE_INSTALL_BINDIR}"
    )
endif()

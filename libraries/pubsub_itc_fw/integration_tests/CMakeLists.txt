# CMakeLists.txt for pubsub_itc_fw integration tests

# Built under ThreadSanitizer, which is the check made for the threads that share memory in
# WalFollowingIntegrationTest; not under AddressSanitizer.
if(ENABLE_ASAN)
    message(STATUS "Integration tests disabled (AddressSanitizer build)")
    return()
endif()

message(STATUS "Building integration tests for pubsub_itc_fw")

add_executable(pubsub_itc_fw_integration_tests
    OutboundConnectionRetryIntegrationTest.cpp
    PauseReadingIntegrationTest.cpp
    PduBurstIntegrationTest.cpp
    PduProtocolHandlerIntegrationTest.cpp
    RawBytesBackPressureIntegrationTest.cpp
    RawBytesProtocolHandlerIntegrationTest.cpp
    MessagesWaitingIntegrationTest.cpp
    SlowReaderIntegrationTest.cpp
    StatusQueryResponseTest.cpp
    TlsOutboundIntegrationTest.cpp
    TlsProtocolHandlerIntegrationTest.cpp
    TimerHeapUseIntegrationTest.cpp
    TopicPubSubIntegrationTest.cpp
    VariableLengthPduTest.cpp
    WritableNotificationIntegrationTest.cpp
    WalFollowingIntegrationTest.cpp
)

# TimerHeapUseIntegrationTest.cpp replaces the global operator new and delete to count heap use, and declares them
# without noexcept, which the project's rules do not allow. A deallocation function is noexcept whether or not it says
# so, so the replacement means the same either way; Clang nevertheless reports that it differs from the declaration in
# <new>, and GCC does not.
if(CMAKE_CXX_COMPILER_ID MATCHES "Clang")
    set_source_files_properties(TimerHeapUseIntegrationTest.cpp PROPERTIES COMPILE_OPTIONS "-Wno-implicit-exception-spec-mismatch")
endif()

add_dependencies(pubsub_itc_fw_integration_tests
    pubsub_itc_fw_dsl
    fix_orders_generated
    leader_follower_generated
    pubsub_itc_fw_dsl
)

target_link_libraries(pubsub_itc_fw_integration_tests PRIVATE
    pubsub_itc_fw
    pubsub_itc_fw_test_helpers
    GTest::gtest_main
)

target_include_directories(pubsub_itc_fw_integration_tests PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/../include
    ${CMAKE_CURRENT_BINARY_DIR}/../pubsub_itc_fw/pubsub_itc_fw
    ${CMAKE_CURRENT_BINARY_DIR}/../pubsub_itc_fw/dsl
    ${FIX_DSL_INCLUDE_DIR}
)

include(GoogleTest)
# Under ThreadSanitizer the binary cannot be run at build time to list its tests (it needs address
# randomisation turned off, with setarch -R), so the listing waits until the tests are run.
if(ENABLE_TSAN)
    gtest_discover_tests(pubsub_itc_fw_integration_tests
        DISCOVERY_MODE PRE_TEST
        PROPERTIES DEPENDS pubsub_itc_fw_tests
    )
else()
    gtest_discover_tests(pubsub_itc_fw_integration_tests
        PROPERTIES DEPENDS pubsub_itc_fw_tests
    )
endif()

message(STATUS "  Added integration test: OutboundConnectionRetryIntegrationTest")
message(STATUS "  Added integration test: PduBurstIntegrationTest")
message(STATUS "  Added integration test: StatusQueryResponseTest")
message(STATUS "  Added integration test: VariableLengthPduTest")
message(STATUS "  Added integration test: RawBytesProtocolHandlerIntegrationTest")
message(STATUS "  Added integration test: TlsOutboundIntegrationTest")
message(STATUS "  Added integration test: TlsProtocolHandlerIntegrationTest")
message(STATUS "  Added integration test: TopicPubSubIntegrationTest")
message(STATUS "  Added integration test: WritableNotificationIntegrationTest")
message(STATUS "  Added integration test: SlowReaderIntegrationTest")

# Install integration test executable -> bin
install(TARGETS pubsub_itc_fw_integration_tests
    RUNTIME DESTINATION "${CMAKE_INSTALL_BINDIR}"
)

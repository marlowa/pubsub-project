add_executable(binary_order_gateway
        BinaryOrderGatewayConfigurationLoader.cpp
        BinaryOrderGatewayThread.cpp
        BinaryOrderGateway.cpp
)

target_include_directories(binary_order_gateway PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}
        ${CMAKE_CURRENT_SOURCE_DIR}/../fix_common
        ${FIX_DSL_INCLUDE_DIR}
)

# fix_codec for one thing only: its rule for what a decimal number is (FixField::is_decimal), so a
# quantity or price is held to the same rule whichever protocol carried it. Clients speak the
# generated PDUs directly, so there is no FIX text to parse here.
target_link_libraries(binary_order_gateway PRIVATE
        pubsub_itc_fw
        scram_crypto
        fix_codec
        tsl::robin_map
)

# venue_messages_generated: BinaryOrderGatewayThread.hpp includes venue_messages.hpp, which is generated.
add_dependencies(binary_order_gateway fix_orders_generated binary_session_generated authentication_generated venue_messages_generated)

# Header files listed explicitly so CLion indexes them correctly.
target_sources(binary_order_gateway PRIVATE
        BinaryCommandChecks.hpp
        BinaryOrderGateway.hpp
        BinaryOrderGatewayConfiguration.hpp
        BinaryOrderGatewayConfigurationLoader.hpp
        BinaryOrderGatewayThread.hpp
        BinarySession.hpp
)

install(TARGETS binary_order_gateway
        RUNTIME DESTINATION bin
)

install(FILES ${CMAKE_CURRENT_SOURCE_DIR}/binary_order_gateway_a.toml
              ${CMAKE_CURRENT_SOURCE_DIR}/binary_order_gateway_b.toml
        DESTINATION etc/binary_order_gateway
)

# ── Reference client ──────────────────────────────────────────────────────────
# Drives the gateway end to end against the live pipeline, and doubles as the
# worked example of what a binary client must do. It uses plain sockets and the
# generated codecs rather than the framework, to show that a client needs nothing
# from pubsub_itc_fw but the PDU header layout.
add_executable(binary_client
        tools/BinaryClientMain.cpp
)

target_include_directories(binary_client PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}
        ${FIX_DSL_INCLUDE_DIR}
)

target_link_libraries(binary_client PRIVATE
        pubsub_itc_fw
)

add_dependencies(binary_client fix_orders_generated binary_session_generated)

install(TARGETS binary_client
        RUNTIME DESTINATION bin
)

# ── Load generator ────────────────────────────────────────────────────────────
# The counterpart of the Python FIX client in python/tools/fix_file_client,
# which perf_run.py drives against the FIX gateway. It reports its own
# sent and received counts and each order's round trip, and perf_run.py
# takes its exit as the end of the load.
add_executable(binary_load_client
        tools/BinaryLoadClientMain.cpp
)

target_include_directories(binary_load_client PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}
        ${FIX_DSL_INCLUDE_DIR}
)

target_link_libraries(binary_load_client PRIVATE
        pubsub_itc_fw
        pthread
)

add_dependencies(binary_load_client fix_orders_generated binary_session_generated)

install(TARGETS binary_load_client
        RUNTIME DESTINATION bin
)

# ── Unit tests ────────────────────────────────────────────────────────────────
add_executable(binary_order_gateway_tests
        tests/BinaryCommandChecksTest.cpp
        tests/DecodersRandomInputTest.cpp
        tests/BinaryProtocolTest.cpp
        tests/BinaryRejectionsTest.cpp
        tests/LastReportNamedTest.cpp
        tests/MemberLivenessTest.cpp
        tests/PossibleRepeatTest.cpp
        tests/BinaryOrderGatewayConfigurationLoaderTest.cpp
        BinaryOrderGatewayConfigurationLoader.cpp
)

target_include_directories(binary_order_gateway_tests PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}
        ${CMAKE_CURRENT_SOURCE_DIR}/../fix_common
        ${FIX_DSL_INCLUDE_DIR}
)

target_link_libraries(binary_order_gateway_tests PRIVATE
        pubsub_itc_fw
        pubsub_itc_fw_test_helpers
        fix_codec
        GTest::gtest_main
)

add_dependencies(binary_order_gateway_tests fix_orders_generated binary_session_generated venue_messages_generated)

discover_project_tests(binary_order_gateway_tests)

install(TARGETS binary_order_gateway_tests
        RUNTIME DESTINATION "${CMAKE_INSTALL_BINDIR}"
)

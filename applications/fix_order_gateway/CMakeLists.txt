add_executable(fix_order_gateway
        FixCapture.cpp
        FixRejections.cpp
        FixOrderGatewayConfigurationLoader.cpp
        FixOrderGatewayThread.cpp
        FixOrderGateway.cpp
)

target_include_directories(fix_order_gateway PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}
        ${CMAKE_CURRENT_SOURCE_DIR}/../fix_common
        ${FIX_DSL_INCLUDE_DIR}
)

target_link_libraries(fix_order_gateway PRIVATE
        fix_session
        pubsub_itc_fw
        scram_crypto
        fix_codec
        tsl::robin_map
)

# fix_codec is header-only; its generated dictionary header must exist before the
# gateway compiles. The migration onto fix_codec (inbound parse + validate) is
# documented in docs/venue/fix_order_gateway.md.
# venue_messages_generated: FixOrderGatewayThread.hpp includes venue_messages.hpp, which is generated.
add_dependencies(fix_order_gateway fix_orders_generated authentication_generated fix_dictionary_generated venue_messages_generated fix_order_gateway_test_events_generated)

# Header files listed explicitly so CLion indexes them correctly.
target_sources(fix_order_gateway PRIVATE
        FixCapture.hpp
        FixOrderGatewayConfiguration.hpp
        FixOrderGatewayConfigurationLoader.hpp
        FixOrderGatewayThread.hpp
        FixSession.hpp
        FixOrderGateway.hpp
)

install(TARGETS fix_order_gateway
        RUNTIME DESTINATION bin
)

install(FILES ${CMAKE_CURRENT_SOURCE_DIR}/fix_order_gateway_a.toml
              ${CMAKE_CURRENT_SOURCE_DIR}/fix_order_gateway_b.toml
        DESTINATION etc/fix_order_gateway
)

# ── Unit tests ────────────────────────────────────────────────────────────────
add_executable(fix_order_gateway_tests
        tests/SeqNumRangesTest.cpp
        tests/FixCaptureTest.cpp
        tests/FixRejectionsTest.cpp
        tests/FixGroupLimitsTest.cpp
        tests/FixInputRandomTest.cpp
        tests/GatewayMetricsTest.cpp
        tests/OrderPathMetricsTest.cpp
        tests/PoolMetricsReporterTest.cpp
        FixCapture.cpp
        FixRejections.cpp
        tests/FixOrderGatewayConfigurationLoaderTest.cpp
        FixOrderGatewayConfigurationLoader.cpp
)

target_include_directories(fix_order_gateway_tests PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}
        ${CMAKE_CURRENT_SOURCE_DIR}/../fix_common
        ${FIX_DSL_INCLUDE_DIR}
)

target_link_libraries(fix_order_gateway_tests PRIVATE
        fix_session
        pubsub_itc_fw
        pubsub_itc_fw_test_helpers
        fix_codec
        tsl::robin_map
        GTest::gtest_main
)

# venue_messages_generated: GatewayRefusal.hpp, which FixRejectionsTest.cpp includes, includes venue_messages.hpp, which is generated.
add_dependencies(fix_order_gateway_tests fix_dictionary_generated fix_orders_generated venue_messages_generated)

discover_project_tests(fix_order_gateway_tests)

install(TARGETS fix_order_gateway_tests
        RUNTIME DESTINATION "${CMAKE_INSTALL_BINDIR}"
)

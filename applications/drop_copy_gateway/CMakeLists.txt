# The drop copy service: it sends each drop copy client a copy of the execution reports of the comp ids in its scope,
# read from the matching engine publishers' execution_reports topic. See docs/venue/drop_copy.md.
add_library(drop_copy_gateway_core STATIC
        DropCopyConfigurationLoader.cpp
        SessionNumbers.cpp
)

target_include_directories(drop_copy_gateway_core PUBLIC
        ${CMAKE_CURRENT_SOURCE_DIR}
)

target_link_libraries(drop_copy_gateway_core PUBLIC
        pubsub_itc_fw
        tsl::robin_map
)

add_executable(drop_copy_gateway
        DropCopyThread.cpp
        DropCopy.cpp
)

target_include_directories(drop_copy_gateway PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}
        ${CMAKE_CURRENT_SOURCE_DIR}/../fix_common
        ${FIX_DSL_INCLUDE_DIR}
)

target_link_libraries(drop_copy_gateway PRIVATE
        drop_copy_gateway_core
        fix_session
        pubsub_itc_fw
        scram_crypto
        fix_codec
        tsl::robin_map
)

# authentication.hpp and fix_orders.hpp are generated, as are the topic messages; all must exist before this compiles.
add_dependencies(drop_copy_gateway authentication_generated fix_orders_generated fix_dictionary_generated pubsub_itc_fw_dsl)

# Header files listed explicitly so CLion indexes them correctly.
target_sources(drop_copy_gateway PRIVATE
        DropCopy.hpp
        DropCopyConfiguration.hpp
        DropCopyConfigurationLoader.hpp
        DropCopyScope.hpp
        DropCopyThread.hpp
        SessionNumbers.hpp
)

install(TARGETS drop_copy_gateway
        RUNTIME DESTINATION bin
)

install(FILES
        ${CMAKE_CURRENT_SOURCE_DIR}/drop_copy_gateway_a.toml
        ${CMAKE_CURRENT_SOURCE_DIR}/drop_copy_gateway_b.toml
        DESTINATION etc/drop_copy_gateway
)

# ── Unit tests ────────────────────────────────────────────────────────────────
add_executable(drop_copy_gateway_tests
        tests/DropCopyConfigurationLoaderTest.cpp
        tests/DropCopyScopeTest.cpp
        tests/FallingBehindTest.cpp
        tests/ReportsPublishedBeforeLogonTest.cpp
        tests/SessionNumbersTest.cpp
)

target_link_libraries(drop_copy_gateway_tests PRIVATE
        drop_copy_gateway_core
        pubsub_itc_fw_test_helpers
        GTest::gtest_main
)

include(GoogleTest)
if(ENABLE_TSAN)
    gtest_discover_tests(drop_copy_gateway_tests DISCOVERY_MODE PRE_TEST)
else()
    gtest_discover_tests(drop_copy_gateway_tests)
endif()

install(TARGETS drop_copy_gateway_tests
        RUNTIME DESTINATION "${CMAKE_INSTALL_BINDIR}"
)

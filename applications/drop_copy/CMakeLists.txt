# The drop copy service: it sends each drop copy client a copy of the execution reports of the comp ids in its scope,
# read from the matching engine publishers' execution_reports topic. See docs/venue/drop_copy.md.
add_library(drop_copy_core STATIC
        DropCopyConfigurationLoader.cpp
        SessionNumbers.cpp
)

target_include_directories(drop_copy_core PUBLIC
        ${CMAKE_CURRENT_SOURCE_DIR}
)

target_link_libraries(drop_copy_core PUBLIC
        pubsub_itc_fw
        tsl::robin_map
)

add_executable(drop_copy
        DropCopyThread.cpp
        DropCopy.cpp
)

target_include_directories(drop_copy PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}
        ${CMAKE_CURRENT_SOURCE_DIR}/../fix_common
        ${FIX_DSL_INCLUDE_DIR}
)

target_link_libraries(drop_copy PRIVATE
        drop_copy_core
        fix_session
        pubsub_itc_fw
        scram_crypto
        fix_codec
        tsl::robin_map
)

# authentication.hpp and fix_orders.hpp are generated, as are the topic messages; all must exist before this compiles.
add_dependencies(drop_copy authentication_generated fix_orders_generated fix_dictionary_generated pubsub_itc_fw_dsl)

# Header files listed explicitly so CLion indexes them correctly.
target_sources(drop_copy PRIVATE
        DropCopy.hpp
        DropCopyConfiguration.hpp
        DropCopyConfigurationLoader.hpp
        DropCopyScope.hpp
        DropCopyThread.hpp
        SessionNumbers.hpp
)

install(TARGETS drop_copy
        RUNTIME DESTINATION bin
)

install(FILES
        ${CMAKE_CURRENT_SOURCE_DIR}/drop_copy.toml
        DESTINATION etc/drop_copy
)

# ── Unit tests ────────────────────────────────────────────────────────────────
add_executable(drop_copy_tests
        tests/DropCopyConfigurationLoaderTest.cpp
        tests/DropCopyScopeTest.cpp
        tests/FallingBehindTest.cpp
        tests/SessionNumbersTest.cpp
)

target_link_libraries(drop_copy_tests PRIVATE
        drop_copy_core
        pubsub_itc_fw_test_helpers
        GTest::gtest_main
)

include(GoogleTest)
if(ENABLE_TSAN)
    gtest_discover_tests(drop_copy_tests DISCOVERY_MODE PRE_TEST)
else()
    gtest_discover_tests(drop_copy_tests)
endif()

install(TARGETS drop_copy_tests
        RUNTIME DESTINATION "${CMAKE_INSTALL_BINDIR}"
)

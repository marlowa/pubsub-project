# The FIX code that the FIX gateway and the drop copy service share: the parser that frames and checks each inbound
# message, the serialiser that writes each outbound one, the message types, and the checks of an inbound message's
# sequence number. docs/venue/drop_copy.md, section 4.1, says why the session logic that uses them is not shared.
add_library(fix_session STATIC
        FixParser.cpp
        FixSerialiser.cpp
        InboundSequence.cpp
)

target_include_directories(fix_session PUBLIC
        ${CMAKE_CURRENT_SOURCE_DIR}
)

target_link_libraries(fix_session PUBLIC
        pubsub_itc_fw
        fix_codec
)

# fix_codec is header-only, and its dictionary header is generated, so it must exist before this library compiles.
add_dependencies(fix_session fix_dictionary_generated)

# Header files listed explicitly so CLion indexes them correctly.
target_sources(fix_session PRIVATE
        FixMessage.hpp
        FixParser.hpp
        FixSerialiser.hpp
        InboundSequence.hpp
)

# ── Unit tests ────────────────────────────────────────────────────────────────
add_executable(fix_session_tests
        tests/FixParserTest.cpp
        tests/FixSerialiserTest.cpp
        tests/InboundSequenceTest.cpp
)

target_link_libraries(fix_session_tests PRIVATE
        fix_session
        pubsub_itc_fw_test_helpers
        GTest::gtest_main
)

include(GoogleTest)
if(ENABLE_TSAN)
    gtest_discover_tests(fix_session_tests DISCOVERY_MODE PRE_TEST)
else()
    gtest_discover_tests(fix_session_tests)
endif()

install(TARGETS fix_session_tests
        RUNTIME DESTINATION "${CMAKE_INSTALL_BINDIR}"
)

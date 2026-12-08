# The FIX code that the FIX gateway and the drop copy service share: the parser that frames and checks each inbound
# message, the serialiser that writes each outbound session message, the encoder that writes each execution report and
# refused cancel, the message types, the count of which inbound bytes a reader has not yet seen, the checks of an
# inbound message's sequence number, and the session layer that uses them (docs/fix/session_layer.md).
add_library(fix_session STATIC
        FixErEncoder.cpp
        FixParser.cpp
        FixSerialiser.cpp
        FixSessionLayer.cpp
        InboundSequence.cpp
)

target_include_directories(fix_session PUBLIC
        ${CMAKE_CURRENT_SOURCE_DIR}
        ${FIX_DSL_INCLUDE_DIR}
)

# CancelRejection.hpp, which the encoder uses to write a refused cancel.
target_include_directories(fix_session PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/../fix_common
)

target_link_libraries(fix_session PUBLIC
        pubsub_itc_fw
        fix_codec
)

# fix_codec is header-only, and its dictionary header is generated, as is fix_orders.hpp, which holds the execution
# report the encoder reads; both must exist before this library compiles.
add_dependencies(fix_session fix_dictionary_generated fix_orders_generated)

# Header files listed explicitly so CLion indexes them correctly.
target_sources(fix_session PRIVATE
        FixErEncoder.hpp
        FixMessage.hpp
        FixParser.hpp
        FixSerialiser.hpp
        FixSessionLayer.hpp
        InboundByteCursor.hpp
        InboundSequence.hpp
        ResendSummary.hpp
        SessionLayerOwnerInterface.hpp
        SessionLayerSettings.hpp
)

# ── Unit tests ────────────────────────────────────────────────────────────────
add_executable(fix_session_tests
        tests/FixErEncoderTest.cpp
        tests/FixParserTest.cpp
        tests/FixSerialiserTest.cpp
        tests/FixSessionLayerTest.cpp
        tests/InboundByteCursorTest.cpp
        tests/InboundSequenceTest.cpp
)

# FixErEncoderTest.cpp checks the encoder's choice of report with CancelRejection.hpp.
target_include_directories(fix_session_tests PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/../fix_common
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

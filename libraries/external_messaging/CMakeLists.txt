# What the venue's programs use to publish to a messaging system outside the venue (docs/pubsub/oar_external_stream.md).
# It holds the writer of Avro's binary encoding, which the code the DSL generator makes for external topics uses; the interface
# a program publishes through; the reading of its configuration; the implementation for Kafka, unless ENABLE_KAFKA is off; and
# the implementation for tests. It knows nothing of orders or of any one program.
add_library(external_messaging STATIC
        ConfigurationSectionReader.cpp
        ExternalMessagingConfiguration.cpp
        ExternalMessagingConfigurationLoader.cpp
        ProducerFactory.cpp
        RegisteredSchemaCheck.cpp
        SchemaRegistryStartupCheck.cpp
        TestMessagingSystem.cpp
        TestProducer.cpp
)

target_include_directories(external_messaging PUBLIC
        ${CMAKE_CURRENT_SOURCE_DIR}/..
)

target_link_libraries(external_messaging PUBLIC pubsub_itc_fw)

if(ENABLE_KAFKA)
    target_sources(external_messaging PRIVATE
            KafkaClient.cpp
            KafkaMessagePosition.cpp
            KafkaProducer.cpp
            KafkaProperties.cpp
            KafkaReportThread.cpp
            SchemaRegistryClient.cpp
    )
    target_compile_definitions(external_messaging PUBLIC EXTERNAL_MESSAGING_HAS_KAFKA)
    target_link_libraries(external_messaging PUBLIC RdKafka::rdkafka CURL::libcurl)
    if(ENABLE_KAFKA_KERBEROS)
        target_compile_definitions(external_messaging PUBLIC EXTERNAL_MESSAGING_HAS_KERBEROS)
    endif()
endif()

# A DSL file with a field of every type an external message can hold, so that the tests check the generated encoder for
# each of them and not only for those the venue's real events use.
set(EVERY_AVRO_TYPE_DIR "${CMAKE_CURRENT_BINARY_DIR}/generated")
add_custom_command(
    OUTPUT "${EVERY_AVRO_TYPE_DIR}/every_avro_type.hpp" "${EVERY_AVRO_TYPE_DIR}/EveryAvroType.avsc"
    COMMAND ${GENERATOR_PYTHON} "${FIX_DSL_GENERATOR}"
            "${CMAKE_CURRENT_SOURCE_DIR}/tests/every_avro_type.dsl"
            --namespace every_avro_type
            --avro-encoder "${EVERY_AVRO_TYPE_DIR}/every_avro_type.hpp"
            --avro-namespace every_avro_type
            --avro-schema-dir "${EVERY_AVRO_TYPE_DIR}"
    DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/tests/every_avro_type.dsl" "${FIX_DSL_GENERATOR}" ${FIX_DSL_GENERATOR_MODULES}
    COMMENT "Generating every_avro_type.hpp and EveryAvroType.avsc for the tests"
    VERBATIM
)

add_executable(external_messaging_tests
        tests/AvroBinaryWriterTest.cpp
        tests/ExternalMessagingConfigurationLoaderTest.cpp
        tests/KafkaStatisticsTest.cpp
        tests/ProducerFactoryTest.cpp
        tests/RegisteredSchemaCheckTest.cpp
        tests/TestProducerTest.cpp
        "${EVERY_AVRO_TYPE_DIR}/every_avro_type.hpp"
)

target_include_directories(external_messaging_tests PRIVATE ${EVERY_AVRO_TYPE_DIR})

target_link_libraries(external_messaging_tests PRIVATE
        external_messaging
        pubsub_itc_fw_test_helpers
        GTest::gtest_main
)

if(ENABLE_KAFKA)
    target_sources(external_messaging_tests PRIVATE
            tests/KafkaPartsTest.cpp
            tests/KafkaProducerFactoryTest.cpp
            tests/KafkaProducerTest.cpp
            tests/SchemaRegistryClientTest.cpp
            tests/SchemaRegistryStartupCheckTest.cpp
    )
endif()

if(avro-cpp_FOUND)
    target_sources(external_messaging_tests PRIVATE tests/GeneratedAvroEncoderTest.cpp)
    target_compile_definitions(external_messaging_tests PRIVATE EVERY_AVRO_TYPE_SCHEMA="${EVERY_AVRO_TYPE_DIR}/EveryAvroType.avsc")
    target_link_libraries(external_messaging_tests PRIVATE avro-cpp::avrocpp_shared)
endif()

discover_project_tests(external_messaging_tests)

install(TARGETS external_messaging_tests
        RUNTIME DESTINATION "${CMAKE_INSTALL_BINDIR}"
)

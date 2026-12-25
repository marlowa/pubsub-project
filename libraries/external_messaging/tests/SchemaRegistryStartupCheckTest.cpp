// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

/**
 * @file SchemaRegistryStartupCheckTest.cpp
 * @brief Tests of the check a program makes of the schema registry as it starts, when there is no registry to ask.
 *
 * What the check does with each answer a registry can give is tested in RegisteredSchemaCheckTest.cpp, and asking a real registry is
 * tested by scripts/schema_registry_test.py.
 */

#include <chrono>
#include <cstdint>
#include <fstream>
#include <string>
#include <string_view>
#include <vector>

#include <gtest/gtest.h>

#include <external_messaging/DeclaredTopic.hpp>
#include <external_messaging/ExternalMessagingConfiguration.hpp>
#include <external_messaging/ExternalMessagingSystem.hpp>
#include <external_messaging/KafkaConnectionConfiguration.hpp>
#include <external_messaging/ProgramTopic.hpp>
#include <external_messaging/RegisteredSchema.hpp>
#include <external_messaging/SchemaRegistryStartupCheck.hpp>
#include <pubsub_itc_fw/FwLogLevel.hpp>
#include <pubsub_itc_fw/tests_common/LoggerWithSink.hpp>
#include <pubsub_itc_fw/tests_common/ScratchDirectory.hpp>

namespace external_messaging::tests {

namespace {

enum class ExternalTopic : int32_t { order_events };

std::string_view to_string([[maybe_unused]] ExternalTopic topic) {
    return "order_events";
}

constexpr int32_t registry_id = 17;

const std::vector<ProgramTopic> produces{{DeclaredTopic(ExternalTopic::order_events), "OrderEvent", 3, R"({"type":"record","name":"OrderEvent"})"}};

} // un-named namespace

TEST(SchemaRegistryStartupCheckTest, TheTestSystemHasNoRegistryToAsk) {
    pubsub_itc_fw::tests_common::LoggerWithSink logger{pubsub_itc_fw::FwLogLevel::Info};
    ExternalMessagingConfiguration configuration;
    configuration.system = ExternalMessagingSystem::Test;
    EXPECT_EQ(check_registered_schemas(logger.logger, configuration, produces), "");
    EXPECT_TRUE(logger.records().empty());
}

TEST(SchemaRegistryStartupCheckTest, ARegistryThatCannotBeReachedIsWarnedOfAndTheProgramStarts) {
    pubsub_itc_fw::tests_common::LoggerWithSink logger{pubsub_itc_fw::FwLogLevel::Info};
    KafkaConnectionConfiguration kafka;
    // Only an administrator's program may listen at port 1, and nothing does.
    kafka.registry.url = "https://localhost:1/apis/ccompat/v7";
    kafka.registry.trusted_certificates_file = pubsub_itc_fw::tests_common::make_scratch_directory("schema_registry_startup_check_test") + "/authority.pem";
    std::ofstream(kafka.registry.trusted_certificates_file) << "not read, because there is no connection\n";
    kafka.registry.startup_check_timeout = std::chrono::milliseconds(200);
    kafka.schemas = {RegisteredSchema{"OrderEvent", 3, registry_id}};
    ExternalMessagingConfiguration configuration;
    configuration.system = ExternalMessagingSystem::Kafka;
    configuration.kafka = kafka;

    EXPECT_EQ(check_registered_schemas(logger.logger, configuration, produces), "");
    EXPECT_TRUE(logger.contains_message("could not be asked whether its schema number 17 is version 3 of OrderEvent"));
}

} // namespaces

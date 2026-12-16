// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

/**
 * @file SchemaRegistryClientTest.cpp
 * @brief Tests of asking for a schema when there is no registry. scripts/schema_registry_test.py tests it with a real one.
 */

#include <chrono>
#include <fstream>
#include <string>

#include <gtest/gtest.h>

#include <external_messaging/SchemaRegistryAnswer.hpp>
#include <external_messaging/SchemaRegistryClient.hpp>
#include <external_messaging/SchemaRegistryConfiguration.hpp>
#include <pubsub_itc_fw/tests_common/ScratchDirectory.hpp>

namespace external_messaging::tests {

TEST(SchemaRegistryClientTest, ARegistryThatIsNotThereGivesNoAnswer) {
    SchemaRegistryConfiguration configuration;
    // Only an administrator's program may listen at port 1, and nothing does.
    configuration.url = "https://localhost:1/apis/ccompat/v7";
    configuration.trusted_certificates_file = pubsub_itc_fw::tests_common::make_scratch_directory("schema_registry_client_test") + "/authority.pem";
    std::ofstream(configuration.trusted_certificates_file) << "not read, because there is no connection\n";
    configuration.username = "recorder";
    configuration.password = "a password";

    const SchemaRegistryClient client(configuration);
    const SchemaRegistryAnswer answer = client.fetch_schema(17, std::chrono::seconds{5});
    EXPECT_EQ(answer.kind, SchemaRegistryAnswer::Kind::NoAnswer);
    EXPECT_NE(answer.text.find("localhost port 1"), std::string::npos) << answer.text;
    EXPECT_EQ(answer.text.find("a password"), std::string::npos) << answer.text;
}

} // namespaces

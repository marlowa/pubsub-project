// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

/**
 * @file RegisteredSchemaCheckTest.cpp
 * @brief Tests of what a program does with the schema registry's answers as it starts. A function stands for the registry.
 *        scripts/schema_registry_test.py tests the same with a real one.
 */

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

#include <gtest/gtest.h>

#include <external_messaging/RegisteredSchema.hpp>
#include <external_messaging/RegisteredSchemaCheck.hpp>
#include <external_messaging/SchemaRegistryAnswer.hpp>
#include <pubsub_itc_fw/FwLogLevel.hpp>
#include <pubsub_itc_fw/tests_common/LoggerWithSink.hpp>

namespace external_messaging::tests {

namespace {

const std::string schema = R"({"type": "record", "doc": "It says \" here: ", "fields": []})";

} // un-named namespace

class RegisteredSchemaCheckTest : public ::testing::Test {
  protected:
    // Checks against a registry that gives these answers in turn, and the last of them from then on.
    std::string check(const std::vector<SchemaRegistryAnswer>& answers, std::chrono::milliseconds time_limit = std::chrono::milliseconds{300}) {
        const RegisteredSchemaCheck schema_check(
            logger_.logger,
            [this, &answers](int32_t registry_id, std::chrono::milliseconds limit) {
                EXPECT_EQ(registry_id, 17);
                EXPECT_GT(limit.count(), 0);
                const size_t position = times_asked_ < answers.size() ? times_asked_ : answers.size() - 1;
                ++times_asked_;
                return answers[position];
            },
            time_limit);
        return schema_check.check(RegisteredSchema{"OrderEvent", 3, 17}, schema);
    }

    pubsub_itc_fw::tests_common::LoggerWithSink logger_{pubsub_itc_fw::FwLogLevel::Info};
    size_t times_asked_{0};
};

TEST_F(RegisteredSchemaCheckTest, TheSameSchemaIsConfirmed) {
    EXPECT_EQ(check({{SchemaRegistryAnswer::Kind::Schema, schema}}), "");
    EXPECT_EQ(times_asked_, 1U);
    EXPECT_TRUE(logger_.contains_message("the schema registry confirms that version 3 of OrderEvent is its schema number 17"));
}

TEST_F(RegisteredSchemaCheckTest, ADifferentSchemaStopsTheProgram) {
    const std::string refusal = check({{SchemaRegistryAnswer::Kind::Schema, R"({"type": "record"})"}});
    EXPECT_NE(refusal.find("schema number 17 is not version 3 of OrderEvent"), std::string::npos) << refusal;
    EXPECT_FALSE(logger_.contains_message("confirms"));
}

TEST_F(RegisteredSchemaCheckTest, ASchemaThatAppearsWhileTheRegistryStartsIsConfirmed) {
    EXPECT_EQ(check({{SchemaRegistryAnswer::Kind::NoAnswer, "refused"},
                     {SchemaRegistryAnswer::Kind::NoSuchSchema, "missing"},
                     {SchemaRegistryAnswer::Kind::Schema, schema}},
                    std::chrono::seconds{30}),
              "");
    EXPECT_EQ(times_asked_, 3U);
    EXPECT_TRUE(logger_.contains_message("confirms"));
    EXPECT_FALSE(logger_.contains_message("missing"));
}

TEST_F(RegisteredSchemaCheckTest, ADifferentSchemaThatAppearsLaterStopsTheProgram) {
    EXPECT_NE(check({{SchemaRegistryAnswer::Kind::NoSuchSchema, "missing"}, {SchemaRegistryAnswer::Kind::Schema, "{}"}}, std::chrono::seconds{30}), "");
}

TEST_F(RegisteredSchemaCheckTest, ARegistryThatHasLostItsDataIsAnErrorAndDoesNotStopTheProgram) {
    const auto started = std::chrono::steady_clock::now();
    EXPECT_EQ(check({{SchemaRegistryAnswer::Kind::NoSuchSchema, "it holds no schema with number 17"}}, std::chrono::seconds{1}), "");
    const auto taken = std::chrono::steady_clock::now() - started;
    EXPECT_GE(taken, std::chrono::milliseconds{600}) << "it did not go on asking";
    EXPECT_LE(taken, std::chrono::seconds{5});
    EXPECT_GT(times_asked_, 1U);
    EXPECT_TRUE(logger_.contains_message("ERROR"));
    EXPECT_TRUE(logger_.contains_message("it holds no schema with number 17. It has probably lost its data"));
}

TEST_F(RegisteredSchemaCheckTest, ARegistryThatCannotBeReachedIsAWarningAndDoesNotStopTheProgram) {
    EXPECT_EQ(check({{SchemaRegistryAnswer::Kind::NoAnswer, "the connection was refused"}}), "");
    EXPECT_TRUE(logger_.contains_message("WARNING"));
    EXPECT_TRUE(logger_.contains_message("the connection was refused"));
}

TEST_F(RegisteredSchemaCheckTest, OnlyTheLayoutOfASchemaMayDiffer) {
    EXPECT_TRUE(RegisteredSchemaCheck::is_same_schema(schema, "{\n  \"type\":\"record\",\r\n\t\"doc\":\"It says \\\" here: \",\"fields\":[ ]}\n"));
    // White space inside a string is part of it, whether or not the string holds an escaped quotation mark.
    EXPECT_FALSE(RegisteredSchemaCheck::is_same_schema(schema, R"({"type": "record", "doc": "It says \" here:", "fields": []})"));
    EXPECT_FALSE(RegisteredSchemaCheck::is_same_schema(R"({"doc": "ends with \\", "name": "a b"})", R"({"doc": "ends with \\", "name": "ab"})"));
    EXPECT_FALSE(RegisteredSchemaCheck::is_same_schema(schema, ""));
}

} // namespaces

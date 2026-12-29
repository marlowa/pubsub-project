// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

/**
 * @brief Unit tests for TomlConfiguration.
 *
 * Tests cover:
 *   - load_string: valid and invalid TOML
 *   - set / get_required for all supported types
 *   - Nested key access using dotted path notation
 *   - Duration suffix parsing and lossless/lossy conversion rules
 *   - get_required read_error paths: missing key, wrong type, out-of-range
 *   - get_required_except: throws ConfigurationException on read_error
 *   - Multiple fetches in a try block using get_required_except
 *   - load_file: missing file returns read_error
 */

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <string>
#include <tuple>
#include <vector>

#include <fmt/format.h>
#include <gtest/gtest.h>

#include <pubsub_itc_fw/ConfigurationException.hpp>
#include <pubsub_itc_fw/TomlConfiguration.hpp>

#include <pubsub_itc_fw/tests_common/ScratchDirectory.hpp>
namespace pubsub_itc_fw::tests {

class TomlConfigurationTest : public ::testing::Test {
  protected:
    TomlConfiguration config;
};

// load_string

TEST_F(TomlConfigurationTest, LoadStringValidToml) {
    auto [ok, error] = config.load_string(R"(
        [gateway]
        sender_comp_id = "GATEWAY"
        listen_port = 9878
    )");
    EXPECT_TRUE(ok);
    EXPECT_TRUE(error.empty());
}

TEST_F(TomlConfigurationTest, LoadStringInvalidTomlReturnsFalse) {
    auto [ok, error] = config.load_string("this is not valid toml ][[[");
    EXPECT_FALSE(ok);
    EXPECT_FALSE(error.empty());
}

TEST_F(TomlConfigurationTest, LoadStringInvalidTomlIncludesLineNumber) {
    auto [ok, error] = config.load_string("key = \n][[[");
    EXPECT_FALSE(ok);
    // Error message should contain a line number
    EXPECT_NE(error.find("line"), std::string::npos);
}

TEST_F(TomlConfigurationTest, LoadStringLeavesConfigUnchangedOnFailure) {
    // Load valid config first
    auto [ok1, error1] = config.load_string(R"(name = "original")");
    EXPECT_TRUE(ok1);

    // Attempt to load invalid config -- should leave config unchanged
    auto [ok2, error2] = config.load_string("not valid ][");
    EXPECT_FALSE(ok2);

    // Original value should still be accessible
    std::string name;
    auto [ok3, error3] = config.get_required("name", name);
    EXPECT_TRUE(ok3);
    EXPECT_EQ(name, "original");
}

// load_file

TEST_F(TomlConfigurationTest, LoadFileNonExistentFileReturnsFalse) {
    auto [ok, error] = config.load_file(pubsub_itc_fw::tests_common::scratch_path_that_does_not_exist("config.toml"));
    EXPECT_FALSE(ok);
    EXPECT_FALSE(error.empty());
}

// set / get_required: std::string

TEST_F(TomlConfigurationTest, SetAndGetString) {
    config.set("name", std::string{"hello"});
    std::string value;
    auto [ok, error] = config.get_required("name", value);
    EXPECT_TRUE(ok);
    EXPECT_EQ(value, "hello");
}

TEST_F(TomlConfigurationTest, GetStringMissingKeyReturnsFalse) {
    std::string value;
    auto [ok, error] = config.get_required("missing_key", value);
    EXPECT_FALSE(ok);
    EXPECT_FALSE(error.empty());
    EXPECT_NE(error.find("missing_key"), std::string::npos);
}

TEST_F(TomlConfigurationTest, GetStringWrongTypeReturnsFalse) {
    config.set("count", int32_t{42});
    std::string value;
    auto [ok, error] = config.get_required("count", value);
    EXPECT_FALSE(ok);
    EXPECT_FALSE(error.empty());
}

// set / get_required: bool

TEST_F(TomlConfigurationTest, SetAndGetBoolTrue) {
    config.set("flag", true);
    bool value = false;
    auto [ok, error] = config.get_required("flag", value);
    EXPECT_TRUE(ok);
    EXPECT_TRUE(value);
}

TEST_F(TomlConfigurationTest, SetAndGetBoolFalse) {
    config.set("flag", false);
    bool value = true;
    auto [ok, error] = config.get_required("flag", value);
    EXPECT_TRUE(ok);
    EXPECT_FALSE(value);
}

TEST_F(TomlConfigurationTest, GetBoolWrongTypeReturnsFalse) {
    config.set("name", std::string{"hello"});
    bool value = false;
    auto [ok, error] = config.get_required("name", value);
    EXPECT_FALSE(ok);
}

// set / get_required: int32_t

TEST_F(TomlConfigurationTest, SetAndGetInt32) {
    config.set("port", int32_t{9878});
    int32_t value = 0;
    auto [ok, error] = config.get_required("port", value);
    EXPECT_TRUE(ok);
    EXPECT_EQ(value, 9878);
}

TEST_F(TomlConfigurationTest, GetInt32OutOfRangeReturnsFalse) {
    // Set a value that is valid int64 but out of int32 range
    config.set("big", int64_t{3'000'000'000LL});
    int32_t value = 0;
    auto [ok, error] = config.get_required("big", value);
    EXPECT_FALSE(ok);
    EXPECT_NE(error.find("range"), std::string::npos);
}

// set / get_required: int64_t

TEST_F(TomlConfigurationTest, SetAndGetInt64) {
    config.set("big", int64_t{3'000'000'000LL});
    int64_t value = 0;
    auto [ok, error] = config.get_required("big", value);
    EXPECT_TRUE(ok);
    EXPECT_EQ(value, 3'000'000'000LL);
}

// set / get_required: double

TEST_F(TomlConfigurationTest, SetAndGetDouble) {
    config.set("ratio", 3.14);
    double value = 0.0;
    auto [ok, error] = config.get_required("ratio", value);
    EXPECT_TRUE(ok);
    EXPECT_DOUBLE_EQ(value, 3.14);
}

// Nested key access

TEST_F(TomlConfigurationTest, SetAndGetNestedKey) {
    config.set("gateway.sender_comp_id", std::string{"GATEWAY"});
    config.set("gateway.listen_port", int32_t{9878});

    std::string sender;
    int32_t port = 0;
    auto [ok1, error1] = config.get_required("gateway.sender_comp_id", sender);
    auto [ok2, error2] = config.get_required("gateway.listen_port", port);

    EXPECT_TRUE(ok1);
    EXPECT_EQ(sender, "GATEWAY");
    EXPECT_TRUE(ok2);
    EXPECT_EQ(port, 9878);
}

TEST_F(TomlConfigurationTest, LoadStringNestedKey) {
    auto [ok, error] = config.load_string(R"(
        [gateway]
        sender_comp_id = "GATEWAY"
        listen_port = 9878
    )");
    EXPECT_TRUE(ok);

    std::string sender;
    int32_t port = 0;
    auto [ok1, error1] = config.get_required("gateway.sender_comp_id", sender);
    auto [ok2, error2] = config.get_required("gateway.listen_port", port);

    EXPECT_TRUE(ok1);
    EXPECT_EQ(sender, "GATEWAY");
    EXPECT_TRUE(ok2);
    EXPECT_EQ(port, 9878);
}

// Duration: set and get same type

TEST_F(TomlConfigurationTest, SetAndGetSeconds) {
    config.set("timeout", std::chrono::seconds{30});
    std::chrono::seconds value{0};
    auto [ok, error] = config.get_required("timeout", value);
    EXPECT_TRUE(ok);
    EXPECT_EQ(value, std::chrono::seconds{30});
}

TEST_F(TomlConfigurationTest, SetAndGetMilliseconds) {
    config.set("interval", std::chrono::milliseconds{500});
    std::chrono::milliseconds value{0};
    auto [ok, error] = config.get_required("interval", value);
    EXPECT_TRUE(ok);
    EXPECT_EQ(value, std::chrono::milliseconds{500});
}

TEST_F(TomlConfigurationTest, SetAndGetMicroseconds) {
    config.set("latency", std::chrono::microseconds{100});
    std::chrono::microseconds value{0};
    auto [ok, error] = config.get_required("latency", value);
    EXPECT_TRUE(ok);
    EXPECT_EQ(value, std::chrono::microseconds{100});
}

TEST_F(TomlConfigurationTest, SetAndGetNanoseconds) {
    config.set("precision", std::chrono::nanoseconds{500});
    std::chrono::nanoseconds value{0};
    auto [ok, error] = config.get_required("precision", value);
    EXPECT_TRUE(ok);
    EXPECT_EQ(value, std::chrono::nanoseconds{500});
}

TEST_F(TomlConfigurationTest, SetAndGetMinutes) {
    config.set("window", std::chrono::minutes{5});
    std::chrono::minutes value{0};
    auto [ok, error] = config.get_required("window", value);
    EXPECT_TRUE(ok);
    EXPECT_EQ(value, std::chrono::minutes{5});
}

TEST_F(TomlConfigurationTest, SetAndGetHours) {
    config.set("session", std::chrono::hours{8});
    std::chrono::hours value{0};
    auto [ok, error] = config.get_required("session", value);
    EXPECT_TRUE(ok);
    EXPECT_EQ(value, std::chrono::hours{8});
}

// Duration: lossless conversion (coarse to fine)

TEST_F(TomlConfigurationTest, SecondsConvertedToMilliseconds) {
    config.set("timeout", std::chrono::seconds{30});
    std::chrono::milliseconds value{0};
    auto [ok, error] = config.get_required("timeout", value);
    EXPECT_TRUE(ok);
    EXPECT_EQ(value, std::chrono::milliseconds{30'000});
}

TEST_F(TomlConfigurationTest, SecondsConvertedToMicroseconds) {
    config.set("timeout", std::chrono::seconds{1});
    std::chrono::microseconds value{0};
    auto [ok, error] = config.get_required("timeout", value);
    EXPECT_TRUE(ok);
    EXPECT_EQ(value, std::chrono::microseconds{1'000'000});
}

TEST_F(TomlConfigurationTest, MillisecondsConvertedToMicroseconds) {
    config.set("interval", std::chrono::milliseconds{5});
    std::chrono::microseconds value{0};
    auto [ok, error] = config.get_required("interval", value);
    EXPECT_TRUE(ok);
    EXPECT_EQ(value, std::chrono::microseconds{5000});
}

// Duration: lossless conversion (fine to coarse, exact)

TEST_F(TomlConfigurationTest, ExactMillisecondsConvertedToSeconds) {
    config.set("timeout", std::chrono::milliseconds{1000});
    std::chrono::seconds value{0};
    auto [ok, error] = config.get_required("timeout", value);
    EXPECT_TRUE(ok);
    EXPECT_EQ(value, std::chrono::seconds{1});
}

TEST_F(TomlConfigurationTest, ExactMicrosecondsConvertedToMilliseconds) {
    config.set("latency", std::chrono::microseconds{2000});
    std::chrono::milliseconds value{0};
    auto [ok, error] = config.get_required("latency", value);
    EXPECT_TRUE(ok);
    EXPECT_EQ(value, std::chrono::milliseconds{2});
}

// Duration: lossy conversion (fine to coarse, not exact)

TEST_F(TomlConfigurationTest, LossyMillisecondsToSecondsReturnsFalse) {
    config.set("timeout", std::chrono::milliseconds{500});
    std::chrono::seconds value{0};
    auto [ok, error] = config.get_required("timeout", value);
    EXPECT_FALSE(ok);
    EXPECT_NE(error.find("precision"), std::string::npos);
}

TEST_F(TomlConfigurationTest, LossyMicrosecondsToMillisecondsReturnsFalse) {
    config.set("latency", std::chrono::microseconds{100});
    std::chrono::milliseconds value{0};
    auto [ok, error] = config.get_required("latency", value);
    EXPECT_FALSE(ok);
}

// Duration: load_string with suffix

TEST_F(TomlConfigurationTest, LoadStringDurationSeconds) {
    auto [ok, error] = config.load_string(R"(logon_timeout = "30s")");
    EXPECT_TRUE(ok);
    std::chrono::seconds value{0};
    auto [ok2, error2] = config.get_required("logon_timeout", value);
    EXPECT_TRUE(ok2);
    EXPECT_EQ(value, std::chrono::seconds{30});
}

TEST_F(TomlConfigurationTest, LoadStringDurationMilliseconds) {
    auto [ok, error] = config.load_string(R"(interval = "500ms")");
    EXPECT_TRUE(ok);
    std::chrono::milliseconds value{0};
    auto [ok2, error2] = config.get_required("interval", value);
    EXPECT_TRUE(ok2);
    EXPECT_EQ(value, std::chrono::milliseconds{500});
}

TEST_F(TomlConfigurationTest, LoadStringDurationMinutes) {
    auto [ok, error] = config.load_string(R"(window = "5m")");
    EXPECT_TRUE(ok);
    std::chrono::minutes value{0};
    auto [ok2, error2] = config.get_required("window", value);
    EXPECT_TRUE(ok2);
    EXPECT_EQ(value, std::chrono::minutes{5});
}

TEST_F(TomlConfigurationTest, LoadStringDurationHours) {
    auto [ok, error] = config.load_string(R"(session = "8h")");
    EXPECT_TRUE(ok);
    std::chrono::hours value{0};
    auto [ok2, error2] = config.get_required("session", value);
    EXPECT_TRUE(ok2);
    EXPECT_EQ(value, std::chrono::hours{8});
}

TEST_F(TomlConfigurationTest, LoadStringDurationUnknownSuffixReturnsFalse) {
    auto [ok, error] = config.load_string(R"(timeout = "30x")");
    EXPECT_TRUE(ok); // parses as valid TOML string
    std::chrono::seconds value{0};
    auto [ok2, error2] = config.get_required("timeout", value);
    EXPECT_FALSE(ok2);
    EXPECT_NE(error2.find("unknown"), std::string::npos);
}

TEST_F(TomlConfigurationTest, LoadStringDurationMalformedReturnsFalse) {
    auto [ok, error] = config.load_string(R"(timeout = "abcs")");
    EXPECT_TRUE(ok); // parses as valid TOML string
    std::chrono::seconds value{0};
    auto [ok2, error2] = config.get_required("timeout", value);
    EXPECT_FALSE(ok2);
}

// get_required_except: throws ConfigurationException

TEST_F(TomlConfigurationTest, GetRequiredExceptThrowsOnMissingKey) {
    std::string value;
    EXPECT_THROW(config.get_required_except("missing_key", value), ConfigurationException);
}

TEST_F(TomlConfigurationTest, GetRequiredExceptThrowsOnWrongType) {
    config.set("count", int32_t{42});
    std::string value;
    EXPECT_THROW(config.get_required_except("count", value), ConfigurationException);
}

TEST_F(TomlConfigurationTest, GetRequiredExceptThrowsOnLossyDurationConversion) {
    config.set("timeout", std::chrono::milliseconds{500});
    std::chrono::seconds value{0};
    EXPECT_THROW(config.get_required_except("timeout", value), ConfigurationException);
}

TEST_F(TomlConfigurationTest, GetRequiredExceptSucceedsWhenKeyPresent) {
    config.set("name", std::string{"GATEWAY"});
    std::string value;
    EXPECT_NO_THROW(config.get_required_except("name", value));
    EXPECT_EQ(value, "GATEWAY");
}

TEST_F(TomlConfigurationTest, GetRequiredExceptMultipleFetchesInTryBlock) {
    config.set("gateway.sender_comp_id", std::string{"GATEWAY"});
    config.set("gateway.listen_port", int32_t{9878});
    config.set("gateway.logon_timeout", std::chrono::seconds{30});

    std::string sender;
    int32_t port{0};
    std::chrono::seconds timeout{0};

    EXPECT_NO_THROW({
        try {
            config.get_required_except("gateway.sender_comp_id", sender);
            config.get_required_except("gateway.listen_port", port);
            config.get_required_except("gateway.logon_timeout", timeout);
        } catch (const ConfigurationException& ex) {
            FAIL() << "Unexpected ConfigurationException: " << ex.what();
        }
    });

    EXPECT_EQ(sender, "GATEWAY");
    EXPECT_EQ(port, 9878);
    EXPECT_EQ(timeout, std::chrono::seconds{30});
}

TEST_F(TomlConfigurationTest, GetRequiredExceptFirstFailureAbortsTryBlock) {
    config.set("gateway.sender_comp_id", std::string{"GATEWAY"});
    // listen_port intentionally missing

    std::string sender;
    int32_t port{0};

    bool exception_thrown = false;
    try {
        config.get_required_except("gateway.sender_comp_id", sender);
        config.get_required_except("gateway.listen_port", port);
    } catch (const ConfigurationException&) {
        exception_thrown = true;
    }

    EXPECT_TRUE(exception_thrown);
    EXPECT_EQ(sender, "GATEWAY"); // first fetch succeeded
    EXPECT_EQ(port, 0);           // second fetch never completed
}

// get_required_except: one happy-path test per uncovered overload.
// The read_error path (throws ConfigurationException) is already covered
// by GetRequiredExceptThrowsOnMissingKey above -- these tests exist
// solely to ensure each overload's function body is entered.

TEST_F(TomlConfigurationTest, GetRequiredExceptBool) {
    config.set("flag", true);
    bool value = false;
    EXPECT_NO_THROW(config.get_required_except("flag", value));
    EXPECT_TRUE(value);
}

TEST_F(TomlConfigurationTest, GetRequiredExceptDouble) {
    config.set("ratio", 2.71828);
    double value = 0.0;
    EXPECT_NO_THROW(config.get_required_except("ratio", value));
    EXPECT_DOUBLE_EQ(value, 2.71828);
}

TEST_F(TomlConfigurationTest, GetRequiredExceptInt64) {
    config.set("big", int64_t{9'000'000'000LL});
    int64_t value = 0;
    EXPECT_NO_THROW(config.get_required_except("big", value));
    EXPECT_EQ(value, 9'000'000'000LL);
}

TEST_F(TomlConfigurationTest, GetRequiredExceptNanoseconds) {
    config.set("precision", std::chrono::nanoseconds{500});
    std::chrono::nanoseconds value{0};
    EXPECT_NO_THROW(config.get_required_except("precision", value));
    EXPECT_EQ(value, std::chrono::nanoseconds{500});
}

TEST_F(TomlConfigurationTest, GetRequiredExceptMicroseconds) {
    config.set("latency", std::chrono::microseconds{100});
    std::chrono::microseconds value{0};
    EXPECT_NO_THROW(config.get_required_except("latency", value));
    EXPECT_EQ(value, std::chrono::microseconds{100});
}

TEST_F(TomlConfigurationTest, GetRequiredExceptMilliseconds) {
    config.set("interval", std::chrono::milliseconds{250});
    std::chrono::milliseconds value{0};
    EXPECT_NO_THROW(config.get_required_except("interval", value));
    EXPECT_EQ(value, std::chrono::milliseconds{250});
}

TEST_F(TomlConfigurationTest, GetRequiredExceptMinutes) {
    config.set("window", std::chrono::minutes{15});
    std::chrono::minutes value{0};
    EXPECT_NO_THROW(config.get_required_except("window", value));
    EXPECT_EQ(value, std::chrono::minutes{15});
}

TEST_F(TomlConfigurationTest, GetRequiredExceptHours) {
    config.set("session", std::chrono::hours{4});
    std::chrono::hours value{0};
    EXPECT_NO_THROW(config.get_required_except("session", value));
    EXPECT_EQ(value, std::chrono::hours{4});
}

// array_size and array-of-tables iteration

TEST_F(TomlConfigurationTest, ArraySizeMissingKeyReturnsZero) {
    EXPECT_EQ(config.array_size("credential"), size_t{0});
}

TEST_F(TomlConfigurationTest, ArraySizeNonArrayKeyReturnsZero) {
    config.set("credential", std::string{"not_an_array"});
    EXPECT_EQ(config.array_size("credential"), size_t{0});
}

TEST_F(TomlConfigurationTest, ArraySizeOneEntry) {
    auto [ok, error] = config.load_string(R"(
        [[credential]]
        comp_id = "GATEWAY_ALPHA"
        iterations = 4096
    )");
    EXPECT_TRUE(ok) << error;
    EXPECT_EQ(config.array_size("credential"), size_t{1});
}

TEST_F(TomlConfigurationTest, ArraySizeTwoEntries) {
    auto [ok, error] = config.load_string(R"(
        [[credential]]
        comp_id = "GATEWAY_ALPHA"
        iterations = 4096

        [[credential]]
        comp_id = "GATEWAY_BETA"
        iterations = 8192
    )");
    EXPECT_TRUE(ok) << error;
    EXPECT_EQ(config.array_size("credential"), size_t{2});
}

TEST_F(TomlConfigurationTest, RequiredArraySizeRefusesAMissingKey) {
    EXPECT_THROW(static_cast<void>(config.required_array_size("session")), ConfigurationException);
}

TEST_F(TomlConfigurationTest, RequiredArraySizeRefusesAKeyThatIsNotAnArray) {
    config.set("session", std::string{"not_an_array"});
    EXPECT_THROW(static_cast<void>(config.required_array_size("session")), ConfigurationException);
}

TEST_F(TomlConfigurationTest, RequiredArraySizeAcceptsAnEmptyArray) {
    auto [ok, error] = config.load_string("session = []\n");
    ASSERT_TRUE(ok) << error;
    EXPECT_EQ(config.required_array_size("session"), size_t{0});
}

TEST_F(TomlConfigurationTest, RequiredArraySizeCountsTheTablesOfAnArray) {
    auto [ok, error] = config.load_string(R"(
        [[session]]
        comp_id = "DROPCOPY_A"

        [[session]]
        comp_id = "DROPCOPY_B"
    )");
    ASSERT_TRUE(ok) << error;
    EXPECT_EQ(config.required_array_size("session"), size_t{2});
}

TEST_F(TomlConfigurationTest, ArrayOfTablesFieldAccess) {
    auto [ok, error] = config.load_string(R"(
        [[credential]]
        comp_id = "GATEWAY_ALPHA"
        iterations = 4096

        [[credential]]
        comp_id = "GATEWAY_BETA"
        iterations = 8192
    )");
    EXPECT_TRUE(ok) << error;

    std::string comp_id_0;
    int32_t iterations_0 = 0;
    auto [ok0a, error0a] = config.get_required("credential[0].comp_id", comp_id_0);
    auto [ok0b, error0b] = config.get_required("credential[0].iterations", iterations_0);
    EXPECT_TRUE(ok0a) << error0a;
    EXPECT_TRUE(ok0b) << error0b;
    EXPECT_EQ(comp_id_0, "GATEWAY_ALPHA");
    EXPECT_EQ(iterations_0, 4096);

    std::string comp_id_1;
    int32_t iterations_1 = 0;
    auto [ok1a, error1a] = config.get_required("credential[1].comp_id", comp_id_1);
    auto [ok1b, error1b] = config.get_required("credential[1].iterations", iterations_1);
    EXPECT_TRUE(ok1a) << error1a;
    EXPECT_TRUE(ok1b) << error1b;
    EXPECT_EQ(comp_id_1, "GATEWAY_BETA");
    EXPECT_EQ(iterations_1, 8192);
}

TEST_F(TomlConfigurationTest, ArrayOfTablesIndexOutOfBoundsReturnsFalse) {
    auto [ok, error] = config.load_string(R"(
        [[credential]]
        comp_id = "GATEWAY_ALPHA"
    )");
    EXPECT_TRUE(ok) << error;

    std::string value;
    auto [ok2, error2] = config.get_required("credential[1].comp_id", value);
    EXPECT_FALSE(ok2);
    EXPECT_FALSE(error2.empty());
}

TEST_F(TomlConfigurationTest, ArrayOfTablesGetRequiredExceptIteration) {
    auto [ok, error] = config.load_string(R"(
        [[credential]]
        comp_id    = "GATEWAY_ALPHA"
        iterations = 4096
        locked     = false

        [[credential]]
        comp_id    = "GATEWAY_BETA"
        iterations = 4096
        locked     = true
    )");
    EXPECT_TRUE(ok) << error;

    const size_t count = config.array_size("credential");
    ASSERT_EQ(count, size_t{2});

    struct Entry {
        std::string comp_id;
        int32_t iterations{};
        bool locked{};
    };
    std::vector<Entry> entries;

    for (size_t i = 0; i < count; ++i) {
        Entry entry;
        EXPECT_NO_THROW({
            config.get_required_except(fmt::format("credential[{}].comp_id", i), entry.comp_id);
            config.get_required_except(fmt::format("credential[{}].iterations", i), entry.iterations);
            config.get_required_except(fmt::format("credential[{}].locked", i), entry.locked);
        });
        entries.push_back(entry);
    }

    ASSERT_EQ(entries.size(), size_t{2});
    EXPECT_EQ(entries[0].comp_id, "GATEWAY_ALPHA");
    EXPECT_EQ(entries[0].iterations, 4096);
    EXPECT_FALSE(entries[0].locked);
    EXPECT_EQ(entries[1].comp_id, "GATEWAY_BETA");
    EXPECT_EQ(entries[1].iterations, 4096);
    EXPECT_TRUE(entries[1].locked);
}

TEST_F(TomlConfigurationTest, ArrayOfTablesBoolAndStringFields) {
    auto [ok, error] = config.load_string(R"(
        [[credential]]
        comp_id               = "ALPHA"
        locked                = false
        force_password_change = true
    )");
    EXPECT_TRUE(ok) << error;

    std::string comp_id;
    bool locked = true;
    bool force_pw = false;
    auto [ok1, error1] = config.get_required("credential[0].comp_id", comp_id);
    auto [ok2, error2] = config.get_required("credential[0].locked", locked);
    auto [ok3, error3] = config.get_required("credential[0].force_password_change", force_pw);
    EXPECT_TRUE(ok1) << error1;
    EXPECT_TRUE(ok2) << error2;
    EXPECT_TRUE(ok3) << error3;
    EXPECT_EQ(comp_id, "ALPHA");
    EXPECT_FALSE(locked);
    EXPECT_TRUE(force_pw);
}

TEST_F(TomlConfigurationTest, ArrayOfStringsReadsInOrder) {
    auto [ok, error] = config.load_string(R"(
        [test_events]
        report_orders_of = ["INJECT-TEST", "CLIENT"]
    )");
    EXPECT_TRUE(ok) << error;

    std::vector<std::string> comp_ids;
    auto [got, read_error] = config.get_required("test_events.report_orders_of", comp_ids);
    EXPECT_TRUE(got) << read_error;
    ASSERT_EQ(comp_ids.size(), 2U);
    EXPECT_EQ(comp_ids[0], "INJECT-TEST");
    EXPECT_EQ(comp_ids[1], "CLIENT");
}

TEST_F(TomlConfigurationTest, HasKeySaysWhetherAKeyIsPresentWhateverItsType) {
    auto [ok, error] = config.load_string(R"(
        [test_events]
        port = 45123
        report_orders_of = ["INJECT-TEST"]
    )");
    EXPECT_TRUE(ok) << error;
    EXPECT_TRUE(config.has_key("test_events.port"));
    EXPECT_TRUE(config.has_key("test_events.report_orders_of"));
    EXPECT_TRUE(config.has_key("test_events"));
    EXPECT_FALSE(config.has_key("test_events.host"));
    EXPECT_FALSE(config.has_key("reactor.port"));
}

TEST_F(TomlConfigurationTest, KeysThatNothingHasReadAreListedWithTheirFullNames) {
    auto [ok, error] = config.load_string(R"(
        top = 1
        [ha]
        heartbeat_timout = "5s"
        peers = ["a", "b"]
        nothing_in_it = []
        [ha.inner]
        port = 7
        [[credential]]
        comp_id = "ALPHA"
        iterations = 1
        [[credential]]
        comp_id = "BETA"
        iterations = 2
    )");
    ASSERT_TRUE(ok) << error;
    EXPECT_EQ(config.unread_keys("ha"), (std::vector<std::string>{"ha.heartbeat_timout", "ha.inner.port", "ha.nothing_in_it", "ha.peers"}));

    std::string comp_id;
    config.get_required_except("credential[0].comp_id", comp_id);
    config.get_required_except("credential[1].comp_id", comp_id);
    int32_t iterations = 0;
    config.get_required_except("credential[1].iterations", iterations);
    std::vector<std::string> peers;
    config.get_required_except("ha.peers", peers);
    // A value of the wrong type has still been looked up; the reader reports that itself.
    std::string port;
    EXPECT_FALSE(std::get<0>(config.get_required("ha.inner.port", port)));
    std::chrono::seconds timeout{0};
    EXPECT_FALSE(std::get<0>(config.get_required("ha.heartbeat_timeout", timeout)));
    EXPECT_EQ(config.unread_keys(""), (std::vector<std::string>{"credential[0].iterations", "ha.heartbeat_timout", "ha.nothing_in_it", "top"}));
    EXPECT_TRUE(config.unread_keys("absent").empty());
}

TEST_F(TomlConfigurationTest, LookingUpASectionDoesNotReadTheKeysInIt) {
    auto [ok, error] = config.load_string("[ha]\nport = 1\n[[entry]]\nname = \"a\"\n");
    ASSERT_TRUE(ok) << error;
    EXPECT_TRUE(config.has_key("ha"));
    EXPECT_EQ(config.array_size("entry"), 1U);
    EXPECT_EQ(config.unread_keys(""), (std::vector<std::string>{"entry[0].name", "ha.port"}));
}

TEST_F(TomlConfigurationTest, ASectionPresentOnPurposeIsNotListedAndItsReasonIsKept) {
    const std::string text = "[ha]\nport = 1\n[ha.inner]\nport = 2\n[hats]\nport = 3\n";
    auto [ok, error] = config.load_string(text);
    ASSERT_TRUE(ok) << error;
    config.declare_present_on_purpose("ha", "ha_enabled is false");
    config.declare_present_on_purpose("absent", "never reported");
    EXPECT_EQ(config.unread_keys(""), (std::vector<std::string>{"hats.port"}));
    EXPECT_EQ(config.present_on_purpose(), (std::vector<std::string>{"ha: ha_enabled is false"}));
    // Loading again starts afresh.
    ASSERT_TRUE(std::get<0>(config.load_string(text)));
    EXPECT_TRUE(config.present_on_purpose().empty());
    EXPECT_EQ(config.unread_keys("").size(), 3U);
}

TEST_F(TomlConfigurationTest, RefusesAKeyNothingReadAndReturnsTheDeclarations) {
    auto [ok, error] = config.load_string("[ha]\nenabled = false\npeer = 1\narbiter = 2\n[wal]\nsegment_sise = 3\n");
    ASSERT_TRUE(ok) << error;
    bool enabled{true};
    config.get_required_except("ha.enabled", enabled);
    config.declare_each_present_on_purpose({"ha.peer", "ha.arbiter", "ha.absent"}, "ha.enabled is false");
    std::string refusal;
    try {
        static_cast<void>(config.refuse_unread_keys("ALoader"));
    } catch (const ConfigurationException& exception) {
        refusal = exception.what();
    }
    EXPECT_EQ(refusal, "ALoader: settings that nothing reads, which may be misspelt: wal.segment_sise");
    int32_t segment_size{0};
    config.get_required_except("wal.segment_sise", segment_size);
    EXPECT_EQ(config.refuse_unread_keys("ALoader"), (std::vector<std::string>{"ha.arbiter: ha.enabled is false", "ha.peer: ha.enabled is false"}));
}

TEST_F(TomlConfigurationTest, ArrayOfStringsRejectsANumber) {
    auto [ok, error] = config.load_string(R"(
        [test_events]
        report_orders_of = ["INJECT-TEST", 7]
    )");
    EXPECT_TRUE(ok) << error;

    std::vector<std::string> comp_ids;
    auto [got, read_error] = config.get_required("test_events.report_orders_of", comp_ids);
    EXPECT_FALSE(got);
    EXPECT_NE(read_error.find("element 1 is not a string"), std::string::npos) << read_error;
    EXPECT_THROW(config.get_required_except("test_events.report_orders_of", comp_ids), ConfigurationException);
}

// Arrays of numbers. Unlike the arrays of tables above, these are read in one call into a
// vector<double> -- histogram bucket bounds being the reason the accessor exists.

TEST_F(TomlConfigurationTest, ArrayOfIntegersReadsAsDoubles) {
    // The spelling a person actually writes bucket bounds in. TOML types these as
    // integers, and rejecting them would mean every entry needed a trailing .0.
    auto [ok, error] = config.load_string(R"(
        [metrics]
        order_round_trip_buckets = [10000, 25000, 50000]
    )");
    EXPECT_TRUE(ok) << error;

    std::vector<double> buckets;
    auto [got, read_error] = config.get_required("metrics.order_round_trip_buckets", buckets);
    EXPECT_TRUE(got) << read_error;
    ASSERT_EQ(buckets.size(), 3U);
    EXPECT_DOUBLE_EQ(buckets[0], 10000.0);
    EXPECT_DOUBLE_EQ(buckets[1], 25000.0);
    EXPECT_DOUBLE_EQ(buckets[2], 50000.0);
}

TEST_F(TomlConfigurationTest, ArrayOfNumbersAcceptsMixedIntegerAndFloat) {
    auto [ok, error] = config.load_string(R"(
        [metrics]
        bounds = [1, 2.5, 3, 4.75]
    )");
    EXPECT_TRUE(ok) << error;

    std::vector<double> bounds;
    auto [got, read_error] = config.get_required("metrics.bounds", bounds);
    EXPECT_TRUE(got) << read_error;
    ASSERT_EQ(bounds.size(), 4U);
    EXPECT_DOUBLE_EQ(bounds[1], 2.5);
    EXPECT_DOUBLE_EQ(bounds[3], 4.75);
}

TEST_F(TomlConfigurationTest, ArrayOfNumbersRejectsNonNumericElement) {
    auto [ok, error] = config.load_string(R"(
        [metrics]
        bounds = [1, "two", 3]
    )");
    EXPECT_TRUE(ok) << error;

    std::vector<double> bounds;
    auto [got, read_error] = config.get_required("metrics.bounds", bounds);
    EXPECT_FALSE(got);
    // The message names the offending position, not just the key -- there are a dozen
    // entries and "not a number" alone would leave the operator hunting.
    EXPECT_NE(read_error.find("element 1"), std::string::npos) << read_error;
}

TEST_F(TomlConfigurationTest, ArrayOfNumbersRejectsAScalar) {
    auto [ok, error] = config.load_string(R"(
        [metrics]
        bounds = 10000
    )");
    EXPECT_TRUE(ok) << error;

    std::vector<double> bounds;
    auto [got, read_error] = config.get_required("metrics.bounds", bounds);
    EXPECT_FALSE(got);
    EXPECT_NE(read_error.find("array of numbers"), std::string::npos) << read_error;
}

TEST_F(TomlConfigurationTest, ArrayOfNumbersReportsAMissingKey) {
    auto [ok, error] = config.load_string(R"(
        [metrics]
        enabled = true
    )");
    EXPECT_TRUE(ok) << error;

    std::vector<double> bounds;
    auto [got, read_error] = config.get_required("metrics.bounds", bounds);
    EXPECT_FALSE(got);
    EXPECT_FALSE(read_error.empty());
}

TEST_F(TomlConfigurationTest, ArrayOfNumbersLeavesTheTargetUntouchedOnFailure) {
    // The accessor builds into a scratch vector and only moves it out once every element
    // has converted, so a failure part-way through cannot leave half-filled bounds
    // behind -- which would otherwise register a histogram with buckets nobody chose.
    auto [ok, error] = config.load_string(R"(
        [metrics]
        bounds = [1, 2, "three"]
    )");
    EXPECT_TRUE(ok) << error;

    std::vector<double> bounds{99.0};
    auto [got, read_error] = config.get_required("metrics.bounds", bounds);
    EXPECT_FALSE(got);
    ASSERT_EQ(bounds.size(), 1U);
    EXPECT_DOUBLE_EQ(bounds[0], 99.0);
}

TEST_F(TomlConfigurationTest, ArrayOfNumbersReadsAnEmptyArray) {
    // Empty is a legal TOML array and the accessor reports success; whether an empty
    // bounds are acceptable belongs to the caller, which knows what it is for.
    auto [ok, error] = config.load_string(R"(
        [metrics]
        bounds = []
    )");
    EXPECT_TRUE(ok) << error;

    std::vector<double> bounds{99.0};
    auto [got, read_error] = config.get_required("metrics.bounds", bounds);
    EXPECT_TRUE(got) << read_error;
    EXPECT_TRUE(bounds.empty());
}

} // namespaces

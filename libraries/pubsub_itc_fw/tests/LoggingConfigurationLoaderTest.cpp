// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <string>
#include <utility>
#include <vector>

#include <gtest/gtest.h>

#include <pubsub_itc_fw/ConfigurationException.hpp>
#include <pubsub_itc_fw/LoggingConfigurationLoader.hpp>
#include <pubsub_itc_fw/RollingLogfileConfiguration.hpp>
#include <pubsub_itc_fw/TomlConfiguration.hpp>

using namespace pubsub_itc_fw;

namespace {

void load_toml(TomlConfiguration& config, const char* content) {
    const auto [ok, error] = config.load_string(content);
    ASSERT_TRUE(ok) << error;
}

} // namespaces

TEST(LoggingConfigurationLoaderTest, SizeModeReadsSizeParameters) {
    TomlConfiguration config;
    load_toml(config, R"(
        [logging]
        mode = "size"
        max_file_size = 1048576
        max_backup_files = 5
    )");

    const RollingLogfileConfiguration result = LoggingConfigurationLoader::load(config);

    EXPECT_EQ(result.mode, RollingLogfileConfiguration::Mode::Size);
    EXPECT_EQ(result.max_file_size, 1'048'576);
    EXPECT_EQ(result.max_backup_files, 5);
}

TEST(LoggingConfigurationLoaderTest, DailyModeReadsRotationTime) {
    TomlConfiguration config;
    load_toml(config, R"(
        [logging]
        mode = "daily"
        rotation_time = "03:30"
    )");

    const RollingLogfileConfiguration result = LoggingConfigurationLoader::load(config);

    EXPECT_EQ(result.mode, RollingLogfileConfiguration::Mode::Daily);
    EXPECT_EQ(result.rotation_time, "03:30");
}

TEST(LoggingConfigurationLoaderTest, NoneModeNeedsNoFurtherKeys) {
    TomlConfiguration config;
    load_toml(config, R"(
        [logging]
        mode = "none"
    )");

    const RollingLogfileConfiguration result = LoggingConfigurationLoader::load(config);

    EXPECT_EQ(result.mode, RollingLogfileConfiguration::Mode::None);
}

TEST(LoggingConfigurationLoaderTest, UnknownModeThrows) {
    TomlConfiguration config;
    load_toml(config, R"(
        [logging]
        mode = "hourly"
    )");

    EXPECT_THROW(LoggingConfigurationLoader::load(config), ConfigurationException);
}

TEST(LoggingConfigurationLoaderTest, MissingModeThrows) {
    TomlConfiguration config;
    load_toml(config, R"(
        [logging]
        max_file_size = 1048576
    )");

    EXPECT_THROW(LoggingConfigurationLoader::load(config), ConfigurationException);
}

TEST(LoggingConfigurationLoaderTest, SizeModeMissingRequiredKeyThrows) {
    TomlConfiguration config;
    load_toml(config, R"(
        [logging]
        mode = "size"
        max_backup_files = 5
    )");

    EXPECT_THROW(LoggingConfigurationLoader::load(config), ConfigurationException);
}

// The settings of the ways of starting a new log file that were not chosen are in the file on purpose.
TEST(LoggingConfigurationLoaderTest, TheSettingsOfTheModesNotChosenAreDeclared) {
    const std::vector<std::pair<std::string, std::vector<std::string>>> modes = {
        {"none",
         {"logging.max_backup_files: logging.mode is none", "logging.max_file_size: logging.mode is none", "logging.rotation_time: logging.mode is none"}},
        {"daily", {"logging.max_backup_files: logging.mode is daily", "logging.max_file_size: logging.mode is daily"}},
        {"size", {"logging.rotation_time: logging.mode is size"}},
    };
    for (const auto& [mode, not_used] : modes) {
        TomlConfiguration config;
        const auto [loaded, error] =
            config.load_string("[logging]\nmode = \"" + mode + "\"\nmax_file_size = 1048576\nmax_backup_files = 5\nrotation_time = \"02:00\"\n");
        ASSERT_TRUE(loaded) << error;
        static_cast<void>(LoggingConfigurationLoader::load(config));
        EXPECT_EQ(config.refuse_unread_keys("ALoader"), not_used) << mode;
    }
}

// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <string>
#include <vector>

#include <gtest/gtest.h>

#include "WitnessConfiguration.hpp"
#include "WitnessConfigurationLoader.hpp"
#include <pubsub_itc_fw/ConfigurationException.hpp>
#include <pubsub_itc_fw/TomlConfiguration.hpp>
#include <pubsub_itc_fw/tests_common/SettingsNotUsedChecks.hpp>

namespace {

// Everything the loader requires apart from the pair, taken from applications/witness/witness.toml
// with values in place of the deployment's placeholders, and with pinning off, so that no CPU
// layout file is needed.
constexpr const char* required_sections = R"(
[network]
listen_host = "127.0.0.1"
listen_port = 11100

[ha]
enabled = true

[lease]
period_milliseconds = 3000
drift_allowance_milliseconds = 250
renewal_interval_milliseconds = 1000

[logging]
applog_level = "info"
syslog_level = "critical"

[reactor]
cpu_pinning_enabled = false
cpu_pinning_reserve_cpu0 = true
connect_retry_warning_interval = "15m"

[event_queue_pool]
objects_per_slab = 64
initial_slabs    = 1

[command_queue_pool]
objects_per_slab = 64
initial_slabs    = 1
[technical_events]
primary_host = "127.0.0.1"
primary_port = 11046
secondary_host = ""
secondary_port = 0

[end_of_day]
last_state_file = "/run/venue/witness.last_state"

[metrics]
enabled     = true
application = "venue"
component   = "witness"
listen_host = "127.0.0.1"
listen_port = 0
)";

witness::WitnessConfiguration load_with_pair(const std::string& pair_table) {
    pubsub_itc_fw::TomlConfiguration toml;
    const auto [ok, error] = toml.load_string(std::string(required_sections) + pair_table);
    EXPECT_TRUE(ok) << error;
    return witness::WitnessConfigurationLoader::load(toml);
}

// The message of the ConfigurationException that loading @p pair_table throws, or empty if it does not throw.
std::string refusal_for(const std::string& pair_table) {
    try {
        static_cast<void>(load_with_pair(pair_table));
    } catch (const pubsub_itc_fw::ConfigurationException& ex) {
        return ex.what();
    }
    return {};
}

} // namespaces

TEST(WitnessConfigurationLoaderTest, ReadsThePairItVotesIn) {
    const witness::WitnessConfiguration config = load_with_pair(R"(
[voting_pair]
name    = "arbiter"
pair_id = 4
)");
    EXPECT_EQ(config.voting_pair.name, "arbiter");
    EXPECT_EQ(config.voting_pair.pair_id, 4);
}

TEST(WitnessConfigurationLoaderTest, RefusesAMissingPair) {
    EXPECT_NE(refusal_for("").find("voting_pair"), std::string::npos);
}

TEST(WitnessConfigurationLoaderTest, RefusesAPairNumberThatIsNotPositive) {
    const std::string refusal = refusal_for(R"(
[voting_pair]
name    = "arbiter"
pair_id = -1
)");
    EXPECT_NE(refusal.find("voting_pair.pair_id must be positive"), std::string::npos) << refusal;
}

TEST(WitnessConfigurationLoaderTest, RefusesAnEmptyName) {
    const std::string refusal = refusal_for(R"(
[voting_pair]
name    = ""
pair_id = 4
)");
    EXPECT_NE(refusal.find("voting_pair.name must not be empty"), std::string::npos) << refusal;
}

TEST(WitnessConfigurationLoaderTest, ReadsTheMetricsSettingsWithPinningOff) {
    const auto config = load_with_pair("[voting_pair]\nname = \"arbiter\"\npair_id = 4\n");
    EXPECT_FALSE(config.cpu_pinning_enabled);
    EXPECT_TRUE(config.metrics_configuration.enabled);
    EXPECT_EQ(config.metrics_configuration.application, "venue");
}

// Every setting is either read or declared as having no effect while its switch is off, whichever way each switch is.
TEST(WitnessConfigurationLoaderTest, ASettingWithNoEffectIsReportedAsNotUsed) {
    const pubsub_itc_fw::tests_common::SettingsNotUsedLoader load_text = [](const std::string& written) {
        pubsub_itc_fw::TomlConfiguration toml;
        const auto [ok, error] = toml.load_string(written);
        EXPECT_TRUE(ok) << error;
        return witness::WitnessConfigurationLoader::load(toml).settings_not_used;
    };
    const std::string text = pubsub_itc_fw::tests_common::with_pinning(std::string(required_sections) + "[voting_pair]\nname = \"arbiter\"\npair_id = 4\n");
    pubsub_itc_fw::tests_common::check_not_used_when(load_text, text, {"reactor", "cpu_pinning_enabled", "false"},
                                                     pubsub_itc_fw::tests_common::settings_only_for_pinning);
}

TEST(WitnessConfigurationLoaderTest, AMisspeltSettingIsRefused) {
    const pubsub_itc_fw::tests_common::SettingsNotUsedLoader load_text = [](const std::string& written) {
        pubsub_itc_fw::TomlConfiguration toml;
        const auto [ok, error] = toml.load_string(written);
        EXPECT_TRUE(ok) << error;
        return witness::WitnessConfigurationLoader::load(toml).settings_not_used;
    };
    pubsub_itc_fw::tests_common::check_misspelt_setting_is_refused(
        load_text, pubsub_itc_fw::tests_common::with_pinning(std::string(required_sections) + "[voting_pair]\nname = \"arbiter\"\npair_id = 4\n"));
}

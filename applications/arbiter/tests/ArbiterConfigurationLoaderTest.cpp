// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <string>
#include <vector>

#include <gtest/gtest.h>

#include "ArbiterConfiguration.hpp"
#include "ArbiterConfigurationLoader.hpp"
#include <pubsub_itc_fw/ConfigurationException.hpp>
#include <pubsub_itc_fw/TomlConfiguration.hpp>
#include <pubsub_itc_fw/tests_common/SettingsNotUsedChecks.hpp>

namespace {

// Everything the loader requires apart from the pairs, so that each test below varies only the
// [[voting_pair]] and [own_pair] tables and nothing else can be why it fails. Taken from
// applications/arbiter/arbiter_primary.toml with values in place of the deployment's placeholders,
// and with pinning off, so that no CPU layout file is needed.
constexpr const char* required_sections = R"(
[network]
listen_host = "127.0.0.1"
listen_port = 11200

[ha]
enabled     = true
instance_id = 1

[peer]
instance_id = 2
listen_host = "127.0.0.1"
listen_port = 11203
host        = "127.0.0.1"
port        = 11204

[witness]
host = "127.0.0.1"
port = 11100

[lease]
period_milliseconds = 3000
drift_allowance_milliseconds = 250
renewal_interval_milliseconds = 1000
promise_file = "var/arbiter_primary.promise"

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
last_state_file = "/run/venue/arbiter_primary.last_state"

[metrics]
enabled     = true
application = "venue"
component   = "arbiter_primary"
listen_host = "127.0.0.1"
listen_port = 0
)";

// The venue's pairs, as arbiter_primary.toml configures them.
constexpr const char* venue_pairs = R"(
[own_pair]
name    = "arbiter"
pair_id = 4

[[voting_pair]]
name    = "sequencer"
pair_id = 1

[[voting_pair]]
name    = "matching_engine"
pair_id = 2

[[voting_pair]]
name    = "matching_engine_publisher"
pair_id = 3

[[voting_pair]]
name    = "order_activity_recorder"
pair_id = 5
)";

arbiter::ArbiterConfiguration load_with_pairs(const std::string& pair_tables) {
    pubsub_itc_fw::TomlConfiguration toml;
    const auto [ok, error] = toml.load_string(std::string(required_sections) + pair_tables);
    EXPECT_TRUE(ok) << error;
    return arbiter::ArbiterConfigurationLoader::load(toml);
}

// The message of the ConfigurationException that loading @p pair_tables throws, or empty if it does not throw.
std::string refusal_for(const std::string& pair_tables) {
    try {
        static_cast<void>(load_with_pairs(pair_tables));
    } catch (const pubsub_itc_fw::ConfigurationException& ex) {
        return ex.what();
    }
    return {};
}

} // namespaces

TEST(ArbiterConfigurationLoaderTest, ReadsEveryPairInOrderAndTheArbitersOwnPair) {
    const arbiter::ArbiterConfiguration config = load_with_pairs(venue_pairs);

    ASSERT_EQ(config.voting_pairs.size(), 4U);
    EXPECT_EQ(config.voting_pairs[0].name, "sequencer");
    EXPECT_EQ(config.voting_pairs[0].pair_id, 1);
    EXPECT_EQ(config.voting_pairs[1].name, "matching_engine");
    EXPECT_EQ(config.voting_pairs[1].pair_id, 2);
    EXPECT_EQ(config.voting_pairs[2].name, "matching_engine_publisher");
    EXPECT_EQ(config.voting_pairs[2].pair_id, 3);
    EXPECT_EQ(config.voting_pairs[3].name, "order_activity_recorder");
    EXPECT_EQ(config.voting_pairs[3].pair_id, 5);
    EXPECT_EQ(config.own_pair.name, "arbiter");
    EXPECT_EQ(config.own_pair.pair_id, 4);
}

TEST(ArbiterConfigurationLoaderTest, RefusesNoPairsToVoteIn) {
    const std::string refusal = refusal_for(R"(
[own_pair]
name    = "arbiter"
pair_id = 4
)");
    EXPECT_NE(refusal.find("no [[voting_pair]]"), std::string::npos) << refusal;
}

TEST(ArbiterConfigurationLoaderTest, RefusesANumberGivenToTwoPairs) {
    const std::string refusal = refusal_for(R"(
[own_pair]
name    = "arbiter"
pair_id = 4

[[voting_pair]]
name    = "sequencer"
pair_id = 1

[[voting_pair]]
name    = "matching_engine"
pair_id = 1
)");
    EXPECT_NE(refusal.find("pair_id 1 is given to both"), std::string::npos) << refusal;
}

TEST(ArbiterConfigurationLoaderTest, RefusesANameGivenToTwoPairs) {
    const std::string refusal = refusal_for(R"(
[own_pair]
name    = "arbiter"
pair_id = 4

[[voting_pair]]
name    = "sequencer"
pair_id = 1

[[voting_pair]]
name    = "sequencer"
pair_id = 2
)");
    EXPECT_NE(refusal.find("the name 'sequencer' is given to two pairs"), std::string::npos) << refusal;
}

TEST(ArbiterConfigurationLoaderTest, RefusesTheArbitersOwnPairAmongThePairsItVotesIn) {
    const std::string refusal = refusal_for(R"(
[own_pair]
name    = "arbiter"
pair_id = 4

[[voting_pair]]
name    = "sequencer"
pair_id = 1

[[voting_pair]]
name    = "arbiter"
pair_id = 4
)");
    EXPECT_NE(refusal.find("is also listed in [[voting_pair]]"), std::string::npos) << refusal;
}

TEST(ArbiterConfigurationLoaderTest, RefusesAPairNumberThatIsNotPositive) {
    const std::string refusal = refusal_for(R"(
[own_pair]
name    = "arbiter"
pair_id = 4

[[voting_pair]]
name    = "sequencer"
pair_id = 0
)");
    EXPECT_NE(refusal.find("voting_pair[0].pair_id must be positive"), std::string::npos) << refusal;
}

TEST(ArbiterConfigurationLoaderTest, RefusesAMissingOwnPair) {
    const std::string refusal = refusal_for(R"(
[[voting_pair]]
name    = "sequencer"
pair_id = 1
)");
    EXPECT_NE(refusal.find("own_pair"), std::string::npos) << refusal;
}

TEST(ArbiterConfigurationLoaderTest, ReadsTheMetricsSettingsWithPinningOff) {
    const auto config = load_with_pairs(venue_pairs);
    EXPECT_FALSE(config.cpu_pinning_enabled);
    EXPECT_TRUE(config.metrics_configuration.enabled);
    EXPECT_EQ(config.metrics_configuration.application, "venue");
}

// Every setting is either read or declared as having no effect while its switch is off, whichever way each switch is.
TEST(ArbiterConfigurationLoaderTest, ASettingWithNoEffectIsReportedAsNotUsed) {
    const pubsub_itc_fw::tests_common::SettingsNotUsedLoader load_text = [](const std::string& written) {
        pubsub_itc_fw::TomlConfiguration toml;
        const auto [ok, error] = toml.load_string(written);
        EXPECT_TRUE(ok) << error;
        return arbiter::ArbiterConfigurationLoader::load(toml).settings_not_used;
    };
    const std::string text = pubsub_itc_fw::tests_common::with_pinning(std::string(required_sections) + venue_pairs);
    pubsub_itc_fw::tests_common::check_not_used_when(load_text, text, {"reactor", "cpu_pinning_enabled", "false"},
                                                     pubsub_itc_fw::tests_common::settings_only_for_pinning);
}

TEST(ArbiterConfigurationLoaderTest, AMisspeltSettingIsRefused) {
    const pubsub_itc_fw::tests_common::SettingsNotUsedLoader load_text = [](const std::string& written) {
        pubsub_itc_fw::TomlConfiguration toml;
        const auto [ok, error] = toml.load_string(written);
        EXPECT_TRUE(ok) << error;
        return arbiter::ArbiterConfigurationLoader::load(toml).settings_not_used;
    };
    pubsub_itc_fw::tests_common::check_misspelt_setting_is_refused(load_text,
                                                                   pubsub_itc_fw::tests_common::with_pinning(std::string(required_sections) + venue_pairs));
}

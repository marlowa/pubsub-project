// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <cstddef>
#include <fstream>
#include <string>
#include <vector>

#include <gtest/gtest.h>

#include <pubsub_itc_fw/ConfigurationException.hpp>
#include <pubsub_itc_fw/tests_common/ScratchDirectory.hpp>
#include <pubsub_itc_fw/tests_common/SettingsNotUsedChecks.hpp>

#include "MatchingEngineConfiguration.hpp"
#include "MatchingEngineConfigurationLoader.hpp"

namespace {

// A complete configuration with every switch on, so that each test can switch one off.
constexpr const char* everything_on = R"(
[network]
listen_host = "127.0.0.1"
listen_port = 11020

[sequencer_execution_report]
host = "127.0.0.1"
port = 11021

[sequencer_execution_report_secondary]
host = "127.0.0.1"
port = 11022

[ha]
enabled = true
role = "primary"

[peer]
listen_host = "127.0.0.1"
listen_port = 11025
host = "127.0.0.1"
port = 11026

[ha_instance]
instance_id = 1
epoch_state_file = "matching_engine_epoch.state"

[arbiter_primary]
host = "127.0.0.1"
port = 11200

[arbiter_secondary]
host = "127.0.0.1"
port = 11201

[ha_timing]
catch_up_retry_seconds = 15

[lease]
period_milliseconds = 3000
drift_allowance_milliseconds = 250
renewal_interval_milliseconds = 1000

[logging]
applog_level = "info"
syslog_level = "critical"

[metrics]
enabled = true
application = "pubsub"
component = "matching_engine_primary"
listen_host = "127.0.0.1"
listen_port = 9205
order_path_elapsed_buckets = [1000, 2000]

[reactor]
cpu_pinning_enabled = true
cpu_pinning_reserve_cpu0 = true
cpu_registry_shm_path = "pubsub_cpu_registry"
cpu_registry_lock_file = "pubsub_cpu_registry.lock"
cpu_layout_file = "cpu_layout.toml"
cpu_layout_component = "matching_engine_primary"
connect_retry_warning_interval = "15m"
spin_before_block = "50ms"
quiet_spins_between_polls = 64
connection_waiting_sends_maximum = 65536
connection_waiting_bytes_maximum = 100663296

[event_queue_pool]
objects_per_slab = 10240
initial_slabs = 1

[order_book]
initial_capacity = 262144
growth_report_threshold_bytes = 67108864
region_path = "matching_engine_open_orders.region"
region_capacity = 2000000
reports_kept_bytes = 167772160
reports_waiting_bytes_maximum = 16777216

[identifiers]
secret_file = "identifier_secret.key"

[end_of_day]
last_state_file = "matching_engine_primary.last_state"

[command_queue_pool]
objects_per_slab = 500000
initial_slabs = 1
)";

class MatchingEngineConfigurationLoaderTest : public ::testing::Test {
  protected:
    void SetUp() override {
        directory_ = pubsub_itc_fw::tests_common::make_scratch_directory("matching_engine_configuration");
    }
    void TearDown() override {
        pubsub_itc_fw::tests_common::remove_scratch_directory(directory_);
    }

    [[nodiscard]] std::vector<std::string> settings_not_used(const std::string& text) const {
        const std::string path = directory_ + "/matching_engine_primary.toml";
        std::ofstream(path) << text;
        return matching_engine::MatchingEngineConfigurationLoader::load(path).settings_not_used;
    }

    std::string directory_;
};

} // namespaces

// Every setting is either read or declared as having no effect while its switch is off, whichever way each switch is.
TEST_F(MatchingEngineConfigurationLoaderTest, ASettingWithNoEffectIsReportedAsNotUsed) {
    const pubsub_itc_fw::tests_common::SettingsNotUsedLoader load_text = [this](const std::string& written) { return settings_not_used(written); };
    const std::string text = everything_on;
    pubsub_itc_fw::tests_common::check_not_used_when(load_text, text, {"reactor", "cpu_pinning_enabled", "false"},
                                                     pubsub_itc_fw::tests_common::settings_only_for_pinning);
    pubsub_itc_fw::tests_common::check_not_used_when(load_text, text, {"ha", "enabled", "false"},
                                                     {"peer", "ha_instance", "arbiter_primary", "arbiter_secondary", "ha_timing", "lease"});
    pubsub_itc_fw::tests_common::check_not_used_when(load_text, text, {"metrics", "enabled", "false"}, {"metrics.order_path_elapsed_buckets"});
}

// Each limit on the bytes of reports has to leave room for the one before it, or reports could be lost.
TEST_F(MatchingEngineConfigurationLoaderTest, LimitsThatCouldLoseReportsAreRefused) {
    const std::string text = everything_on;
    const auto refusal_with = [&](const std::string& line, const std::string& replacement) {
        std::string changed = text;
        const size_t at = changed.find(line);
        EXPECT_NE(at, std::string::npos) << line;
        changed.replace(at, line.size(), replacement);
        try {
            static_cast<void>(settings_not_used(changed));
        } catch (const pubsub_itc_fw::ConfigurationException& refused) {
            return std::string{refused.what()};
        }
        return std::string{};
    };
    EXPECT_EQ(refusal_with("reports_kept_bytes = 167772160", "reports_kept_bytes = 167772160"), "");
    EXPECT_NE(refusal_with("reports_kept_bytes = 167772160", "reports_kept_bytes = 33554432").find("order_book.reports_kept_bytes is"), std::string::npos);
    EXPECT_NE(refusal_with("connection_waiting_bytes_maximum = 100663296", "connection_waiting_bytes_maximum = 33554432")
                  .find("reactor.connection_waiting_bytes_maximum is"),
              std::string::npos);
    EXPECT_NE(refusal_with("reports_waiting_bytes_maximum = 16777216", "reports_waiting_bytes_maximum = 1000")
                  .find("order_book.reports_waiting_bytes_maximum must be at least"),
              std::string::npos);
}

TEST_F(MatchingEngineConfigurationLoaderTest, AMisspeltSettingIsRefused) {
    const pubsub_itc_fw::tests_common::SettingsNotUsedLoader load_text = [this](const std::string& written) { return settings_not_used(written); };
    pubsub_itc_fw::tests_common::check_misspelt_setting_is_refused(load_text, everything_on);
}

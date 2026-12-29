// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <string>

#include <gtest/gtest.h>

#include "MatchingEnginePublisherConfiguration.hpp"
#include "MatchingEnginePublisherConfigurationLoader.hpp"
#include <pubsub_itc_fw/ConfigurationException.hpp>
#include <pubsub_itc_fw/TomlConfiguration.hpp>

namespace {

// Everything the loader requires, taken from matching_engine_publisher_primary.toml with values in place of the
// deployment's placeholders. High availability, the recorder's backlog and pinning are off, so that their settings are not
// needed.
constexpr const char* sections_after_the_wal = R"(
segments_kept_ready       = 4
snapshot_interval_seconds = 30

[network]
listen_host = "127.0.0.1"

[sequencer_wal]
host = "127.0.0.1"
port = 11021

[sequencer_wal_secondary]
host = "127.0.0.1"
port = 11022

[topics.orders]
listen_port = 11040

[topics.execution_reports]
listen_port = 11041

[topics.technical_events]
listen_port = 11046

[end_of_day]
last_state_file = "/run/venue/matching_engine_publisher_primary.last_state"
stay_up_after_the_end_seconds = 10

[recorder_backlog]
enabled = false

[ha]
ha_enabled  = false
instance_id = 1
role        = "primary"

[subscriber_lag]
default_max_lag_records = 100000

[logging]
applog_level = "info"
syslog_level = "critical"

[metrics]
enabled     = true
application = "venue"
component   = "matching_engine_publisher_primary"
listen_host = "127.0.0.1"
listen_port = 0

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
)";

matching_engine_publisher::MatchingEnginePublisherConfiguration load_with_segment_size(const std::string& segment_size) {
    pubsub_itc_fw::TomlConfiguration toml;
    const auto [ok, error] = toml.load_string("[wal]\ndirectory = \"wal\"\nsegment_size = " + segment_size + sections_after_the_wal);
    EXPECT_TRUE(ok) << error;
    return matching_engine_publisher::MatchingEnginePublisherConfigurationLoader::load(toml);
}

} // namespaces

TEST(MatchingEnginePublisherConfigurationLoaderTest, ReadsTheMetricsSettingsWithPinningOff) {
    const auto config = load_with_segment_size("4194304");
    EXPECT_FALSE(config.cpu_pinning_enabled);
    EXPECT_TRUE(config.metrics_configuration.enabled);
    EXPECT_EQ(config.metrics_configuration.application, "venue");
}

TEST(MatchingEnginePublisherConfigurationLoaderTest, RejectsASegmentTooSmallForTheLargestRecord) {
    // The largest message is 1 MiB, and a segment of exactly that has no room for what the WAL stores around a record.
    EXPECT_THROW(load_with_segment_size("1048576"), pubsub_itc_fw::ConfigurationException);
}

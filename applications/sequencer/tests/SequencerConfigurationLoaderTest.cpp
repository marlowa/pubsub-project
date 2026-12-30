// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <algorithm>
#include <set>
#include <string>
#include <vector>

#include <gtest/gtest.h>

#include <pubsub_itc_fw/ConfigurationException.hpp>
#include <pubsub_itc_fw/TomlConfiguration.hpp>
#include <pubsub_itc_fw/tests_common/SettingsNotUsedChecks.hpp>

#include "SequencerConfiguration.hpp"
#include "SequencerConfigurationLoader.hpp"

namespace {

// Everything the loader requires apart from the gateway tables, so each test varies only
// those and nothing else can be why it fails. Derived from the real
// applications/sequencer/sequencer_primary.toml with the dev environment values
// substituted, rather than hand-assembled: the required set is large, spread across the
// sequencer's own loader and the shared reactor one, and a hand-written list drifts.
constexpr const char* required_sections = R"(
[network]
listen_host    = "127.0.0.1"
listen_port    = 11001
execution_report_listen_host = "127.0.0.1"
execution_report_listen_port = 11021

[matching_engine]
host = "127.0.0.1"
port = 11020

[matching_engine_secondary]
host = "127.0.0.1"
port = 11023

[ha]
enabled                     = true
instance_id                 = 1
role                        = "primary"
arbiter_primary_host        = "127.0.0.1"
arbiter_primary_port        = 11200
arbiter_secondary_host      = "127.0.0.1"
arbiter_secondary_port      = 11201

[peer]
listen_host                      = "127.0.0.1"
listen_port                      = 11003
host                             = "127.0.0.1"
port                             = 11004

[lease]
period_milliseconds = 3000
drift_allowance_milliseconds = 250
renewal_interval_milliseconds = 1000

[commands]
most_new_orders_in_a_day = 1000
default_firm_new_orders_in_a_day = 100
open_orders_capacity = 50
firm_shares_file = "firm_shares.toml"
orders_held_at_most = 64

[wal_subscriber]
listen_host = "127.0.0.1"
listen_port = 11030

[operator]
listen_host          = "127.0.0.1"
listen_port          = 11050
tls_certificate_path = "operator_listener.crt"
tls_private_key_path = "operator_listener.key"
tls_ca_path          = "operator_ca.crt"

[wal]
directory                 = "var/sequencer_wal"
segment_size              = 4194304
segments_kept_ready       = 4
sync_interval_while_without_follower_milliseconds = 1000
check_interval_seconds = 30
bytes_for_each_command = 833
records_kept_for_publishers = 100
bytes_kept_for_publishers   = 40000

[catch_up]
send_every_report = true

[recovery]
automatic_recovery_limit_seconds = 12
orders_held_at_most_seconds = 4
engine_stall_limit_seconds = 3
gateway_outage_alarm_after_seconds = 7

[cancel_on_disconnect]
orders_per_command = 250

[end_of_day]
publishers = 2
longest_wait_for_copies_seconds = 45
last_state_file = "/run/venue/sequencer_primary.last_state"

[logging]
applog_level = "info"
syslog_level = "critical"

[reactor]
cpu_pinning_enabled    = true
cpu_pinning_reserve_cpu0   = true
cpu_registry_shm_path  = "/pubsub_cpu_registry_test"
cpu_registry_lock_file = "var/run/pubsub_cpu_registry_test.lock"
cpu_layout_file = "var/run/cpu_layout_test.toml"
cpu_layout_component = "sequencer_primary"
connect_retry_warning_interval = "15m"
spin_before_block = "0s"
quiet_spins_between_polls = 64

[event_queue_pool]
objects_per_slab = 81920
initial_slabs    = 1

[command_queue_pool]
objects_per_slab = 1500000
initial_slabs    = 1

[metrics]
enabled     = false
application = "venue"
component   = "sequencer"
listen_host = "127.0.0.1"
listen_port = 0
)";

sequencer::SequencerConfiguration load_with_gateways(const std::string& gateway_tables) {
    pubsub_itc_fw::TomlConfiguration toml;
    const auto [ok, error] = toml.load_string(std::string(required_sections) + gateway_tables);
    EXPECT_TRUE(ok) << error;
    return sequencer::SequencerConfigurationLoader::load(toml);
}

} // namespaces

TEST(SequencerConfigurationLoaderTest, ReadsEveryGatewayEntry) {
    const auto config = load_with_gateways(R"(
[[gateway]]
protocol = 1
instance = 1
enabled  = true
host     = "10.0.0.1"
port     = 7010

[[gateway]]
protocol = 2
instance = 1
enabled  = true
host     = "10.0.0.2"
port     = 7110
)");

    ASSERT_EQ(config.gateway_endpoints.size(), 2U);
    EXPECT_EQ(config.gateway_endpoints[0].protocol, 1);
    EXPECT_EQ(config.gateway_endpoints[0].instance, 1);
    EXPECT_EQ(config.gateway_endpoints[0].host, "10.0.0.1");
    EXPECT_EQ(config.gateway_endpoints[0].port, 7010);
    EXPECT_EQ(config.gateway_endpoints[1].protocol, 2);
    EXPECT_EQ(config.gateway_endpoints[1].port, 7110);
}

// The whole point of the collection: a protocol may now run as several processes.
TEST(SequencerConfigurationLoaderTest, ReadsTwoInstancesOfOneProtocol) {
    const auto config = load_with_gateways(R"(
[[gateway]]
protocol = 1
instance = 1
enabled  = true
host     = "10.0.0.1"
port     = 7010

[[gateway]]
protocol = 1
instance = 2
enabled  = true
host     = "10.0.0.2"
port     = 7011
)");

    ASSERT_EQ(config.gateway_endpoints.size(), 2U);
    EXPECT_EQ(config.gateway_endpoints[0].instance, 1);
    EXPECT_EQ(config.gateway_endpoints[1].instance, 2);
    EXPECT_NE(config.gateway_endpoints[0].service_name(), config.gateway_endpoints[1].service_name());
}

// The shape dev actually deploys: two instances of each of the two protocols. Worth
// pinning down as one case rather than trusting that two passing pairs compose, because
// the failure this guards against -- two entries colliding on one service name -- only
// appears once both axes vary at the same time.
TEST(SequencerConfigurationLoaderTest, ReadsTwoInstancesOfEachOfTwoProtocols) {
    const auto config = load_with_gateways(R"(
[[gateway]]
protocol = 1
instance = 1
enabled  = true
host     = "10.0.0.1"
port     = 7010

[[gateway]]
protocol = 1
instance = 2
enabled  = true
host     = "10.0.0.2"
port     = 7011

[[gateway]]
protocol = 2
instance = 1
enabled  = true
host     = "10.0.0.3"
port     = 7110

[[gateway]]
protocol = 2
instance = 2
enabled  = true
host     = "10.0.0.4"
port     = 7111
)");

    ASSERT_EQ(config.gateway_endpoints.size(), 4U);

    std::set<std::string> service_names;
    for (const auto& endpoint : config.gateway_endpoints) {
        service_names.insert(endpoint.service_name());
    }
    EXPECT_EQ(service_names.size(), 4U) << "every (protocol, instance) pair needs its own service name";

    EXPECT_EQ(config.gateway_endpoints[3].protocol, 2);
    EXPECT_EQ(config.gateway_endpoints[3].instance, 2);
    EXPECT_EQ(config.gateway_endpoints[3].port, 7111);
}

// Instance 1 of each protocol are different processes. If the service name collapsed the
// two axes, both would register under one name and one would silently win.
TEST(SequencerConfigurationLoaderTest, ServiceNamesSeparateTheTwoAxes) {
    const auto config = load_with_gateways(R"(
[[gateway]]
protocol = 1
instance = 1
enabled  = true
host     = "10.0.0.1"
port     = 7010

[[gateway]]
protocol = 2
instance = 1
enabled  = true
host     = "10.0.0.2"
port     = 7110
)");

    ASSERT_EQ(config.gateway_endpoints.size(), 2U);
    EXPECT_NE(config.gateway_endpoints[0].service_name(), config.gateway_endpoints[1].service_name());
}

// Two entries on the same key would register one service name twice, and every report for
// that pair would go to whichever won -- silently, and differently depending on order.
TEST(SequencerConfigurationLoaderTest, RejectsDuplicateProtocolAndInstance) {
    EXPECT_THROW(load_with_gateways(R"(
[[gateway]]
protocol = 1
instance = 1
enabled  = true
host     = "10.0.0.1"
port     = 7010

[[gateway]]
protocol = 1
instance = 1
enabled  = true
host     = "10.0.0.9"
port     = 7019
)"),
                 pubsub_itc_fw::ConfigurationException);
}

// enabled = false is how preprod, prod and test-1 run without the binary gateway. The
// entry stays in the file; the sequencer simply never dials it.
TEST(SequencerConfigurationLoaderTest, SkipsDisabledEntries) {
    const auto config = load_with_gateways(R"(
[[gateway]]
protocol = 1
instance = 1
enabled  = true
host     = "10.0.0.1"
port     = 7010

[[gateway]]
protocol = 2
instance = 1
enabled  = false
host     = "10.0.0.2"
port     = 7110
)");

    ASSERT_EQ(config.gateway_endpoints.size(), 1U);
    EXPECT_EQ(config.gateway_endpoints[0].protocol, 1);
}

// A gateway table must say whether the gateway is deployed: a missing enabled would leave nothing in the file to show
// whether the sequencer reports to that gateway.
TEST(SequencerConfigurationLoaderTest, AGatewayThatDoesNotSayWhetherItIsEnabledIsRefused) {
    EXPECT_THROW(load_with_gateways(R"(
[[gateway]]
protocol = 1
instance = 1
host     = "10.0.0.1"
port     = 7010
)"),
                 pubsub_itc_fw::ConfigurationException);
}

// Checked after filtering rather than on the raw table count. A config whose every gateway
// is disabled must fail here, not start a sequencer with nowhere to deliver reports.
TEST(SequencerConfigurationLoaderTest, RejectsAConfigWhereEveryGatewayIsDisabled) {
    EXPECT_THROW(load_with_gateways(R"(
[[gateway]]
protocol = 1
instance = 1
enabled  = false
host     = "10.0.0.1"
port     = 7010
)"),
                 pubsub_itc_fw::ConfigurationException);
}

TEST(SequencerConfigurationLoaderTest, RejectsNoGatewaysAtAll) {
    EXPECT_THROW(load_with_gateways(""), pubsub_itc_fw::ConfigurationException);
}

// Instances are numbered from 1, so 0 is not a lower bound to be defaulted -- it is a
// mistake, and one that would key a connection map entry nothing ever looks up.
TEST(SequencerConfigurationLoaderTest, RejectsInstanceBelowOne) {
    EXPECT_THROW(load_with_gateways(R"(
[[gateway]]
protocol = 1
instance = 0
enabled  = true
host     = "10.0.0.1"
port     = 7010
)"),
                 pubsub_itc_fw::ConfigurationException);
}

TEST(SequencerConfigurationLoaderTest, RejectsAPortOutOfRange) {
    EXPECT_THROW(load_with_gateways(R"(
[[gateway]]
protocol = 1
instance = 1
enabled  = true
host     = "10.0.0.1"
port     = 70000
)"),
                 pubsub_itc_fw::ConfigurationException);
}

// Every field is required. Defaulting a host or port would give a sequencer
// that quietly dials the wrong place, which is worse than one that refuses to start.
TEST(SequencerConfigurationLoaderTest, RejectsAnEntryMissingItsPort) {
    EXPECT_THROW(load_with_gateways(R"(
[[gateway]]
protocol = 1
instance = 1
enabled  = true
host     = "10.0.0.1"
)"),
                 pubsub_itc_fw::ConfigurationException);
}

namespace {

const char* const one_gateway = R"(
[[gateway]]
protocol = 1
instance = 1
enabled  = true
host     = "10.0.0.1"
port     = 7010
)";

} // namespaces

// docs/availability/the_record_of_commands_never_stops_trading.md, sections 4 to 6.
TEST(SequencerConfigurationLoaderTest, ReadsTheDailyCapacityForNewOrdersAndTheFirmsShares) {
    const auto config = load_with_gateways(one_gateway);
    EXPECT_EQ(config.most_new_orders_in_a_day, 1000);
    EXPECT_EQ(config.record_entries(), 2000U) << "an entry for each new order and one for its first cancel";
    EXPECT_EQ(config.default_firm_new_orders_in_a_day, 100);
    EXPECT_EQ(config.open_orders_capacity, 50);
    EXPECT_EQ(config.firm_shares_file, "firm_shares.toml");
}

TEST(SequencerConfigurationLoaderTest, RejectsAnOpenOrderCapacityNotBelowTheDailyCapacity) {
    std::string sections(required_sections);
    const std::string capacity = "open_orders_capacity = 50";
    sections.replace(sections.find(capacity), capacity.size(), "open_orders_capacity = 1000");
    pubsub_itc_fw::TomlConfiguration toml;
    const auto [ok, error] = toml.load_string(sections + one_gateway);
    ASSERT_TRUE(ok) << error;
    EXPECT_THROW(sequencer::SequencerConfigurationLoader::load(toml), pubsub_itc_fw::ConfigurationException);
}

TEST(SequencerConfigurationLoaderTest, RejectsADefaultShareOfNone) {
    std::string sections(required_sections);
    const std::string share = "default_firm_new_orders_in_a_day = 100";
    sections.replace(sections.find(share), share.size(), "default_firm_new_orders_in_a_day = 0");
    pubsub_itc_fw::TomlConfiguration toml;
    const auto [ok, error] = toml.load_string(sections + one_gateway);
    ASSERT_TRUE(ok) << error;
    EXPECT_THROW(sequencer::SequencerConfigurationLoader::load(toml), pubsub_itc_fw::ConfigurationException);
}

TEST(SequencerConfigurationLoaderTest, RejectsASegmentTooSmallForTheLargestRecord) {
    const std::string shipped = "segment_size              = 4194304";
    // The largest message is 1 MiB, and a segment of exactly that has no room for what the WAL stores around a record.
    const std::string too_small = "segment_size              = 1048576";
    std::string sections(required_sections);
    sections.replace(sections.find(shipped), shipped.size(), too_small);
    pubsub_itc_fw::TomlConfiguration toml;
    const auto [ok, error] = toml.load_string(sections + one_gateway);
    ASSERT_TRUE(ok) << error;
    EXPECT_THROW(sequencer::SequencerConfigurationLoader::load(toml), pubsub_itc_fw::ConfigurationException);
}

TEST(SequencerConfigurationLoaderTest, ReadsWhatACommandAddsToTheWal) {
    const auto config = load_with_gateways(one_gateway);
    EXPECT_EQ(config.wal_bytes_for_each_command, 833);
}

TEST(SequencerConfigurationLoaderTest, RejectsACommandThatAddsNothingToTheWal) {
    std::string sections(required_sections);
    const std::string bytes = "bytes_for_each_command = 833";
    sections.replace(sections.find(bytes), bytes.size(), "bytes_for_each_command = 0");
    pubsub_itc_fw::TomlConfiguration toml;
    const auto [ok, error] = toml.load_string(sections + one_gateway);
    ASSERT_TRUE(ok) << error;
    EXPECT_THROW(sequencer::SequencerConfigurationLoader::load(toml), pubsub_itc_fw::ConfigurationException);
}

TEST(SequencerConfigurationLoaderTest, ReadsHowManyOrdersTheLeaderHoldsAtMost) {
    const auto config = load_with_gateways(one_gateway);
    EXPECT_EQ(config.orders_held_at_most, 64U);
}

TEST(SequencerConfigurationLoaderTest, ReadsHowLongTheVenueMayBeWithoutAMatchingEngine) {
    const auto config = load_with_gateways(one_gateway);
    EXPECT_TRUE(config.send_every_report);
    EXPECT_EQ(config.automatic_recovery_limit_seconds, 12);
    EXPECT_EQ(config.orders_held_at_most_seconds, 4);
}

TEST(SequencerConfigurationLoaderTest, RejectsHoldingOrdersForLessThanOneSecond) {
    std::string sections(required_sections);
    const std::string limit = "orders_held_at_most_seconds = 4";
    sections.replace(sections.find(limit), limit.size(), "orders_held_at_most_seconds = 0");
    pubsub_itc_fw::TomlConfiguration toml;
    const auto [ok, error] = toml.load_string(sections + one_gateway);
    ASSERT_TRUE(ok) << error;
    EXPECT_THROW(sequencer::SequencerConfigurationLoader::load(toml), pubsub_itc_fw::ConfigurationException);
}

TEST(SequencerConfigurationLoaderTest, RejectsARecoveryLimitBelowOneSecond) {
    std::string sections(required_sections);
    const std::string limit = "automatic_recovery_limit_seconds = 12";
    sections.replace(sections.find(limit), limit.size(), "automatic_recovery_limit_seconds = 0");
    pubsub_itc_fw::TomlConfiguration toml;
    const auto [ok, error] = toml.load_string(sections + one_gateway);
    ASSERT_TRUE(ok) << error;
    EXPECT_THROW(sequencer::SequencerConfigurationLoader::load(toml), pubsub_itc_fw::ConfigurationException);
}

TEST(SequencerConfigurationLoaderTest, ReadsHowLongAnEngineMayGoWithoutProgress) {
    const auto config = load_with_gateways(one_gateway);
    EXPECT_EQ(config.engine_stall_limit_seconds, 3) << "the largest that fits orders held for 4 seconds, with a query a second";
}

TEST(SequencerConfigurationLoaderTest, RejectsAStallLimitShorterThanTwoQueries) {
    std::string sections(required_sections);
    const std::string limit = "engine_stall_limit_seconds = 3";
    sections.replace(sections.find(limit), limit.size(), "engine_stall_limit_seconds = 1");
    pubsub_itc_fw::TomlConfiguration toml;
    const auto [ok, error] = toml.load_string(sections + one_gateway);
    ASSERT_TRUE(ok) << error;
    EXPECT_THROW(sequencer::SequencerConfigurationLoader::load(toml), pubsub_itc_fw::ConfigurationException);
}

TEST(SequencerConfigurationLoaderTest, RejectsAStallLimitThatWithItsQueryOutlastsTheLongestOrdersAreHeld) {
    std::string sections(required_sections);
    const std::string limit = "engine_stall_limit_seconds = 3";
    sections.replace(sections.find(limit), limit.size(), "engine_stall_limit_seconds = 4");
    pubsub_itc_fw::TomlConfiguration toml;
    const auto [ok, error] = toml.load_string(sections + one_gateway);
    ASSERT_TRUE(ok) << error;
    EXPECT_THROW(sequencer::SequencerConfigurationLoader::load(toml), pubsub_itc_fw::ConfigurationException);
}

TEST(SequencerConfigurationLoaderTest, ReadsHowLongEveryGatewayOfAProtocolMayBeDown) {
    EXPECT_EQ(load_with_gateways(one_gateway).gateway_outage_alarm_after_seconds, 7);
}

TEST(SequencerConfigurationLoaderTest, RejectsAGatewayOutageAlarmWithNoWait) {
    std::string sections(required_sections);
    const std::string wait = "gateway_outage_alarm_after_seconds = 7";
    sections.replace(sections.find(wait), wait.size(), "gateway_outage_alarm_after_seconds = 0");
    pubsub_itc_fw::TomlConfiguration toml;
    const auto [ok, error] = toml.load_string(sections + one_gateway);
    ASSERT_TRUE(ok) << error;
    EXPECT_THROW(sequencer::SequencerConfigurationLoader::load(toml), pubsub_itc_fw::ConfigurationException);
}

TEST(SequencerConfigurationLoaderTest, ReadsHowManyOfASessionsOrdersOneCommandCancels) {
    EXPECT_EQ(load_with_gateways(one_gateway).cancel_on_disconnect_orders_per_command, 250);
}

TEST(SequencerConfigurationLoaderTest, RejectsACancelCommandThatCancelsNothing) {
    std::string sections(required_sections);
    const std::string orders = "orders_per_command = 250";
    sections.replace(sections.find(orders), orders.size(), "orders_per_command = 0");
    pubsub_itc_fw::TomlConfiguration toml;
    const auto [ok, error] = toml.load_string(sections + one_gateway);
    ASSERT_TRUE(ok) << error;
    EXPECT_THROW(sequencer::SequencerConfigurationLoader::load(toml), pubsub_itc_fw::ConfigurationException);
}

TEST(SequencerConfigurationLoaderTest, ReadsWhatTheEndOfDayWaitsFor) {
    const auto config = load_with_gateways(one_gateway);
    EXPECT_EQ(config.end_of_day_publishers, 2);
    EXPECT_EQ(config.end_of_day_longest_wait_for_copies_seconds, 45);
    EXPECT_EQ(config.last_state_file, "/run/venue/sequencer_primary.last_state");
}

TEST(SequencerConfigurationLoaderTest, RejectsAnEndOfDayWaitBelowOneSecond) {
    std::string sections(required_sections);
    const std::string limit = "longest_wait_for_copies_seconds = 45";
    sections.replace(sections.find(limit), limit.size(), "longest_wait_for_copies_seconds = 0");
    pubsub_itc_fw::TomlConfiguration toml;
    const auto [ok, error] = toml.load_string(sections + one_gateway);
    ASSERT_TRUE(ok) << error;
    EXPECT_THROW(sequencer::SequencerConfigurationLoader::load(toml), pubsub_itc_fw::ConfigurationException);
}

TEST(SequencerConfigurationLoaderTest, RejectsANegativeNumberOfPublishers) {
    std::string sections(required_sections);
    const std::string publishers = "publishers = 2";
    sections.replace(sections.find(publishers), publishers.size(), "publishers = -1");
    pubsub_itc_fw::TomlConfiguration toml;
    const auto [ok, error] = toml.load_string(sections + one_gateway);
    ASSERT_TRUE(ok) << error;
    EXPECT_THROW(sequencer::SequencerConfigurationLoader::load(toml), pubsub_itc_fw::ConfigurationException);
}

TEST(SequencerConfigurationLoaderTest, ReadsTheListenerForOperators) {
    const auto config = load_with_gateways(one_gateway);
    EXPECT_EQ(config.operator_listen_host, "127.0.0.1");
    EXPECT_EQ(config.operator_listen_port, 11'050);
    EXPECT_EQ(config.operator_tls_certificate_path, "operator_listener.crt");
    EXPECT_EQ(config.operator_tls_private_key_path, "operator_listener.key");
    EXPECT_EQ(config.operator_tls_ca_path, "operator_ca.crt");
}

// Without a certificate authority, any client could halt the venue.
TEST(SequencerConfigurationLoaderTest, RejectsAListenerForOperatorsWithNoCertificateAuthority) {
    std::string sections(required_sections);
    const std::string authority = "tls_ca_path          = \"operator_ca.crt\"";
    sections.replace(sections.find(authority), authority.size(), "tls_ca_path          = \"\"");
    pubsub_itc_fw::TomlConfiguration toml;
    const auto [ok, error] = toml.load_string(sections + one_gateway);
    ASSERT_TRUE(ok) << error;
    EXPECT_THROW(sequencer::SequencerConfigurationLoader::load(toml), pubsub_itc_fw::ConfigurationException);
}

TEST(SequencerConfigurationLoaderTest, ReadsHowManyRecordsAreKeptForThePublishers) {
    const auto config = load_with_gateways(one_gateway);
    EXPECT_EQ(config.records_kept_for_publishers, 100U);
    EXPECT_EQ(config.bytes_kept_for_publishers, 40'000U);
}

TEST(SequencerConfigurationLoaderTest, AcceptsKeepingNoRecordsForThePublishers) {
    std::string sections(required_sections);
    const std::string kept = "records_kept_for_publishers = 100";
    sections.replace(sections.find(kept), kept.size(), "records_kept_for_publishers = 0");
    pubsub_itc_fw::TomlConfiguration toml;
    const auto [ok, error] = toml.load_string(sections + one_gateway);
    ASSERT_TRUE(ok) << error;
    EXPECT_EQ(sequencer::SequencerConfigurationLoader::load(toml).records_kept_for_publishers, 0U);
}

TEST(SequencerConfigurationLoaderTest, RejectsKeepingANegativeNumberOfBytesForThePublishers) {
    std::string sections(required_sections);
    const std::string kept = "bytes_kept_for_publishers   = 40000";
    sections.replace(sections.find(kept), kept.size(), "bytes_kept_for_publishers   = -1");
    pubsub_itc_fw::TomlConfiguration toml;
    const auto [ok, error] = toml.load_string(sections + one_gateway);
    ASSERT_TRUE(ok) << error;
    EXPECT_THROW(sequencer::SequencerConfigurationLoader::load(toml), pubsub_itc_fw::ConfigurationException);
}

TEST(SequencerConfigurationLoaderTest, RejectsHoldingNoOrders) {
    std::string sections(required_sections);
    const std::string held = "orders_held_at_most = 64";
    sections.replace(sections.find(held), held.size(), "orders_held_at_most = 0");
    pubsub_itc_fw::TomlConfiguration toml;
    const auto [ok, error] = toml.load_string(sections + one_gateway);
    ASSERT_TRUE(ok) << error;
    EXPECT_THROW(sequencer::SequencerConfigurationLoader::load(toml), pubsub_itc_fw::ConfigurationException);
}

TEST(SequencerConfigurationLoaderTest, RejectsADailyCapacityOfNoNewOrders) {
    std::string sections(required_sections);
    const std::string reserved = "most_new_orders_in_a_day = 1000";
    sections.replace(sections.find(reserved), reserved.size(), "most_new_orders_in_a_day = 0");
    pubsub_itc_fw::TomlConfiguration toml;
    const auto [ok, error] = toml.load_string(sections + one_gateway);
    ASSERT_TRUE(ok) << error;
    EXPECT_THROW(sequencer::SequencerConfigurationLoader::load(toml), pubsub_itc_fw::ConfigurationException);
}

// Which instance of the pair this is must be stated, whether or not high availability is on, because with it off the
// secondary refuses to start (R-0163, BUG-0061).
TEST(SequencerConfigurationLoaderTest, ReadsTheRoleWithHighAvailabilityOff) {
    std::string sections(required_sections);
    const std::string enabled = "enabled                     = true";
    sections.replace(sections.find(enabled), enabled.size(), "enabled                     = false");
    const std::string role = "role                        = \"primary\"";
    sections.replace(sections.find(role), role.size(), "role                        = \"secondary\"");
    pubsub_itc_fw::TomlConfiguration toml;
    const auto [ok, error] = toml.load_string(sections + one_gateway);
    ASSERT_TRUE(ok) << error;
    const auto config = sequencer::SequencerConfigurationLoader::load(toml);
    EXPECT_FALSE(config.ha_enabled);
    EXPECT_EQ(config.ha_role, "secondary");
}

TEST(SequencerConfigurationLoaderTest, RejectsAMissingOrUnknownRole) {
    for (const std::string& replacement : {std::string(""), std::string("role                        = \"tertiary\"")}) {
        std::string sections(required_sections);
        const std::string role = "role                        = \"primary\"";
        sections.replace(sections.find(role), role.size(), replacement);
        pubsub_itc_fw::TomlConfiguration toml;
        const auto [ok, error] = toml.load_string(sections + one_gateway);
        ASSERT_TRUE(ok) << error;
        EXPECT_THROW(sequencer::SequencerConfigurationLoader::load(toml), pubsub_itc_fw::ConfigurationException) << "with '" << replacement << "'";
    }
}

// The leader checks every command against its record of identifiers with high availability off too, so the record's
// size is read in both configurations.
TEST(SequencerConfigurationLoaderTest, ReadsHowManyCommandIdentifiersToReserveWithHighAvailabilityOff) {
    std::string sections(required_sections);
    const std::string enabled = "enabled                     = true";
    sections.replace(sections.find(enabled), enabled.size(), "enabled                     = false");
    pubsub_itc_fw::TomlConfiguration toml;
    const auto [ok, error] = toml.load_string(sections + one_gateway);
    ASSERT_TRUE(ok) << error;
    const auto config = sequencer::SequencerConfigurationLoader::load(toml);
    EXPECT_FALSE(config.ha_enabled);
    EXPECT_EQ(config.most_new_orders_in_a_day, 1000);
}

namespace {

// Every switch on, so that each test below can switch one off.
std::string sequencer_text_with_everything_on() {
    std::string text = pubsub_itc_fw::tests_common::with_pinning(std::string(required_sections) + one_gateway);
    text = pubsub_itc_fw::tests_common::with_setting(text, {"metrics", "enabled", "true"});
    text = pubsub_itc_fw::tests_common::with_setting(text, {"metrics", "wal_append_buckets", "[1000, 2000]"});
    return pubsub_itc_fw::tests_common::with_setting(text, {"metrics", "order_path_elapsed_buckets", "[1000, 2000]"});
}

} // namespaces

// Every setting is either read or declared as having no effect while its switch is off, whichever way each switch is.
TEST(SequencerConfigurationLoaderTest, ASettingWithNoEffectIsReportedAsNotUsed) {
    const pubsub_itc_fw::tests_common::SettingsNotUsedLoader load_text = [](const std::string& written) {
        pubsub_itc_fw::TomlConfiguration toml;
        const auto [ok, error] = toml.load_string(written);
        EXPECT_TRUE(ok) << error;
        return sequencer::SequencerConfigurationLoader::load(toml).settings_not_used;
    };
    const std::string text = sequencer_text_with_everything_on();
    pubsub_itc_fw::tests_common::check_not_used_when(load_text, text, {"reactor", "cpu_pinning_enabled", "false"},
                                                     pubsub_itc_fw::tests_common::settings_only_for_pinning);
    pubsub_itc_fw::tests_common::check_not_used_when(load_text, text, {"ha", "enabled", "false"},
                                                     {"matching_engine_secondary", "peer", "lease", "commands.orders_held_at_most", "ha.arbiter_primary_host",
                                                      "ha.arbiter_primary_port", "ha.arbiter_secondary_host", "ha.arbiter_secondary_port"});
    pubsub_itc_fw::tests_common::check_not_used_when(load_text, text, {"metrics", "enabled", "false"},
                                                     {"metrics.wal_append_buckets", "metrics.order_path_elapsed_buckets"});
}

TEST(SequencerConfigurationLoaderTest, AMisspeltSettingIsRefused) {
    const pubsub_itc_fw::tests_common::SettingsNotUsedLoader load_text = [](const std::string& written) {
        pubsub_itc_fw::TomlConfiguration toml;
        const auto [ok, error] = toml.load_string(written);
        EXPECT_TRUE(ok) << error;
        return sequencer::SequencerConfigurationLoader::load(toml).settings_not_used;
    };
    pubsub_itc_fw::tests_common::check_misspelt_setting_is_refused(load_text, sequencer_text_with_everything_on());
}

TEST(SequencerConfigurationLoaderTest, AGatewaySwitchedOffIsReportedAsNotUsed) {
    const auto config =
        load_with_gateways(std::string(one_gateway) + "[[gateway]]\nprotocol = 2\ninstance = 1\nenabled = false\nhost = \"10.0.0.2\"\nport = 7110\n");
    EXPECT_EQ(config.gateway_endpoints.size(), 1U);
    EXPECT_NE(std::find(config.settings_not_used.begin(), config.settings_not_used.end(), "gateway[1]: its enabled is false"), config.settings_not_used.end());
}

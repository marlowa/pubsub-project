// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <fstream>
#include <string>
#include <vector>

#include <gtest/gtest.h>

#include <pubsub_itc_fw/tests_common/ScratchDirectory.hpp>
#include <pubsub_itc_fw/tests_common/SettingsNotUsedChecks.hpp>

#include "FixOrderGatewayConfigurationLoader.hpp"

namespace {

// A complete configuration with every switch on, so that each test can switch one off.
constexpr const char* everything_on = R"(
[network]
listen_host = "127.0.0.1"
listen_port = 9879
tls_listen_port = 9880
raw_buffer_capacity = 16777216
execution_report_listen_host = "127.0.0.1"
execution_report_listen_port = 11010

[authentication_service]
host = "127.0.0.1"
port = 11070
secondary_host = "127.0.0.1"
secondary_port = 11071

[ha]
enabled = true

[sequencer]
primary_host = "127.0.0.1"
primary_port = 11001
secondary_host = "127.0.0.1"
secondary_port = 11002

[gateway]
instance_id = 1

[fix_session]
sender_comp_id = "GATEWAY"
default_target_comp_id = "CLIENT"

[timeouts]
logon_timeout = "30s"
scram_auth_timeout = "10s"
authentication_heartbeat_interval = "30s"

[cancel_on_disconnect]
enabled = true
grace_period = "30s"

[logging]
applog_level = "info"
syslog_level = "critical"
mode = "size"
max_file_size = 10240000
max_backup_files = 10

[metrics]
enabled = true
application = "pubsub"
component = "fix_order_gateway_a"
listen_host = "127.0.0.1"
listen_port = 9211
order_round_trip_buckets = [1000, 2000]
order_ingress_to_forward_buckets = [1000, 2000]
order_path_elapsed_buckets = [1000, 2000]

[reactor]
cpu_pinning_enabled = true
cpu_pinning_reserve_cpu0 = true
cpu_registry_shm_path = "pubsub_cpu_registry"
cpu_registry_lock_file = "pubsub_cpu_registry.lock"
cpu_layout_file = "cpu_layout.toml"
cpu_layout_component = "fix_order_gateway_a"
connect_retry_warning_interval = "15m"
spin_before_block = "50ms"
quiet_spins_between_polls = 64
connection_waiting_sends_maximum = 65536
connection_waiting_bytes_maximum = 33554432
socket_send_buffer_size = 0

[event_queue_pool]
objects_per_slab = 80000
initial_slabs = 1

[command_queue_pool]
objects_per_slab = 40960
initial_slabs = 1

[fix_tls]
enabled = true
cert = "fix_gateway.crt"
key = "fix_gateway.key"

[fix_capture]
enabled = false
file = "fix_capture.bin"
ring_bytes = 67108864

[fix_limits]
max_symbol_length = 35
max_order_qty_length = 24
max_security_id_length = 64
max_security_id_source_length = 4
max_account_length = 32
max_ex_destination_length = 32
max_exec_inst_length = 32
max_text_length = 256
max_party_id_length = 64
max_party_sub_id_length = 64
max_underlying_security_id_length = 64
max_party_entries = 16
max_party_sub_id_entries = 8
max_underlying_entries = 16

[unanswered_commands]
commands = 262144
bytes = 67108864
limit = 16384

[members]
most_connected = 64
reports_waiting_maximum = 32768
taking_nothing_disconnect_seconds = 30

[end_of_day]
last_state_file = "fix_order_gateway_a.last_state"
)";

class FixOrderGatewayConfigurationLoaderTest : public ::testing::Test {
  protected:
    void SetUp() override {
        directory_ = pubsub_itc_fw::tests_common::make_scratch_directory("fix_order_gateway_configuration");
    }
    void TearDown() override {
        pubsub_itc_fw::tests_common::remove_scratch_directory(directory_);
    }

    [[nodiscard]] std::vector<std::string> settings_not_used(const std::string& text) const {
        const std::string path = directory_ + "/fix_order_gateway_a.toml";
        std::ofstream(path) << text;
        return std::get<0>(fix_order_gateway::FixOrderGatewayConfigurationLoader::load_and_init_logging(path, directory_ + "/gateway.log")).settings_not_used;
    }

    std::string directory_;
};

} // namespaces

// Every setting is either read or declared as having no effect while its switch is off, whichever way each switch is.
TEST_F(FixOrderGatewayConfigurationLoaderTest, ASettingWithNoEffectIsReportedAsNotUsed) {
    const pubsub_itc_fw::tests_common::SettingsNotUsedLoader load_text = [this](const std::string& written) { return settings_not_used(written); };
    const std::string text = everything_on;
    pubsub_itc_fw::tests_common::check_not_used_when(load_text, text, {"reactor", "cpu_pinning_enabled", "false"},
                                                     pubsub_itc_fw::tests_common::settings_only_for_pinning);
    pubsub_itc_fw::tests_common::check_not_used_when(
        load_text, text, {"ha", "enabled", "false"},
        {"sequencer.secondary_host", "sequencer.secondary_port", "authentication_service.secondary_host", "authentication_service.secondary_port"});
    pubsub_itc_fw::tests_common::check_not_used_when(
        load_text, text, {"metrics", "enabled", "false"},
        {"metrics.order_round_trip_buckets", "metrics.order_ingress_to_forward_buckets", "metrics.order_path_elapsed_buckets"});
    pubsub_itc_fw::tests_common::check_not_used_when(load_text, text, {"logging", "mode", "\"none\""}, {"logging.max_file_size", "logging.max_backup_files"});
    pubsub_itc_fw::tests_common::check_not_used_when(load_text, text, {"fix_tls", "enabled", "false"},
                                                     {"fix_tls.cert", "fix_tls.key", "network.tls_listen_port"});
}

TEST_F(FixOrderGatewayConfigurationLoaderTest, AMisspeltSettingIsRefused) {
    const pubsub_itc_fw::tests_common::SettingsNotUsedLoader load_text = [this](const std::string& written) { return settings_not_used(written); };
    pubsub_itc_fw::tests_common::check_misspelt_setting_is_refused(load_text, everything_on);
}

// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include "SequencerConfigurationLoader.hpp"
#include "SequencerConfiguration.hpp"
#include "StalledEngineRule.hpp"

#include <cstddef>
#include <cstdint>
#include <string>

#include <OrderPathMetrics.hpp>
#include <pubsub_itc_fw/ConfigurationException.hpp>
#include <pubsub_itc_fw/FwLogLevel.hpp>
#include <pubsub_itc_fw/LeaseTiming.hpp>
#include <pubsub_itc_fw/MetricsConfigurationLoader.hpp>
#include <pubsub_itc_fw/ReactorConfiguration.hpp>
#include <pubsub_itc_fw/TestEventsConfiguration.hpp>
#include <pubsub_itc_fw/TomlConfiguration.hpp>
#include <pubsub_itc_fw/Wal.hpp>

namespace sequencer {

namespace {

// The stall limit must cover two queries, so that one late answer cannot make an engine look stopped, and with the query
// that finds it must not outlast the longest orders are held, so that a member waits no longer for the venue to act on a
// stopped engine than it may wait for any change of engine leader
// (docs/availability/a_matching_engine_that_stops_working.md, section 4.4).
void check_engine_stall_limit(const SequencerConfiguration& config) {
    const int64_t query_interval_seconds = StalledEngineRule::query_interval.count();
    if (config.engine_stall_limit_seconds < 2 * query_interval_seconds) {
        throw pubsub_itc_fw::ConfigurationException("SequencerConfigurationLoader: recovery.engine_stall_limit_seconds must be at least " +
                                                    std::to_string(2 * query_interval_seconds) + ", two intervals between queries, got " +
                                                    std::to_string(config.engine_stall_limit_seconds));
    }
    if (config.engine_stall_limit_seconds + query_interval_seconds > config.orders_held_at_most_seconds) {
        throw pubsub_itc_fw::ConfigurationException(
            "SequencerConfigurationLoader: recovery.engine_stall_limit_seconds plus the " + std::to_string(query_interval_seconds) +
            " second interval between queries must be no more than recovery.orders_held_at_most_seconds, " +
            std::to_string(config.orders_held_at_most_seconds) + ", got " + std::to_string(config.engine_stall_limit_seconds));
    }
}

} // un-named namespace

SequencerConfiguration SequencerConfigurationLoader::load(const std::string& file_path) {
    pubsub_itc_fw::TomlConfiguration toml;

    auto [ok, error] = toml.load_file(file_path);
    if (!ok) {
        throw pubsub_itc_fw::ConfigurationException("SequencerConfigurationLoader: failed to load '" + file_path + "': " + error);
    }
    return load(toml);
}

SequencerConfiguration SequencerConfigurationLoader::load(const pubsub_itc_fw::TomlConfiguration& toml) {
    SequencerConfiguration config;

    try {
        toml.get_required_except("network.listen_host", config.listen_host);
        toml.get_required_except("network.execution_report_listen_host", config.execution_report_listen_host);
        toml.get_required_except("matching_engine.host", config.matching_engine_host);
        toml.get_required_except("ha.enabled", config.ha_enabled);

        int32_t listen_port = 0;
        int32_t execution_report_listen_port = 0;
        int32_t matching_engine_port = 0;

        toml.get_required_except("network.listen_port", listen_port);
        toml.get_required_except("network.execution_report_listen_port", execution_report_listen_port);
        toml.get_required_except("matching_engine.port", matching_engine_port);
        toml.get_required_except("ha.instance_id", config.instance_id);
        toml.get_required_except("ha.role", config.ha_role);
        if (config.ha_role != "primary" && config.ha_role != "secondary") {
            throw pubsub_itc_fw::ConfigurationException("SequencerConfigurationLoader: ha.role must be 'primary' or 'secondary', got '" + config.ha_role + "'");
        }

        auto validate_port = [&](int32_t port, const std::string& name) {
            if (port < 1 || port > 65'535) {
                throw pubsub_itc_fw::ConfigurationException("SequencerConfigurationLoader: " + name + " must be in range [1, 65535], got " +
                                                            std::to_string(port));
            }
        };

        validate_port(listen_port, "network.listen_port");
        validate_port(execution_report_listen_port, "network.execution_report_listen_port");
        validate_port(matching_engine_port, "matching_engine.port");

        config.listen_port = static_cast<uint16_t>(listen_port);
        config.execution_report_listen_port = static_cast<uint16_t>(execution_report_listen_port);
        config.matching_engine_port = static_cast<uint16_t>(matching_engine_port);

        // Gateways are an array of tables, one per process:
        //
        //   [[gateway]]
        //   protocol = 1        # gateway_ids::fix_order_gateway
        //   instance = 1
        //   host     = "127.0.0.1"
        //   port     = 7010
        //
        // A gateway that is not deployed simply has no entry. That replaces the earlier
        // binary_order_gateway.enabled switch, which said the same thing less directly, and it
        // lets a protocol run as several instances -- which a scalar host/port pair could
        // not express at all.
        //
        // Every field is required on every entry. Defaulting an endpoint would give a
        // sequencer that quietly dials the wrong place, and defaulting an instance number
        // would let two entries collide on the same service name.
        const size_t gateway_count = toml.array_size("gateway");

        for (size_t index = 0; index < gateway_count; ++index) {
            SequencerConfiguration::GatewayEndpoint endpoint;
            const std::string prefix = "gateway[" + std::to_string(index) + "].";

            // enabled lets an environment switch a gateway off without deleting its table, which is how
            // preprod, prod and test-1 run without the binary gateway.
            bool enabled = false;
            toml.get_required_except(prefix + "enabled", enabled);
            if (!enabled) {
                toml.declare_present_on_purpose("gateway[" + std::to_string(index) + "]", "its enabled is false");
                continue;
            }

            int32_t protocol = 0;
            int32_t instance = 0;
            int32_t port = 0;
            toml.get_required_except(prefix + "protocol", protocol);
            toml.get_required_except(prefix + "instance", instance);
            toml.get_required_except(prefix + "host", endpoint.host);
            toml.get_required_except(prefix + "port", port);
            validate_port(port, prefix + "port");

            if (protocol <= 0 || protocol > INT16_MAX) {
                throw pubsub_itc_fw::ConfigurationException("SequencerConfigurationLoader: " + prefix + "protocol out of range");
            }
            if (instance <= 0 || instance > INT16_MAX) {
                throw pubsub_itc_fw::ConfigurationException("SequencerConfigurationLoader: " + prefix +
                                                            "instance must be 1 or greater (instances are numbered from 1)");
            }
            endpoint.protocol = static_cast<int16_t>(protocol);
            endpoint.instance = static_cast<int16_t>(instance);
            endpoint.port = static_cast<uint16_t>(port);

            // Two entries sharing a (protocol, instance) would register the same service
            // name twice and silently route every report for that pair to whichever won.
            for (const auto& existing : config.gateway_endpoints) {
                if (existing.protocol == endpoint.protocol && existing.instance == endpoint.instance) {
                    throw pubsub_itc_fw::ConfigurationException("SequencerConfigurationLoader: duplicate gateway (protocol " +
                                                                std::to_string(endpoint.protocol) + ", instance " + std::to_string(endpoint.instance) + ")");
                }
            }
            config.gateway_endpoints.push_back(endpoint);
        }

        // Checked after the loop rather than on the raw count, so that a config whose every
        // gateway is enabled = false fails here rather than starting a sequencer with nowhere
        // to deliver execution reports.
        if (config.gateway_endpoints.empty()) {
            throw pubsub_itc_fw::ConfigurationException("SequencerConfigurationLoader: no enabled [[gateway]] entries; "
                                                        "the sequencer would have nowhere to deliver execution reports");
        }

        if (config.ha_enabled) {
            toml.get_required_except("matching_engine_secondary.host", config.matching_engine_secondary_host);
            int32_t matching_engine_secondary_port = 0;
            toml.get_required_except("matching_engine_secondary.port", matching_engine_secondary_port);
            validate_port(matching_engine_secondary_port, "matching_engine_secondary.port");
            config.matching_engine_secondary_port = static_cast<uint16_t>(matching_engine_secondary_port);

            toml.get_required_except("ha.arbiter_primary_host", config.arbiter_primary_host);
            int32_t arbiter_primary_port = 0;
            toml.get_required_except("ha.arbiter_primary_port", arbiter_primary_port);
            validate_port(arbiter_primary_port, "ha.arbiter_primary_port");
            config.arbiter_primary_port = static_cast<uint16_t>(arbiter_primary_port);

            toml.get_required_except("ha.arbiter_secondary_host", config.arbiter_secondary_host);
            int32_t arbiter_secondary_port = 0;
            toml.get_required_except("ha.arbiter_secondary_port", arbiter_secondary_port);
            validate_port(arbiter_secondary_port, "ha.arbiter_secondary_port");
            config.arbiter_secondary_port = static_cast<uint16_t>(arbiter_secondary_port);

            toml.get_required_except("peer.listen_host", config.peer_listen_host);
            toml.get_required_except("peer.host", config.peer_host);

            int32_t peer_listen_port = 0;
            int32_t peer_port = 0;
            toml.get_required_except("peer.listen_port", peer_listen_port);
            toml.get_required_except("peer.port", peer_port);

            validate_port(peer_listen_port, "peer.listen_port");
            validate_port(peer_port, "peer.port");

            config.peer_listen_port = static_cast<uint16_t>(peer_listen_port);
            config.peer_port = static_cast<uint16_t>(peer_port);
            config.lease = pubsub_itc_fw::LeaseTiming::load(toml, "SequencerConfigurationLoader");

            int64_t orders_held_at_most = 0;
            toml.get_required_except("commands.orders_held_at_most", orders_held_at_most);
            if (orders_held_at_most <= 0) {
                throw pubsub_itc_fw::ConfigurationException("SequencerConfigurationLoader: commands.orders_held_at_most must be positive");
            }
            config.orders_held_at_most = static_cast<size_t>(orders_held_at_most);
        } else {
            toml.declare_each_present_on_purpose({"matching_engine_secondary", "peer", "lease", "commands.orders_held_at_most", "ha.arbiter_primary_host",
                                                  "ha.arbiter_primary_port", "ha.arbiter_secondary_host", "ha.arbiter_secondary_port"},
                                                 "ha.enabled is false");
        }

        // With high availability on or off: the leader checks every command against its record of the commands its WAL
        // holds, sized by the venue's daily capacity for new orders, and limits each firm to its share of it
        // (docs/availability/the_record_of_commands_never_stops_trading.md).
        toml.get_required_except("commands.most_new_orders_in_a_day", config.most_new_orders_in_a_day);
        if (config.most_new_orders_in_a_day <= 0) {
            throw pubsub_itc_fw::ConfigurationException("SequencerConfigurationLoader: commands.most_new_orders_in_a_day must be positive");
        }
        toml.get_required_except("commands.default_firm_new_orders_in_a_day", config.default_firm_new_orders_in_a_day);
        if (config.default_firm_new_orders_in_a_day <= 0) {
            throw pubsub_itc_fw::ConfigurationException("SequencerConfigurationLoader: commands.default_firm_new_orders_in_a_day must be positive");
        }
        toml.get_required_except("commands.open_orders_capacity", config.open_orders_capacity);
        if (config.open_orders_capacity <= 0 || config.open_orders_capacity >= config.most_new_orders_in_a_day) {
            throw pubsub_itc_fw::ConfigurationException(
                "SequencerConfigurationLoader: commands.open_orders_capacity must be positive and less than commands.most_new_orders_in_a_day");
        }
        toml.get_required_except("commands.firm_shares_file", config.firm_shares_file);

        int32_t wal_subscriber_listen_port = 0;
        toml.get_required_except("wal_subscriber.listen_host", config.wal_subscriber_listen_host);
        toml.get_required_except("wal_subscriber.listen_port", wal_subscriber_listen_port);
        validate_port(wal_subscriber_listen_port, "wal_subscriber.listen_port");
        config.wal_subscriber_listen_port = static_cast<uint16_t>(wal_subscriber_listen_port);

        int32_t operator_listen_port = 0;
        toml.get_required_except("operator.listen_host", config.operator_listen_host);
        toml.get_required_except("operator.listen_port", operator_listen_port);
        validate_port(operator_listen_port, "operator.listen_port");
        config.operator_listen_port = static_cast<uint16_t>(operator_listen_port);
        toml.get_required_except("operator.tls_certificate_path", config.operator_tls_certificate_path);
        toml.get_required_except("operator.tls_private_key_path", config.operator_tls_private_key_path);
        toml.get_required_except("operator.tls_ca_path", config.operator_tls_ca_path);
        // Without an authority, any client could halt the venue.
        if (config.operator_tls_ca_path.empty()) {
            throw pubsub_itc_fw::ConfigurationException(
                "SequencerConfigurationLoader: operator.tls_ca_path must name the certificate authority that signs the operators' certificates");
        }

        toml.get_required_except("wal.directory", config.wal_directory);
        int64_t segment_size_bytes = 0;
        toml.get_required_except("wal.segment_size", segment_size_bytes);
        if (segment_size_bytes <= 0) {
            throw pubsub_itc_fw::ConfigurationException("SequencerConfigurationLoader: wal.segment_size must be positive");
        }
        config.wal_segment_size = static_cast<size_t>(segment_size_bytes);
        // A record is itself sent as one message, to the other instance and to subscribers, so none is larger than a message may be.
        const size_t largest_record = pubsub_itc_fw::ReactorConfiguration{}.largest_message_bytes;
        const size_t smallest_segment = pubsub_itc_fw::Wal::smallest_segment_size_for(largest_record);
        if (config.wal_segment_size < smallest_segment) {
            throw pubsub_itc_fw::ConfigurationException("SequencerConfigurationLoader: wal.segment_size is " + std::to_string(config.wal_segment_size) +
                                                        " bytes, and must be at least " + std::to_string(smallest_segment) +
                                                        " to hold a record as large as the largest message, " + std::to_string(largest_record) + " bytes");
        }
        int64_t segments_kept_ready = 0;
        toml.get_required_except("wal.segments_kept_ready", segments_kept_ready);
        if (segments_kept_ready < 1) {
            throw pubsub_itc_fw::ConfigurationException("SequencerConfigurationLoader: wal.segments_kept_ready must be at least 1");
        }
        config.wal_segments_kept_ready = static_cast<size_t>(segments_kept_ready);
        int64_t sync_interval = 0;
        toml.get_required_except("wal.sync_interval_while_without_follower_milliseconds", sync_interval);
        if (sync_interval < 1) {
            throw pubsub_itc_fw::ConfigurationException(
                "SequencerConfigurationLoader: wal.sync_interval_while_without_follower_milliseconds must be at least 1");
        }
        config.wal_sync_interval_without_follower = std::chrono::milliseconds{sync_interval};

        // Zero is allowed for either: nothing is kept, and every record is read back from the WAL.
        int64_t records_kept_for_publishers = 0;
        int64_t bytes_kept_for_publishers = 0;
        toml.get_required_except("wal.records_kept_for_publishers", records_kept_for_publishers);
        toml.get_required_except("wal.bytes_kept_for_publishers", bytes_kept_for_publishers);
        if (records_kept_for_publishers < 0 || bytes_kept_for_publishers < 0) {
            throw pubsub_itc_fw::ConfigurationException(
                "SequencerConfigurationLoader: wal.records_kept_for_publishers and wal.bytes_kept_for_publishers must not be negative");
        }
        config.records_kept_for_publishers = static_cast<size_t>(records_kept_for_publishers);
        config.bytes_kept_for_publishers = static_cast<size_t>(bytes_kept_for_publishers);

        int32_t check_interval_seconds = 0;
        toml.get_required_except("wal.check_interval_seconds", check_interval_seconds);
        if (check_interval_seconds <= 0) {
            throw pubsub_itc_fw::ConfigurationException("SequencerConfigurationLoader: wal.check_interval_seconds must be positive");
        }
        config.check_interval_seconds = check_interval_seconds;

        toml.get_required_except("wal.bytes_for_each_command", config.wal_bytes_for_each_command);
        if (config.wal_bytes_for_each_command <= 0) {
            throw pubsub_itc_fw::ConfigurationException("SequencerConfigurationLoader: wal.bytes_for_each_command must be positive");
        }

        toml.get_required_except("catch_up.send_every_report", config.send_every_report);
        toml.get_required_except("recovery.automatic_recovery_limit_seconds", config.automatic_recovery_limit_seconds);
        if (config.automatic_recovery_limit_seconds < 1) {
            throw pubsub_itc_fw::ConfigurationException("SequencerConfigurationLoader: recovery.automatic_recovery_limit_seconds must be >= 1, got " +
                                                        std::to_string(config.automatic_recovery_limit_seconds));
        }
        toml.get_required_except("recovery.orders_held_at_most_seconds", config.orders_held_at_most_seconds);
        if (config.orders_held_at_most_seconds < 1) {
            throw pubsub_itc_fw::ConfigurationException("SequencerConfigurationLoader: recovery.orders_held_at_most_seconds must be >= 1, got " +
                                                        std::to_string(config.orders_held_at_most_seconds));
        }
        toml.get_required_except("recovery.engine_stall_limit_seconds", config.engine_stall_limit_seconds);
        check_engine_stall_limit(config);
        toml.get_required_except("recovery.gateway_outage_alarm_after_seconds", config.gateway_outage_alarm_after_seconds);
        if (config.gateway_outage_alarm_after_seconds < 1) {
            throw pubsub_itc_fw::ConfigurationException("SequencerConfigurationLoader: recovery.gateway_outage_alarm_after_seconds must be >= 1, got " +
                                                        std::to_string(config.gateway_outage_alarm_after_seconds));
        }
        toml.get_required_except("cancel_on_disconnect.orders_per_command", config.cancel_on_disconnect_orders_per_command);
        if (config.cancel_on_disconnect_orders_per_command < 1) {
            throw pubsub_itc_fw::ConfigurationException("SequencerConfigurationLoader: cancel_on_disconnect.orders_per_command must be >= 1, got " +
                                                        std::to_string(config.cancel_on_disconnect_orders_per_command));
        }
        toml.get_required_except("end_of_day.publishers", config.end_of_day_publishers);
        if (config.end_of_day_publishers < 0) {
            throw pubsub_itc_fw::ConfigurationException("SequencerConfigurationLoader: end_of_day.publishers must not be negative, got " +
                                                        std::to_string(config.end_of_day_publishers));
        }
        toml.get_required_except("end_of_day.last_state_file", config.last_state_file);
        toml.get_required_except("end_of_day.longest_wait_for_copies_seconds", config.end_of_day_longest_wait_for_copies_seconds);
        if (config.end_of_day_longest_wait_for_copies_seconds < 1) {
            throw pubsub_itc_fw::ConfigurationException("SequencerConfigurationLoader: end_of_day.longest_wait_for_copies_seconds must be >= 1, got " +
                                                        std::to_string(config.end_of_day_longest_wait_for_copies_seconds));
        }

        std::string applog_level_str;
        std::string syslog_level_str;
        toml.get_required_except("logging.applog_level", applog_level_str);
        toml.get_required_except("logging.syslog_level", syslog_level_str);

        if (!pubsub_itc_fw::FwLogLevel::from_string(applog_level_str, config.applog_level)) {
            throw pubsub_itc_fw::ConfigurationException("SequencerConfigurationLoader: logging.applog_level '" + applog_level_str +
                                                        "' is not a recognised log level");
        }
        if (!pubsub_itc_fw::FwLogLevel::from_string(syslog_level_str, config.syslog_level)) {
            throw pubsub_itc_fw::ConfigurationException("SequencerConfigurationLoader: logging.syslog_level '" + syslog_level_str +
                                                        "' is not a recognised log level");
        }

        toml.get_required_except("reactor.cpu_pinning_enabled", config.cpu_pinning_enabled);
        toml.get_required_except("reactor.cpu_pinning_reserve_cpu0", config.cpu_pinning_reserve_cpu0);
        // Mandatory only when pinning is on: without both paths the CpuRegistry
        // cannot coordinate with the other processes on this machine.
        if (config.cpu_pinning_enabled) {
            toml.get_required_except("reactor.cpu_registry_shm_path", config.cpu_registry_shm_path);
            toml.get_required_except("reactor.cpu_registry_lock_file", config.cpu_registry_lock_file);
            toml.get_required_except("reactor.cpu_layout_file", config.cpu_layout_file);
            toml.get_required_except("reactor.cpu_layout_component", config.cpu_layout_component);
        } else {
            toml.declare_each_present_on_purpose(
                {"reactor.cpu_registry_shm_path", "reactor.cpu_registry_lock_file", "reactor.cpu_layout_file", "reactor.cpu_layout_component"},
                "reactor.cpu_pinning_enabled is false");
        }

        // Outside the pinning block, which is where it used to be. Metrics and CPU pinning are
        // separate concerns, and a component must publish whether or not it is pinned -- with
        // the load gated on pinning, turning pinning off silently took every metric with it.
        // The gateway loader already had it this way round.
        config.metrics_configuration = pubsub_itc_fw::MetricsConfigurationLoader::load(toml);
        config.test_events = pubsub_itc_fw::TestEventsConfigurationLoader::load(toml);

        // Required rather than defaulted, for the reason GatewayMetrics.hpp gives about its own
        // bounds: a default is the one value nobody revisits, and bounds that do not bracket
        // what is actually served report the same percentile whatever the truth is.
        //
        // Only when metrics are on, which is the rule the gateway loader already follows: a
        // disabled endpoint registers nothing, so requiring the bounds would make turning
        // metrics off mean filling in a value that is never read.
        if (config.metrics_configuration.enabled) {
            toml.get_required_except("metrics.wal_append_buckets", config.wal_append_buckets);
        } else {
            toml.declare_each_present_on_purpose({"metrics.wal_append_buckets", "metrics.order_path_elapsed_buckets"}, "metrics.enabled is false");
        }
        if (config.metrics_configuration.enabled && config.wal_append_buckets.empty()) {
            throw pubsub_itc_fw::ConfigurationException("SequencerConfigurationLoader: metrics.wal_append_buckets must not be empty");
        }
        for (size_t index = 1; index < config.wal_append_buckets.size(); ++index) {
            if (config.wal_append_buckets[index] <= config.wal_append_buckets[index - 1]) {
                throw pubsub_itc_fw::ConfigurationException("SequencerConfigurationLoader: metrics.wal_append_buckets must be strictly ascending");
            }
        }
        // The order-path checkpoints, read through the shared loader so that this component is
        // held to the same validation as every other one on the path. Same rule as above about
        // only reading it when metrics are on.
        if (config.metrics_configuration.enabled) {
            config.order_path_elapsed_buckets = order_path_metrics::load_order_path_elapsed_buckets(toml);
        }
        toml.get_required_except("reactor.connect_retry_warning_interval", config.connect_retry_warning_interval);

        // How long the reactor goes on looking for work before it sleeps, written with its unit -- "50ms" -- as
        // every other duration here is. "0s" means it sleeps as soon as it has nothing to do.
        toml.get_required_except("reactor.spin_before_block", config.reactor_spin_before_block);
        if (config.reactor_spin_before_block.count() < 0) {
            throw pubsub_itc_fw::ConfigurationException("reactor.spin_before_block must not be negative");
        }

        // How many quiet spins the reactor puts between one look for work and the
        // next while it is looking rather than sleeping. Asking the kernel costs about a
        // microsecond and disturbs whatever shares the physical core; a quiet spin costs about
        // thirty nanoseconds and disturbs nothing, but the reactor cannot notice work during
        // one. The number therefore sets how late work is noticed: at thirty nanoseconds a
        // spin, sixty-four of them is roughly two microseconds between looks.
        //
        // The framework's own value is 64. Zero and one both mean look every time round.
        int32_t quiet_spins_from_file{0};
        toml.get_required_except("reactor.quiet_spins_between_polls", quiet_spins_from_file);
        if (quiet_spins_from_file < 0) {
            throw pubsub_itc_fw::ConfigurationException("reactor.quiet_spins_between_polls must not be negative");
        }
        config.reactor_quiet_spins_between_polls = quiet_spins_from_file;

        toml.get_required_except("event_queue_pool.objects_per_slab", config.event_queue_pool_objects_per_slab);
        toml.get_required_except("event_queue_pool.initial_slabs", config.event_queue_pool_initial_slabs);
        if (config.event_queue_pool_objects_per_slab < 1) {
            throw pubsub_itc_fw::ConfigurationException("SequencerConfigurationLoader: event_queue_pool.objects_per_slab must be >= 1, got " +
                                                        std::to_string(config.event_queue_pool_objects_per_slab));
        }
        if (config.event_queue_pool_initial_slabs < 1) {
            throw pubsub_itc_fw::ConfigurationException("SequencerConfigurationLoader: event_queue_pool.initial_slabs must be >= 1, got " +
                                                        std::to_string(config.event_queue_pool_initial_slabs));
        }

        toml.get_required_except("command_queue_pool.objects_per_slab", config.command_queue_pool_objects_per_slab);
        toml.get_required_except("command_queue_pool.initial_slabs", config.command_queue_pool_initial_slabs);
        if (config.command_queue_pool_objects_per_slab < 1) {
            throw pubsub_itc_fw::ConfigurationException("SequencerConfigurationLoader: command_queue_pool.objects_per_slab must be >= 1, got " +
                                                        std::to_string(config.command_queue_pool_objects_per_slab));
        }
        if (config.command_queue_pool_initial_slabs < 1) {
            throw pubsub_itc_fw::ConfigurationException("SequencerConfigurationLoader: command_queue_pool.initial_slabs must be >= 1, got " +
                                                        std::to_string(config.command_queue_pool_initial_slabs));
        }

    } catch (const pubsub_itc_fw::ConfigurationException&) {
        throw;
    }

    // Last, once everything that reads the configuration has done so.
    config.settings_not_used = toml.refuse_unread_keys("SequencerConfigurationLoader");
    return config;
}

} // namespaces

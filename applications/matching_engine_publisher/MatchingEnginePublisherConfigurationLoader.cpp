// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include "MatchingEnginePublisherConfigurationLoader.hpp"
#include "MatchingEnginePublisherConfiguration.hpp"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <string>

#include <pubsub_itc_fw/ConfigurationException.hpp>
#include <pubsub_itc_fw/FwLogLevel.hpp>
#include <pubsub_itc_fw/LeaseTiming.hpp>
#include <pubsub_itc_fw/MetricsConfigurationLoader.hpp>
#include <pubsub_itc_fw/ReactorConfiguration.hpp>
#include <pubsub_itc_fw/TestEventsConfiguration.hpp>
#include <pubsub_itc_fw/TomlConfiguration.hpp>
#include <pubsub_itc_fw/Wal.hpp>

namespace matching_engine_publisher {

MatchingEnginePublisherConfiguration MatchingEnginePublisherConfigurationLoader::load(const std::string& file_path) {
    pubsub_itc_fw::TomlConfiguration toml;
    auto [ok, error] = toml.load_file(file_path);
    if (!ok) {
        throw pubsub_itc_fw::ConfigurationException("MatchingEnginePublisherConfigurationLoader: failed to load '" + file_path + "': " + error);
    }
    return load(toml);
}

MatchingEnginePublisherConfiguration MatchingEnginePublisherConfigurationLoader::load(const pubsub_itc_fw::TomlConfiguration& toml) {
    MatchingEnginePublisherConfiguration config;

    auto validate_port = [&](int32_t port, const std::string& name) {
        if (port < 1 || port > 65'535) {
            throw pubsub_itc_fw::ConfigurationException("MatchingEnginePublisherConfigurationLoader: " + name + " must be in range [1, 65535], got " +
                                                        std::to_string(port));
        }
    };

    try {
        toml.get_required_except("network.listen_host", config.listen_host);

        int32_t sequencer_wal_port = 0;
        int32_t sequencer_wal_secondary_port = 0;
        toml.get_required_except("sequencer_wal.host", config.sequencer_wal_host);
        toml.get_required_except("sequencer_wal.port", sequencer_wal_port);
        toml.get_required_except("sequencer_wal_secondary.host", config.sequencer_wal_secondary_host);
        toml.get_required_except("sequencer_wal_secondary.port", sequencer_wal_secondary_port);
        validate_port(sequencer_wal_port, "sequencer_wal.port");
        validate_port(sequencer_wal_secondary_port, "sequencer_wal_secondary.port");
        config.sequencer_wal_port = static_cast<uint16_t>(sequencer_wal_port);
        config.sequencer_wal_secondary_port = static_cast<uint16_t>(sequencer_wal_secondary_port);

        int32_t orders_listen_port = 0;
        int32_t execution_report_listen_port = 0;
        toml.get_required_except("topics.orders.listen_port", orders_listen_port);
        toml.get_required_except("topics.execution_reports.listen_port", execution_report_listen_port);
        validate_port(orders_listen_port, "topics.orders.listen_port");
        validate_port(execution_report_listen_port, "topics.execution_reports.listen_port");
        config.orders_listen_port = static_cast<uint16_t>(orders_listen_port);
        config.execution_report_listen_port = static_cast<uint16_t>(execution_report_listen_port);
        int32_t technical_events_listen_port = 0;
        toml.get_required_except("topics.technical_events.listen_port", technical_events_listen_port);
        validate_port(technical_events_listen_port, "topics.technical_events.listen_port");
        config.technical_events_listen_port = static_cast<uint16_t>(technical_events_listen_port);

        toml.get_required_except("wal.directory", config.wal_directory);
        int64_t wal_segment_size = 0;
        toml.get_required_except("wal.segment_size", wal_segment_size);
        if (wal_segment_size <= 0) {
            throw pubsub_itc_fw::ConfigurationException("MatchingEnginePublisherConfigurationLoader: wal.segment_size must be positive");
        }
        config.wal_segment_size = static_cast<size_t>(wal_segment_size);
        // A record is itself sent as one message, to the other instance and to subscribers, so none is larger than a message may be.
        const size_t largest_record = pubsub_itc_fw::ReactorConfiguration{}.largest_message_bytes;
        const size_t smallest_segment = pubsub_itc_fw::Wal::smallest_segment_size_for(largest_record);
        if (config.wal_segment_size < smallest_segment) {
            throw pubsub_itc_fw::ConfigurationException(
                "MatchingEnginePublisherConfigurationLoader: wal.segment_size is " + std::to_string(config.wal_segment_size) + " bytes, and must be at least " +
                std::to_string(smallest_segment) + " to hold a record as large as the largest message, " + std::to_string(largest_record) + " bytes");
        }
        int64_t segments_kept_ready = 0;
        toml.get_required_except("wal.segments_kept_ready", segments_kept_ready);
        if (segments_kept_ready < 1) {
            throw pubsub_itc_fw::ConfigurationException("MatchingEnginePublisherConfigurationLoader: wal.segments_kept_ready must be at least 1");
        }
        config.wal_segments_kept_ready = static_cast<size_t>(segments_kept_ready);
        int32_t snapshot_interval_seconds = 0;
        toml.get_required_except("wal.snapshot_interval_seconds", snapshot_interval_seconds);
        if (snapshot_interval_seconds <= 0) {
            throw pubsub_itc_fw::ConfigurationException("MatchingEnginePublisherConfigurationLoader: wal.snapshot_interval_seconds must be positive");
        }
        config.snapshot_interval_seconds = snapshot_interval_seconds;

        toml.get_required_except("end_of_day.last_state_file", config.last_state_file);
        toml.get_required_except("end_of_day.stay_up_after_the_end_seconds", config.stay_up_after_the_end_seconds);
        if (config.stay_up_after_the_end_seconds < 0) {
            throw pubsub_itc_fw::ConfigurationException(
                "MatchingEnginePublisherConfigurationLoader: end_of_day.stay_up_after_the_end_seconds must not be negative, got " +
                std::to_string(config.stay_up_after_the_end_seconds));
        }

        toml.get_required_except("recorder_backlog.enabled", config.recorder_backlog_enabled);
        if (config.recorder_backlog_enabled) {
            toml.get_required_except("recorder_backlog.alarm_after", config.recorder_backlog_alarm_after);
            if (config.recorder_backlog_alarm_after < std::chrono::seconds(1)) {
                throw pubsub_itc_fw::ConfigurationException(
                    "MatchingEnginePublisherConfigurationLoader: recorder_backlog.alarm_after must be at least one second, because the backlog is "
                    "measured once a second; got " +
                    std::to_string(config.recorder_backlog_alarm_after.count()) + " ms");
            }
            toml.get_required_except("recorder_backlog.end_of_day_wait", config.recorder_end_of_day_wait);
            if (config.recorder_end_of_day_wait <= std::chrono::milliseconds::zero()) {
                throw pubsub_itc_fw::ConfigurationException(
                    "MatchingEnginePublisherConfigurationLoader: recorder_backlog.end_of_day_wait must be more than nothing, because the "
                    "recorder needs some time to finish the day; got " +
                    std::to_string(config.recorder_end_of_day_wait.count()) + " ms");
            }
            toml.get_required_except("recorder_backlog.replay_execution_reports_per_second", config.replay_execution_reports_per_second);
            if (config.replay_execution_reports_per_second < 0) {
                throw pubsub_itc_fw::ConfigurationException(
                    "MatchingEnginePublisherConfigurationLoader: recorder_backlog.replay_execution_reports_per_second must not be negative; got " +
                    std::to_string(config.replay_execution_reports_per_second));
            }
        } else {
            toml.declare_each_present_on_purpose(
                {"recorder_backlog.alarm_after", "recorder_backlog.end_of_day_wait", "recorder_backlog.replay_execution_reports_per_second"},
                "recorder_backlog.enabled is false");
        }

        toml.get_required_except("ha.enabled", config.ha_enabled);
        toml.get_required_except("ha.instance_id", config.instance_id);
        toml.get_required_except("ha.role", config.ha_role);
        if (config.ha_role != "primary" && config.ha_role != "secondary") {
            throw pubsub_itc_fw::ConfigurationException("MatchingEnginePublisherConfigurationLoader: ha.role must be 'primary' or 'secondary', got '" +
                                                        config.ha_role + "'");
        }

        if (config.ha_enabled) {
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

            toml.get_required_except("ha.peer_listen_host", config.peer_listen_host);
            toml.get_required_except("ha.peer_host", config.peer_host);

            int32_t peer_listen_port = 0;
            int32_t peer_port = 0;
            toml.get_required_except("ha.peer_listen_port", peer_listen_port);
            toml.get_required_except("ha.peer_port", peer_port);
            validate_port(peer_listen_port, "ha.peer_listen_port");
            validate_port(peer_port, "ha.peer_port");
            config.peer_listen_port = static_cast<uint16_t>(peer_listen_port);
            config.peer_port = static_cast<uint16_t>(peer_port);
            config.lease = pubsub_itc_fw::LeaseTiming::load(toml, "MatchingEnginePublisherConfigurationLoader");
        } else {
            toml.declare_each_present_on_purpose({"ha.arbiter_primary_host", "ha.arbiter_primary_port", "ha.arbiter_secondary_host",
                                                  "ha.arbiter_secondary_port", "ha.peer_listen_host", "ha.peer_listen_port", "ha.peer_host", "ha.peer_port",
                                                  "lease"},
                                                 "ha.enabled is false");
        }

        std::string applog_level_str;
        std::string syslog_level_str;
        toml.get_required_except("logging.applog_level", applog_level_str);
        toml.get_required_except("logging.syslog_level", syslog_level_str);
        if (!pubsub_itc_fw::FwLogLevel::from_string(applog_level_str, config.applog_level)) {
            throw pubsub_itc_fw::ConfigurationException("MatchingEnginePublisherConfigurationLoader: logging.applog_level '" + applog_level_str +
                                                        "' unrecognised");
        }
        if (!pubsub_itc_fw::FwLogLevel::from_string(syslog_level_str, config.syslog_level)) {
            throw pubsub_itc_fw::ConfigurationException("MatchingEnginePublisherConfigurationLoader: logging.syslog_level '" + syslog_level_str +
                                                        "' unrecognised");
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
        // Read whether or not the component is pinned: serving measurements has nothing to do with pinning.
        config.metrics_configuration = pubsub_itc_fw::MetricsConfigurationLoader::load(toml);
        toml.get_required_except("reactor.connect_retry_warning_interval", config.connect_retry_warning_interval);

        toml.get_required_except("event_queue_pool.objects_per_slab", config.event_queue_pool_objects_per_slab);
        toml.get_required_except("event_queue_pool.initial_slabs", config.event_queue_pool_initial_slabs);
        toml.get_required_except("command_queue_pool.objects_per_slab", config.command_queue_pool_objects_per_slab);
        toml.get_required_except("command_queue_pool.initial_slabs", config.command_queue_pool_initial_slabs);

        config.test_events = pubsub_itc_fw::TestEventsConfigurationLoader::load(toml);

    } catch (const pubsub_itc_fw::ConfigurationException&) {
        throw;
    }

    // Last, once everything that reads the configuration has done so.
    config.settings_not_used = toml.refuse_unread_keys("MatchingEnginePublisherConfigurationLoader");
    return config;
}

} // namespaces

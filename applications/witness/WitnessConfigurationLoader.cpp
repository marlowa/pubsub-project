// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include "WitnessConfigurationLoader.hpp"
#include "WitnessConfiguration.hpp"

#include <cstdint>
#include <string>

#include <pubsub_itc_fw/ConfigurationException.hpp>
#include <pubsub_itc_fw/FwLogLevel.hpp>
#include <pubsub_itc_fw/LeaseTiming.hpp>
#include <pubsub_itc_fw/MetricsConfigurationLoader.hpp>
#include <pubsub_itc_fw/TomlConfiguration.hpp>
#include <pubsub_itc_fw/VotingPair.hpp>

namespace witness {

WitnessConfiguration WitnessConfigurationLoader::load(const std::string& file_path) {
    pubsub_itc_fw::TomlConfiguration toml;

    auto [ok, error] = toml.load_file(file_path);
    if (!ok) {
        throw pubsub_itc_fw::ConfigurationException("WitnessConfigurationLoader: failed to load '" + file_path + "': " + error);
    }

    return load(toml);
}

WitnessConfiguration WitnessConfigurationLoader::load(const pubsub_itc_fw::TomlConfiguration& toml) {
    WitnessConfiguration config;

    try {
        toml.get_required_except("ha.enabled", config.ha_enabled);
        config.lease = pubsub_itc_fw::LeaseTiming::load(toml, "WitnessConfigurationLoader");
        config.voting_pair = pubsub_itc_fw::load_voting_pair(toml, "voting_pair", "WitnessConfigurationLoader");
        toml.get_required_except("network.listen_host", config.listen_host);

        int32_t listen_port = 0;
        toml.get_required_except("network.listen_port", listen_port);

        if (listen_port < 1 || listen_port > 65'535) {
            throw pubsub_itc_fw::ConfigurationException("WitnessConfigurationLoader: network.listen_port must be in range [1, 65535], got " +
                                                        std::to_string(listen_port));
        }
        config.listen_port = static_cast<uint16_t>(listen_port);

        std::string applog_level_str;
        std::string syslog_level_str;
        toml.get_required_except("logging.applog_level", applog_level_str);
        toml.get_required_except("logging.syslog_level", syslog_level_str);

        if (!pubsub_itc_fw::FwLogLevel::from_string(applog_level_str, config.applog_level)) {
            throw pubsub_itc_fw::ConfigurationException("WitnessConfigurationLoader: logging.applog_level '" + applog_level_str +
                                                        "' is not a recognised log level");
        }
        if (!pubsub_itc_fw::FwLogLevel::from_string(syslog_level_str, config.syslog_level)) {
            throw pubsub_itc_fw::ConfigurationException("WitnessConfigurationLoader: logging.syslog_level '" + syslog_level_str +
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
        // Read whether or not the component is pinned: serving measurements has nothing to do with pinning.
        config.metrics_configuration = pubsub_itc_fw::MetricsConfigurationLoader::load(toml);
        toml.get_required_except("reactor.connect_retry_warning_interval", config.connect_retry_warning_interval);

        toml.get_required_except("event_queue_pool.objects_per_slab", config.event_queue_pool_objects_per_slab);
        toml.get_required_except("event_queue_pool.initial_slabs", config.event_queue_pool_initial_slabs);
        if (config.event_queue_pool_objects_per_slab < 1) {
            throw pubsub_itc_fw::ConfigurationException("WitnessConfigurationLoader: event_queue_pool.objects_per_slab must be >= 1, got " +
                                                        std::to_string(config.event_queue_pool_objects_per_slab));
        }
        if (config.event_queue_pool_initial_slabs < 1) {
            throw pubsub_itc_fw::ConfigurationException("WitnessConfigurationLoader: event_queue_pool.initial_slabs must be >= 1, got " +
                                                        std::to_string(config.event_queue_pool_initial_slabs));
        }

        toml.get_required_except("command_queue_pool.objects_per_slab", config.command_queue_pool_objects_per_slab);
        toml.get_required_except("command_queue_pool.initial_slabs", config.command_queue_pool_initial_slabs);
        if (config.command_queue_pool_objects_per_slab < 1) {
            throw pubsub_itc_fw::ConfigurationException("WitnessConfigurationLoader: command_queue_pool.objects_per_slab must be >= 1, got " +
                                                        std::to_string(config.command_queue_pool_objects_per_slab));
        }
        if (config.command_queue_pool_initial_slabs < 1) {
            throw pubsub_itc_fw::ConfigurationException("WitnessConfigurationLoader: command_queue_pool.initial_slabs must be >= 1, got " +
                                                        std::to_string(config.command_queue_pool_initial_slabs));
        }

        config.technical_events = pubsub_itc_fw::TechnicalEventsSubscription::load(toml, "WitnessConfigurationLoader");
        toml.get_required_except("end_of_day.last_state_file", config.last_state_file);

    } catch (const pubsub_itc_fw::ConfigurationException&) {
        throw;
    }

    // Last, once everything that reads the configuration has done so.
    config.settings_not_used = toml.refuse_unread_keys("WitnessConfigurationLoader");
    return config;
}

} // namespaces

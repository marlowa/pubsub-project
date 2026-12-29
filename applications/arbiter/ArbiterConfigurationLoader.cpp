// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include "ArbiterConfigurationLoader.hpp"
#include "ArbiterConfiguration.hpp"

#include <cstddef>
#include <cstdint>
#include <string>

#include <pubsub_itc_fw/ConfigurationException.hpp>
#include <pubsub_itc_fw/FwLogLevel.hpp>
#include <pubsub_itc_fw/LeaseTiming.hpp>
#include <pubsub_itc_fw/MetricsConfigurationLoader.hpp>
#include <pubsub_itc_fw/TestEventsConfiguration.hpp>
#include <pubsub_itc_fw/TomlConfiguration.hpp>
#include <pubsub_itc_fw/VotingPair.hpp>

namespace arbiter {

ArbiterConfiguration ArbiterConfigurationLoader::load(const std::string& file_path) {
    pubsub_itc_fw::TomlConfiguration toml;

    auto [ok, error] = toml.load_file(file_path);
    if (!ok) {
        throw pubsub_itc_fw::ConfigurationException("ArbiterConfigurationLoader: failed to load '" + file_path + "': " + error);
    }

    return load(toml);
}

ArbiterConfiguration ArbiterConfigurationLoader::load(const pubsub_itc_fw::TomlConfiguration& toml) {
    ArbiterConfiguration config;

    try {
        auto validate_port = [&](int32_t port, const std::string& name) {
            if (port < 1 || port > 65'535) {
                throw pubsub_itc_fw::ConfigurationException("ArbiterConfigurationLoader: " + name + " must be in range [1, 65535], got " +
                                                            std::to_string(port));
            }
        };

        toml.get_required_except("network.listen_host", config.listen_host);
        int32_t listen_port = 0;
        toml.get_required_except("network.listen_port", listen_port);
        validate_port(listen_port, "network.listen_port");
        config.listen_port = static_cast<uint16_t>(listen_port);

        toml.get_required_except("ha.enabled", config.ha_enabled);
        toml.get_required_except("ha.instance_id", config.instance_id);

        toml.get_required_except("peer.instance_id", config.peer_instance_id);
        if (config.peer_instance_id <= 0) {
            throw pubsub_itc_fw::ConfigurationException("ArbiterConfigurationLoader: peer.instance_id must be positive");
        }
        if (config.peer_instance_id == config.instance_id) {
            throw pubsub_itc_fw::ConfigurationException("ArbiterConfigurationLoader: peer.instance_id must differ from ha.instance_id, both are " +
                                                        std::to_string(config.instance_id));
        }

        toml.get_required_except("peer.listen_host", config.peer_listen_host);
        int32_t peer_listen_port = 0;
        toml.get_required_except("peer.listen_port", peer_listen_port);
        validate_port(peer_listen_port, "peer.listen_port");
        config.peer_listen_port = static_cast<uint16_t>(peer_listen_port);

        toml.get_required_except("peer.host", config.peer_host);
        int32_t peer_port = 0;
        toml.get_required_except("peer.port", peer_port);
        validate_port(peer_port, "peer.port");
        config.peer_port = static_cast<uint16_t>(peer_port);

        toml.get_required_except("witness.host", config.witness_host);
        int32_t witness_port = 0;
        toml.get_required_except("witness.port", witness_port);
        validate_port(witness_port, "witness.port");
        config.witness_port = static_cast<uint16_t>(witness_port);

        const size_t pair_count = toml.array_size("voting_pair");
        if (pair_count == 0) {
            throw pubsub_itc_fw::ConfigurationException("ArbiterConfigurationLoader: no [[voting_pair]] is configured, so this arbiter would vote in no pair");
        }
        for (size_t i = 0; i < pair_count; ++i) {
            config.voting_pairs.push_back(pubsub_itc_fw::load_voting_pair(toml, "voting_pair[" + std::to_string(i) + "]", "ArbiterConfigurationLoader"));
        }
        pubsub_itc_fw::refuse_repeated_voting_pairs(config.voting_pairs, "ArbiterConfigurationLoader");
        config.own_pair = pubsub_itc_fw::load_voting_pair(toml, "own_pair", "ArbiterConfigurationLoader");
        for (const pubsub_itc_fw::VotingPair& pair : config.voting_pairs) {
            if (pair.pair_id == config.own_pair.pair_id || pair.name == config.own_pair.name) {
                throw pubsub_itc_fw::ConfigurationException("ArbiterConfigurationLoader: [own_pair] '" + config.own_pair.name +
                                                            "' is also listed in [[voting_pair]]; the arbiters' own pair is decided by the arbiters "
                                                            "and the witness, not voted in by the arbiter pool");
            }
        }

        config.lease = pubsub_itc_fw::LeaseTiming::load(toml, "ArbiterConfigurationLoader");
        toml.get_required_except("lease.promise_file", config.lease_promise_file);

        std::string applog_level_str;
        std::string syslog_level_str;
        toml.get_required_except("logging.applog_level", applog_level_str);
        toml.get_required_except("logging.syslog_level", syslog_level_str);
        if (!pubsub_itc_fw::FwLogLevel::from_string(applog_level_str, config.applog_level)) {
            throw pubsub_itc_fw::ConfigurationException("ArbiterConfigurationLoader: logging.applog_level '" + applog_level_str +
                                                        "' is not a recognised log level");
        }
        if (!pubsub_itc_fw::FwLogLevel::from_string(syslog_level_str, config.syslog_level)) {
            throw pubsub_itc_fw::ConfigurationException("ArbiterConfigurationLoader: logging.syslog_level '" + syslog_level_str +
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
        config.test_events = pubsub_itc_fw::TestEventsConfigurationLoader::load(toml);
        toml.get_required_except("reactor.connect_retry_warning_interval", config.connect_retry_warning_interval);

        toml.get_required_except("event_queue_pool.objects_per_slab", config.event_queue_pool_objects_per_slab);
        toml.get_required_except("event_queue_pool.initial_slabs", config.event_queue_pool_initial_slabs);
        if (config.event_queue_pool_objects_per_slab < 1) {
            throw pubsub_itc_fw::ConfigurationException("ArbiterConfigurationLoader: event_queue_pool.objects_per_slab must be >= 1");
        }
        if (config.event_queue_pool_initial_slabs < 1) {
            throw pubsub_itc_fw::ConfigurationException("ArbiterConfigurationLoader: event_queue_pool.initial_slabs must be >= 1");
        }

        toml.get_required_except("command_queue_pool.objects_per_slab", config.command_queue_pool_objects_per_slab);
        toml.get_required_except("command_queue_pool.initial_slabs", config.command_queue_pool_initial_slabs);
        if (config.command_queue_pool_objects_per_slab < 1) {
            throw pubsub_itc_fw::ConfigurationException("ArbiterConfigurationLoader: command_queue_pool.objects_per_slab must be >= 1");
        }
        if (config.command_queue_pool_initial_slabs < 1) {
            throw pubsub_itc_fw::ConfigurationException("ArbiterConfigurationLoader: command_queue_pool.initial_slabs must be >= 1");
        }

        config.technical_events = pubsub_itc_fw::TechnicalEventsSubscription::load(toml, "ArbiterConfigurationLoader");
        toml.get_required_except("end_of_day.last_state_file", config.last_state_file);

    } catch (const pubsub_itc_fw::ConfigurationException&) {
        throw;
    }

    // Last, once everything that reads the configuration has done so.
    config.settings_not_used = toml.refuse_unread_keys("ArbiterConfigurationLoader");
    return config;
}

} // namespaces

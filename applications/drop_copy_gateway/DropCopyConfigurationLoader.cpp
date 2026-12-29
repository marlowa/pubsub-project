// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include "DropCopyConfigurationLoader.hpp"
#include "DropCopyConfiguration.hpp"

#include <cstddef>
#include <cstdint>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include <fmt/format.h>

#include <pubsub_itc_fw/ConfigurationException.hpp>
#include <pubsub_itc_fw/FwLogLevel.hpp>
#include <pubsub_itc_fw/MetricsConfigurationLoader.hpp>
#include <pubsub_itc_fw/TomlConfiguration.hpp>

namespace drop_copy_gateway {

namespace {

constexpr const char* loader_name = "DropCopyConfigurationLoader";

[[noreturn]] void refuse(const std::string& problem) {
    throw pubsub_itc_fw::ConfigurationException(fmt::format("{}: {}", loader_name, problem));
}

uint16_t port_from(const pubsub_itc_fw::TomlConfiguration& toml, const std::string& key) {
    int32_t port = 0;
    toml.get_required_except(key, port);
    if (port < 1 || port > 65'535) {
        refuse(fmt::format("{} must be in range [1, 65535], got {}", key, port));
    }
    return static_cast<uint16_t>(port);
}

pubsub_itc_fw::FwLogLevel log_level_from(const pubsub_itc_fw::TomlConfiguration& toml, const std::string& key) {
    std::string text;
    toml.get_required_except(key, text);
    pubsub_itc_fw::FwLogLevel level{pubsub_itc_fw::FwLogLevel::Info};
    if (!pubsub_itc_fw::FwLogLevel::from_string(text, level)) {
        refuse(fmt::format("{} '{}' unrecognised", key, text));
    }
    return level;
}

std::vector<std::string> required_list(const pubsub_itc_fw::TomlConfiguration& toml, const std::string& key) {
    std::vector<std::string> values;
    toml.get_required_except(key, values);
    return values;
}

// Reads each [[session]]: its comp id, and the firms and comp ids whose reports it receives.
std::vector<DropCopySessionConfiguration> sessions_from(const pubsub_itc_fw::TomlConfiguration& toml) {
    std::vector<DropCopySessionConfiguration> sessions;
    std::set<std::string> comp_ids_seen;
    const size_t entries = toml.required_array_size("session");
    for (size_t entry = 0; entry < entries; ++entry) {
        DropCopySessionConfiguration session;
        toml.get_required_except(fmt::format("session[{}].comp_id", entry), session.comp_id);
        if (session.comp_id.empty()) {
            refuse(fmt::format("session[{}].comp_id is empty", entry));
        }
        if (!comp_ids_seen.insert(session.comp_id).second) {
            refuse(fmt::format("the drop copy session {} is configured twice", session.comp_id));
        }
        session.firms = required_list(toml, fmt::format("session[{}].firms", entry));
        session.comp_ids = required_list(toml, fmt::format("session[{}].comp_ids", entry));
        if (session.firms.empty() && session.comp_ids.empty()) {
            refuse(fmt::format("the drop copy session {} names no firm and no comp id, so it would receive nothing", session.comp_id));
        }
        sessions.push_back(std::move(session));
    }
    return sessions;
}

} // namespaces

DropCopyConfiguration DropCopyConfigurationLoader::load(const std::string& file_path) {
    pubsub_itc_fw::TomlConfiguration toml;
    const auto [ok, error] = toml.load_file(file_path);
    if (!ok) {
        refuse(fmt::format("failed to load '{}': {}", file_path, error));
    }

    DropCopyConfiguration config;

    toml.get_required_except("network.listen_host", config.listen_host);
    config.listen_port = port_from(toml, "network.listen_port");
    toml.get_required_except("network.raw_buffer_capacity", config.raw_buffer_capacity);
    if (config.raw_buffer_capacity <= 0) {
        refuse("network.raw_buffer_capacity must be positive");
    }

    toml.get_required_except("ha.enabled", config.ha_enabled);

    toml.get_required_except("authentication_service.host", config.authentication_service_host);
    config.authentication_service_port = port_from(toml, "authentication_service.port");
    if (config.ha_enabled) {
        toml.get_required_except("authentication_service.secondary_host", config.authentication_service_secondary_host);
        config.authentication_service_secondary_port = port_from(toml, "authentication_service.secondary_port");
    } else {
        toml.declare_each_present_on_purpose(
            {"authentication_service.secondary_host", "authentication_service.secondary_port", "publishers.secondary_host", "publishers.secondary_port"},
            "ha.enabled is false");
    }

    toml.get_required_except("publishers.primary_host", config.publisher_primary_host);
    config.publisher_primary_port = port_from(toml, "publishers.primary_port");
    if (config.ha_enabled) {
        toml.get_required_except("publishers.secondary_host", config.publisher_secondary_host);
        config.publisher_secondary_port = port_from(toml, "publishers.secondary_port");
    }

    toml.get_required_except("fix_session.sender_comp_id", config.sender_comp_id);
    if (config.sender_comp_id.empty()) {
        refuse("fix_session.sender_comp_id is empty");
    }

    toml.get_required_except("timeouts.logon_timeout", config.logon_timeout);
    toml.get_required_except("timeouts.scram_auth_timeout", config.scram_auth_timeout);
    toml.get_required_except("timeouts.authentication_heartbeat_interval", config.authentication_heartbeat_interval);
    if (config.logon_timeout.count() <= 0 || config.scram_auth_timeout.count() <= 0 || config.authentication_heartbeat_interval.count() <= 0) {
        refuse("every value under [timeouts] must be positive");
    }

    toml.get_required_except("numbering.directory", config.numbers_directory);
    toml.get_required_except("scope.firm_file", config.firm_file);
    toml.get_required_except("scope.sessions_file", config.sessions_file);

    // The sessions are written to a file of their own by scripts/deploy.py, from the environment's [[drop_copy_session]]
    // entries. A missing file is refused: a service started without it would accept no session.
    pubsub_itc_fw::TomlConfiguration sessions_toml;
    const auto [sessions_ok, sessions_error] = sessions_toml.load_file(config.sessions_file);
    if (!sessions_ok) {
        refuse(fmt::format("failed to load the file of drop copy sessions '{}': {}", config.sessions_file, sessions_error));
    }
    config.sessions = sessions_from(sessions_toml);
    static_cast<void>(sessions_toml.refuse_unread_keys("DropCopyConfigurationLoader"));

    toml.get_required_except("falling_behind.limit_records", config.falling_behind_limit_records);
    if (config.falling_behind_limit_records <= 0) {
        refuse("falling_behind.limit_records must be positive");
    }

    config.applog_level = log_level_from(toml, "logging.applog_level");
    config.syslog_level = log_level_from(toml, "logging.syslog_level");

    config.metrics_configuration = pubsub_itc_fw::MetricsConfigurationLoader::load(toml);

    toml.get_required_except("reactor.cpu_pinning_enabled", config.cpu_pinning_enabled);
    toml.get_required_except("reactor.cpu_pinning_reserve_cpu0", config.cpu_pinning_reserve_cpu0);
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
    toml.get_required_except("reactor.connect_retry_warning_interval", config.connect_retry_warning_interval);

    toml.get_required_except("event_queue_pool.objects_per_slab", config.event_queue_pool_objects_per_slab);
    toml.get_required_except("event_queue_pool.initial_slabs", config.event_queue_pool_initial_slabs);
    toml.get_required_except("command_queue_pool.objects_per_slab", config.command_queue_pool_objects_per_slab);
    toml.get_required_except("command_queue_pool.initial_slabs", config.command_queue_pool_initial_slabs);

    config.technical_events = pubsub_itc_fw::TechnicalEventsSubscription::load(toml, "DropCopyConfigurationLoader");
    toml.get_required_except("end_of_day.last_state_file", config.last_state_file);

    // Last, once everything that reads the configuration has done so.
    config.settings_not_used = toml.refuse_unread_keys("DropCopyConfigurationLoader");
    return config;
}

} // namespaces

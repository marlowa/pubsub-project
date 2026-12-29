// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include "OrderActivityRecorderConfigurationLoader.hpp"
#include "OrderActivityRecorderConfiguration.hpp"

#include <chrono>
#include <cstdint>
#include <string>
#include <vector>

#include <fmt/format.h>

#include <external_messaging/DeclaredTopic.hpp>
#include <external_messaging/ExternalMessagingConfigurationLoader.hpp>
#include <external_messaging/ProgramTopic.hpp>
#include <pubsub_itc_fw/ConfigurationException.hpp>
#include <pubsub_itc_fw/FwLogLevel.hpp>
#include <pubsub_itc_fw/LeaseTiming.hpp>
#include <pubsub_itc_fw/MetricsConfigurationLoader.hpp>
#include <pubsub_itc_fw/TestEventsConfiguration.hpp>
#include <pubsub_itc_fw/TomlConfiguration.hpp>

#include <order_events.hpp>

#include "GatewayMetrics.hpp"

namespace order_activity_recorder {

namespace {

constexpr const char* loader_name = "OrderActivityRecorderConfigurationLoader";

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

void load_high_availability(const pubsub_itc_fw::TomlConfiguration& toml, OrderActivityRecorderConfiguration& config) {
    toml.get_required_except("ha.enabled", config.ha_enabled);
    toml.get_required_except("ha.instance_id", config.instance_id);
    if (config.instance_id != 1 && config.instance_id != 2) {
        refuse(fmt::format("ha.instance_id must be 1 or 2, got {}", config.instance_id));
    }
    toml.get_required_except("ha.role", config.ha_role);
    if (config.ha_role != "primary" && config.ha_role != "secondary") {
        refuse(fmt::format("ha.role must be 'primary' or 'secondary', got '{}'", config.ha_role));
    }
    if (!config.ha_enabled) {
        toml.declare_each_present_on_purpose({"ha.arbiter_primary_host", "ha.arbiter_primary_port", "ha.arbiter_secondary_host", "ha.arbiter_secondary_port",
                                              "ha.peer_listen_host", "ha.peer_listen_port", "ha.peer_host", "ha.peer_port", "lease",
                                              "publishers.secondary_host", "publishers.secondary_port"},
                                             "ha.enabled is false");
        return;
    }
    toml.get_required_except("ha.arbiter_primary_host", config.arbiter_primary_host);
    config.arbiter_primary_port = port_from(toml, "ha.arbiter_primary_port");
    toml.get_required_except("ha.arbiter_secondary_host", config.arbiter_secondary_host);
    config.arbiter_secondary_port = port_from(toml, "ha.arbiter_secondary_port");
    toml.get_required_except("ha.peer_listen_host", config.peer_listen_host);
    config.peer_listen_port = port_from(toml, "ha.peer_listen_port");
    toml.get_required_except("ha.peer_host", config.peer_host);
    config.peer_port = port_from(toml, "ha.peer_port");
    config.lease = pubsub_itc_fw::LeaseTiming::load(toml, loader_name);
}

} // namespaces

std::vector<external_messaging::ProgramTopic> OrderActivityRecorderConfigurationLoader::published_topics() {
    return {{external_messaging::DeclaredTopic(order_events::ExternalTopic::order_events), order_events::OrderEvent::schema_name,
             order_events::OrderEvent::schema_version, order_events::OrderEvent::avro_schema}};
}

OrderActivityRecorderConfiguration OrderActivityRecorderConfigurationLoader::load(const std::string& file_path) {
    pubsub_itc_fw::TomlConfiguration toml;
    const auto [ok, error] = toml.load_file(file_path);
    if (!ok) {
        refuse(fmt::format("failed to load '{}': {}", file_path, error));
    }

    OrderActivityRecorderConfiguration config;

    load_high_availability(toml, config);
    config.test_events = pubsub_itc_fw::TestEventsConfigurationLoader::load(toml);

    toml.get_required_except("publishers.primary_host", config.publisher_primary_host);
    config.publisher_primary_port = port_from(toml, "publishers.primary_port");
    if (config.ha_enabled) {
        toml.get_required_except("publishers.secondary_host", config.publisher_secondary_host);
        config.publisher_secondary_port = port_from(toml, "publishers.secondary_port");
    }

    config.technical_events = pubsub_itc_fw::TechnicalEventsSubscription::load(toml, loader_name);
    if (config.technical_events.publisher_services().empty()) {
        refuse("[technical_events] names no publisher, so the trading day could never be learnt and nothing would be published");
    }

    config.external_messaging = external_messaging::ExternalMessagingConfigurationLoader::load(toml, published_topics(), {});

    config.applog_level = log_level_from(toml, "logging.applog_level");
    config.syslog_level = log_level_from(toml, "logging.syslog_level");

    config.metrics_configuration = pubsub_itc_fw::MetricsConfigurationLoader::load(toml);
    // Only when metrics are on, as for the gateways: a disabled endpoint registers nothing, and requiring the bounds then would mean
    // filling in a value that is never read.
    if (config.metrics_configuration.enabled) {
        config.event_confirmation_buckets = gateway_metrics::detail::load_bucket_bounds(toml, "metrics.event_confirmation_buckets");
    } else {
        toml.declare_present_on_purpose("metrics.event_confirmation_buckets", "metrics.enabled is false");
    }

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
    toml.get_required_except("end_of_day.wait", config.end_of_day_wait);
    if (config.end_of_day_wait <= std::chrono::milliseconds::zero()) {
        refuse(fmt::format("end_of_day.wait must be more than nothing, because the external messaging system needs some time to confirm the last "
                           "events of the day, got {} ms",
                           config.end_of_day_wait.count()));
    }

    toml.get_required_except("event_queue_pool.objects_per_slab", config.event_queue_pool_objects_per_slab);
    toml.get_required_except("event_queue_pool.initial_slabs", config.event_queue_pool_initial_slabs);
    toml.get_required_except("command_queue_pool.objects_per_slab", config.command_queue_pool_objects_per_slab);
    toml.get_required_except("command_queue_pool.initial_slabs", config.command_queue_pool_initial_slabs);

    // Last, once everything that reads the configuration has done so.
    config.settings_not_used = toml.refuse_unread_keys("OrderActivityRecorderConfigurationLoader");
    return config;
}

} // namespaces

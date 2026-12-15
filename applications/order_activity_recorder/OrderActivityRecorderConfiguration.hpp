#pragma once

// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <chrono>
#include <cstdint>
#include <string>

#include <external_messaging/ExternalMessagingConfiguration.hpp>
#include <pubsub_itc_fw/FwLogLevel.hpp>
#include <pubsub_itc_fw/MetricsConfiguration.hpp>
#include <pubsub_itc_fw/TechnicalEventsSubscription.hpp>

namespace order_activity_recorder {

/// Everything the order activity recorder reads from its configuration file.
struct OrderActivityRecorderConfiguration {
    // [publishers]: the execution_reports topic of each matching engine publisher.
    std::string publisher_primary_host;
    uint16_t publisher_primary_port{0};
    std::string publisher_secondary_host;
    uint16_t publisher_secondary_port{0};

    // [ha]
    /// Whether the secondary publisher runs.
    bool ha_enabled{false};

    /// [technical_events]: the technical_events topic of each publisher, from which the trading day is learnt.
    pubsub_itc_fw::TechnicalEventsSubscription technical_events;

    /// [external_messaging]. It always has a producer, because the recorder publishes.
    external_messaging::ExternalMessagingConfiguration external_messaging;

    // [logging]
    pubsub_itc_fw::FwLogLevel applog_level{pubsub_itc_fw::FwLogLevel::Info};
    pubsub_itc_fw::FwLogLevel syslog_level{pubsub_itc_fw::FwLogLevel::Critical};

    // [metrics]
    pubsub_itc_fw::MetricsConfiguration metrics_configuration;

    // [reactor]
    bool cpu_pinning_enabled{false};
    bool cpu_pinning_reserve_cpu0{false};
    std::string cpu_registry_shm_path;
    std::string cpu_registry_lock_file;
    std::string cpu_layout_file;
    std::string cpu_layout_component;
    std::chrono::milliseconds connect_retry_warning_interval{std::chrono::minutes(15)};

    // [event_queue_pool] and [command_queue_pool]
    int32_t event_queue_pool_objects_per_slab{1024};
    int32_t event_queue_pool_initial_slabs{1};
    int32_t command_queue_pool_objects_per_slab{1024};
    int32_t command_queue_pool_initial_slabs{1};
};

} // namespaces

#pragma once

// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <chrono>
#include <cstdint>
#include <string>
#include <vector>

#include <external_messaging/ExternalMessagingConfiguration.hpp>
#include <pubsub_itc_fw/FwLogLevel.hpp>
#include <pubsub_itc_fw/LeaseTiming.hpp>
#include <pubsub_itc_fw/MetricsConfiguration.hpp>
#include <pubsub_itc_fw/TechnicalEventsSubscription.hpp>
#include <pubsub_itc_fw/TestEventsConfiguration.hpp>

namespace order_activity_recorder {

/// Everything the order activity recorder reads from its configuration file.
struct OrderActivityRecorderConfiguration {
    // [publishers]: the execution_reports topic of each matching engine publisher.
    std::string publisher_primary_host;
    uint16_t publisher_primary_port{0};
    std::string publisher_secondary_host;
    uint16_t publisher_secondary_port{0};

    /// Whether it was started with --replay, to publish a trading day that has ended again, to the topic named with the prefix given
    /// after --replay, which is put in front of [external_messaging.kafka] topic_prefix (docs/pubsub/oar_external_stream.md, section
    /// 13.8). A replaying recorder runs alone, and a later trading day already on its topic does not stop it.
    bool replay{false};
    // [ha]
    /// Whether the venue runs two instances of each component, this one included.
    bool ha_enabled{false};
    /// 1 for the primary and 2 for the secondary.
    int32_t instance_id{1};
    /// "primary" or "secondary". With high availability off, a secondary refuses to start.
    std::string ha_role{"primary"};

    // The rest of [ha], and [lease], are read only when high availability is on.
    std::string arbiter_primary_host;
    uint16_t arbiter_primary_port{0};
    std::string arbiter_secondary_host;
    uint16_t arbiter_secondary_port{0};
    /// Where this instance listens for the other one.
    std::string peer_listen_host;
    uint16_t peer_listen_port{0};
    /// Where the other instance listens for this one.
    std::string peer_host;
    uint16_t peer_port{0};
    /// [lease]. Every voter must use the same values.
    pubsub_itc_fw::LeaseTiming lease{};

    /// [test_events], which only a test gives the recorder (docs/availability/test_events.md).
    pubsub_itc_fw::TestEventsConfiguration test_events;

    /// [technical_events]: the technical_events topic of each publisher, from which the trading day is learnt.
    pubsub_itc_fw::TechnicalEventsSubscription technical_events;

    /// [end_of_day] wait: how long the leading instance goes on after the end-of-day end, for the external messaging system to
    /// confirm every event of the day, before it reports the day's external record incomplete and stops
    /// (docs/pubsub/oar_external_stream.md, section 13.6).
    std::chrono::milliseconds end_of_day_wait{std::chrono::seconds(60)};

    /// [external_messaging]. It always has a producer, because the recorder publishes.
    external_messaging::ExternalMessagingConfiguration external_messaging;

    // [logging]
    pubsub_itc_fw::FwLogLevel applog_level{pubsub_itc_fw::FwLogLevel::Info};
    pubsub_itc_fw::FwLogLevel syslog_level{pubsub_itc_fw::FwLogLevel::Critical};

    // [metrics]
    pubsub_itc_fw::MetricsConfiguration metrics_configuration;
    // The upper bounds, in nanoseconds, of the buckets of the histogram of how long each event waited to be confirmed. Read only
    // when metrics are on.
    std::vector<double> event_confirmation_buckets;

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

    /// Settings in the file that have no effect as the rest of it stands, each with the reason, for the component to log.
    std::vector<std::string> settings_not_used;
};

} // namespaces

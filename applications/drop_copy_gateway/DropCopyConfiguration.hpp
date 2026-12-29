#pragma once

// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <chrono>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include <pubsub_itc_fw/FwLogLevel.hpp>
#include <pubsub_itc_fw/MetricsConfiguration.hpp>
#include <pubsub_itc_fw/TechnicalEventsSubscription.hpp>
#include <pubsub_itc_fw/WallClock.hpp>

namespace drop_copy_gateway {

/**
 * @brief One drop copy session: the comp id it logs on with, and which comp ids' reports it receives.
 *
 * It receives the reports of every comp id of each firm in @ref firms, and of each comp id in @ref comp_ids
 * (docs/venue/drop_copy.md, section 6.1). At least one of the two lists is not empty.
 */
struct DropCopySessionConfiguration {
    /// The comp id the drop copy client logs on with, and the TargetCompID of every message the service sends it.
    std::string comp_id;
    /// Firms whose every comp id's reports the session receives, as the firm file names them.
    std::vector<std::string> firms;
    /// Comp ids whose reports the session receives, whatever their firm.
    std::vector<std::string> comp_ids;
};

/**
 * @brief Everything the drop copy service reads from its configuration file, and the trading day it is started for.
 */
struct DropCopyConfiguration {
    // [network]: where drop copy clients connect.
    std::string listen_host;
    uint16_t listen_port{0};
    /// Bytes of receive buffer for each client connection.
    int64_t raw_buffer_capacity{1'048'576};

    // [authentication_service]
    std::string authentication_service_host;
    uint16_t authentication_service_port{0};
    std::string authentication_service_secondary_host;
    uint16_t authentication_service_secondary_port{0};
    /// Whether the secondary authentication service and the secondary publisher run.
    bool ha_enabled{false};

    // [publishers]: the execution_reports topic of each matching engine publisher.
    std::string publisher_primary_host;
    uint16_t publisher_primary_port{0};
    std::string publisher_secondary_host;
    uint16_t publisher_secondary_port{0};
    /// The topic the reports are read from.
    std::string topic_name{"execution_reports"};

    // [fix_session]
    /// The SenderCompID of every message the service sends.
    std::string sender_comp_id;

    // [timeouts]
    /// How long a client has, after it connects, to send its Logon.
    std::chrono::seconds logon_timeout{30};
    /// How long the authentication service has to answer a logon.
    std::chrono::seconds scram_auth_timeout{10};
    /// How often a heartbeat is sent to each authentication service.
    std::chrono::milliseconds authentication_heartbeat_interval{30'000};

    // [numbering]
    /// The directory of the files of numbers, one for each session and trading day (docs/venue/drop_copy.md, section 4.2).
    std::string numbers_directory;

    // [scope]
    /// The file db/export_credentials.py writes with --firm-shares-file, which names each comp id's firm.
    std::string firm_file;
    /// The file db/export_credentials.py writes with --drop-copy-sessions-file, which holds a [[session]] table for each
    /// enabled drop copy session in the database.
    std::string sessions_file;

    /// The sessions, read from sessions_file.
    std::vector<DropCopySessionConfiguration> sessions;

    // [falling_behind]
    /// How many records of the publisher's WAL a logged-on session may be behind before the service writes a Warning
    /// naming it; it writes an Info record when the session is back at or under the limit (docs/venue/drop_copy.md,
    /// section 7).
    int64_t falling_behind_limit_records{0};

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

    /// The trading day the service was started for, from its command line, as the number yyyymmdd.
    int32_t trading_day{0};

    /// Where the matching engine publishers serve the technical_events topic, from which the service learns of the end of
    /// the trading day (docs/venue/start_and_end_of_day.md, section 4.4). From `[technical_events]`.
    pubsub_itc_fw::TechnicalEventsSubscription technical_events;
    /// The file of this instance's last trading state, which outlives the day. It records the end of the day once seen, and
    /// is read first at start-up, so that a service started again after the end exits at once. From `[end_of_day]
    /// last_state_file`.
    std::string last_state_file;

    /// The clock the SendingTime of each message is taken from.
    std::shared_ptr<pubsub_itc_fw::WallClock> wall_clock{std::make_shared<pubsub_itc_fw::SystemWallClock>()};

    /// Settings in the file that have no effect as the rest of it stands, each with the reason, for the component to log.
    std::vector<std::string> settings_not_used;
};

} // namespaces

#pragma once

// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <chrono>
#include <cstdint>
#include <string>
#include <vector>

#include <pubsub_itc_fw/FwLogLevel.hpp>
#include <pubsub_itc_fw/LeaseTiming.hpp>
#include <pubsub_itc_fw/MetricsConfiguration.hpp>
#include <pubsub_itc_fw/TestEventsConfiguration.hpp>

namespace matching_engine_publisher {

/**
 * @brief Configuration for the Matching Engine Publisher (MEP).
 *
 * MEP sits between the sequencer (source of truth) and downstream topic
 * subscribers. It follows the sequencer's WAL as an external subscriber,
 * writes a local WAL, and fans records out to connected topic subscribers
 * via the topic pub/sub protocol.
 *
 * Three topics are served:
 *   "orders"             -- pdu_id 1000 (NOS) and 1001 (OCR)
 *   "execution_reports"  -- pdu_id 1002 (ER)
 *   "technical_events"   -- pdu_id 153 (TechnicalEvent): the phase, the trading day, and whether trading is halted
 *
 * HA: primary/secondary pair managed by the arbiter pool.
 * Only the leader publishes topic records; the secondary replies with
 * TopicNotLeader to any TopicSubscribeRequest.
 */
struct MatchingEnginePublisherConfiguration {

    // Network -- listen address used for all inbound listeners

    std::string listen_host{"127.0.0.1"};

    // Sequencer WAL follower connections
    //   MEP connects outbound to both sequencer instances and keeps
    //   both connections warm. Only the sequencer leader sends records.

    std::string sequencer_wal_host{"127.0.0.1"};
    uint16_t sequencer_wal_port{7030};

    std::string sequencer_wal_secondary_host{"127.0.0.1"};
    uint16_t sequencer_wal_secondary_port{7031};

    // Topic inbound listeners

    uint16_t orders_listen_port{7040};
    uint16_t execution_report_listen_port{7041};
    /// The listener for the "technical_events" topic. `[topics.technical_events] listen_port`.
    uint16_t technical_events_listen_port{7046};

    // WAL -- MEP's own write-ahead log

    /// Required in the configuration file; there is no default, because any default would be a
    /// guess at a machine-wide location.
    std::string wal_directory;

    /// The trading day the component was started for, as the number yyyymmdd, given on its command line, not in this file.
    /// Every file it writes during the day records it, and a file from another day is refused at start-up
    /// (docs/venue/start_and_end_of_day.md, section 5).
    int32_t trading_day{0};
    /// Whether it was started with --replay, to publish a trading day that has ended again, from a copy of an archived WAL of
    /// that day; wal_directory is then the copy's directory, given on the command line (docs/pubsub/oar_external_stream.md,
    /// section 13.8). A replaying publisher follows no sequencer, leads at once, and stops once the order activity recorder,
    /// having subscribed, has stopped.
    bool replay{false};
    size_t wal_segment_size{4 * 1024 * 1024};
    /// How many segments the WAL's helper keeps ready ahead of the one being written, from the required
    /// `[wal] segments_kept_ready` (docs/durability/keeping_segments_ready.md).
    size_t wal_segments_kept_ready{4};
    int32_t snapshot_interval_seconds{30};

    // End of day (docs/venue/start_and_end_of_day.md, section 4.4)

    /// The file of this instance's last trading state, which outlives the day; read first at start-up, so that a publisher
    /// finding the end-of-day end of its own day exits at once for the end of day. See pubsub_itc_fw::LastStateFile.
    std::string last_state_file;
    /// How long the publisher stays up after the end-of-day end reaches its copy of the WAL, so that a subscriber that
    /// reconnects in that time still receives the end on the technical_events topic.
    int32_t stay_up_after_the_end_seconds{10};

    // The order activity recorder's backlog (docs/pubsub/oar_external_stream.md, section 13.2)

    /// Whether the environment runs the order activity recorder, from `[recorder_backlog] enabled`. When false, the publisher does
    /// not measure how far behind the recorder is.
    bool recorder_backlog_enabled{false};
    /// How old the oldest execution report that no recorder has acknowledged may become before the publisher reports it at
    /// Critical, from `[recorder_backlog] alarm_after`. Read only when recorder_backlog_enabled is true.
    std::chrono::milliseconds recorder_backlog_alarm_after{std::chrono::minutes(2)};
    /// The order activity recorder's end_of_day_wait, from `[recorder_backlog] end_of_day_wait`: how long the recorder goes on
    /// after the end-of-day end for the external messaging system to confirm every event of the day. The leading publisher stays
    /// up for that long and a margin more, for the recorder to acknowledge the day's last execution report (EndOfDayStop.hpp).
    /// Read only when recorder_backlog_enabled is true.
    std::chrono::milliseconds recorder_end_of_day_wait{std::chrono::minutes(1)};
    /// From `[recorder_backlog] replay_execution_reports_per_second`: in a replay, how many execution reports a second the
    /// publisher gives the recorder, for measuring the recorder at a chosen rate; 0 gives the whole day at once, as fast as the
    /// recorder reads it. Read only when the recorder runs.
    int64_t replay_execution_reports_per_second{0};
    /// In a replay at a rate, the copy of the archived WAL the records are read from; wal_directory is then a new WAL beside
    /// it, which they are written into at that rate, as on a trading day. Empty otherwise. Set from the command line.
    std::string replay_source_directory;

    // HA -- leader-follower via arbiter pool

    bool ha_enabled{false};
    int32_t instance_id{1};
    /// Which instance of its pair this is, "primary" or "secondary", from `[ha] role`, read whether or not high
    /// availability is on: with it off, the secondary refuses to start (R-0163, BUG-0061).
    std::string ha_role{"primary"};

    std::string arbiter_primary_host{"127.0.0.1"};
    uint16_t arbiter_primary_port{7200};

    std::string arbiter_secondary_host{"127.0.0.1"};
    uint16_t arbiter_secondary_port{7201};

    std::string peer_listen_host{"127.0.0.1"};
    uint16_t peer_listen_port{7044};

    std::string peer_host{"127.0.0.1"};
    uint16_t peer_port{7045};

    /**
     * @brief The timings of the leases that decide which publisher leads. Only applies when ha_enabled=true.
     *
     * Expanded from the environment's [shared] section, because every voter and every instance
     * holding a lease must use the same values. See pubsub_itc_fw/LeaseTiming.hpp.
     */
    pubsub_itc_fw::LeaseTiming lease{};

    // Logging

    pubsub_itc_fw::FwLogLevel applog_level{pubsub_itc_fw::FwLogLevel::Info};
    pubsub_itc_fw::FwLogLevel syslog_level{pubsub_itc_fw::FwLogLevel::Critical};

    // Reactor

    bool cpu_pinning_enabled{false};
    bool cpu_pinning_reserve_cpu0{false};
    std::string cpu_registry_shm_path;
    std::string cpu_registry_lock_file;

    /** The machine-wide CPU layout file written by deploy.py, and this
     *  component's key within it (e.g. "sequencer_secondary" -- the instance,
     *  not the binary, since a primary and its secondary are placed separately).
     *  Cores are allocated at deploy time, not negotiated at run time.
     *  Mandatory whenever cpu_pinning_enabled is true. */
    std::string cpu_layout_file;
    std::string cpu_layout_component;
    std::chrono::milliseconds connect_retry_warning_interval{std::chrono::minutes(15)};

    // Event queue pool

    int32_t event_queue_pool_objects_per_slab{1024};
    int32_t event_queue_pool_initial_slabs{1};

    // Command queue pool

    int32_t command_queue_pool_objects_per_slab{1024};
    int32_t command_queue_pool_initial_slabs{1};

    /**
     * @brief This process's Prometheus scrape endpoint; see docs/operations/metrics.md.
     *
     * Copied into ReactorConfiguration, which is where the Reactor reads it from.
     */
    pubsub_itc_fw::MetricsConfiguration metrics_configuration;

    /// Where to send test events, from the optional [test_events] section; see docs/availability/test_events.md.
    pubsub_itc_fw::TestEventsConfiguration test_events;

    /// Settings in the file that have no effect as the rest of it stands, each with the reason, for the component to log.
    std::vector<std::string> settings_not_used;
};

} // namespaces

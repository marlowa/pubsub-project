#pragma once

// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <chrono>
#include <cstdint> // IWYU pragma: keep
#include <string>
#include <vector>

#include <pubsub_itc_fw/FwLogLevel.hpp>
#include <pubsub_itc_fw/LeaseTiming.hpp>
#include <pubsub_itc_fw/MetricsConfiguration.hpp>
#include <pubsub_itc_fw/TechnicalEventsSubscription.hpp>
#include <pubsub_itc_fw/VotingPair.hpp>

namespace witness {

/**
 * @brief Configuration for the witness process.
 *
 * The witness is the third voter in deciding which arbiter is active. It has
 * no involvement in the order flow. It listens for connections from both
 * arbiters and answers each lease request with a grant or a refusal.
 */
struct WitnessConfiguration {
    /** @brief Host address on which the witness listens for arbiter connections. */
    std::string listen_host{"127.0.0.1"};

    /** @brief TCP port on which the witness listens. */
    uint16_t listen_port{7100};

    /**
     * @brief Whether the venue is running as a high-availability deployment at all.
     *
     * Read from the one venue-wide `[ha] enabled` in the environment file, expanded into every
     * config that has an opinion about it. This component exists only to break a tie between
     * arbiters, so when it is false the component refuses to start rather than sitting there
     * doing nothing: a running arbiter in a venue that has disowned arbitration is something an
     * operator will later trust. See docs/bug_list.md, BUG-0061.
     */
    bool ha_enabled{true};

    /**
     * @brief The pair the witness votes in, from the `[voting_pair]` table: the two arbiters, deciding which of them is active.
     *
     * The arbiters must be configured with the same number, as their `[own_pair]`.
     */
    pubsub_itc_fw::VotingPair voting_pair;

    /**
     * @brief The timings of the leases the witness grants when the arbiters decide which of them is active.
     *
     * Expanded from the environment's [shared] section, because every voter and every instance
     * holding a lease must use the same values. See pubsub_itc_fw/LeaseTiming.hpp.
     */
    pubsub_itc_fw::LeaseTiming lease{};

    /** @brief Minimum severity written to the application log file. */
    pubsub_itc_fw::FwLogLevel applog_level{pubsub_itc_fw::FwLogLevel::Info};

    /** @brief Minimum severity written to syslog. */
    pubsub_itc_fw::FwLogLevel syslog_level{pubsub_itc_fw::FwLogLevel::Info};

    // Reactor

    /** @brief Enable CPU core pinning for registered application threads.
     *  Mandatory: must be set explicitly in the TOML configuration file. */
    bool cpu_pinning_enabled;

    /** @brief Exclude CPU 0 from pinning candidates (for machines without isolated cores).
     *  Mandatory: must be set explicitly in the TOML configuration file. */
    bool cpu_pinning_reserve_cpu0;

    /** @brief Path to the shared CPU registry file, and to the flock file that serialises
     *  access to it. Both live under the deployment's run directory so that two
     *  installations on one machine cannot contend for a single registry.
     *  Mandatory whenever cpu_pinning_enabled is true. */
    std::string cpu_registry_shm_path;
    std::string cpu_registry_lock_file;

    /** The machine-wide CPU layout file written by deploy.py, and this
     *  component's key within it (e.g. "sequencer_secondary" -- the instance,
     *  not the binary, since a primary and its secondary are placed separately).
     *  Cores are allocated at deploy time, not negotiated at run time.
     *  Mandatory whenever cpu_pinning_enabled is true. */
    std::string cpu_layout_file;
    std::string cpu_layout_component;

    /** @brief How long to wait between "still disconnected" log warnings during outbound retry. */
    std::chrono::milliseconds connect_retry_warning_interval;

    // Event queue pool  (ApplicationThread inbound EventMessage queue)

    /** @brief Number of objects in each fixed-size memory pool slab.
     *  Increase if event-queue pool-exhaustion warnings appear in the log. */
    int32_t event_queue_pool_objects_per_slab{16};

    /** @brief Number of event queue pool slabs pre-allocated at startup. */
    int32_t event_queue_pool_initial_slabs{1};

    // Command queue pool  (Reactor ReactorControlCommand outbound queue)

    /** @brief Number of objects in each fixed-size memory pool slab.
     *  Increase if command-queue pool-exhaustion warnings appear in the log. */
    int32_t command_queue_pool_objects_per_slab{16};

    /** @brief Number of command queue pool slabs pre-allocated at startup. */
    int32_t command_queue_pool_initial_slabs{1};

    /**
     * @brief This process's Prometheus scrape endpoint; see docs/operations/metrics.md.
     *
     * Copied into ReactorConfiguration, which is where the Reactor reads it from.
     */
    pubsub_itc_fw::MetricsConfiguration metrics_configuration;

    /// Where the matching engine publishers serve the technical_events topic, from which this component learns of the end of
    /// the trading day (docs/venue/start_and_end_of_day.md, section 4.4, decision 10c). From `[technical_events]`.
    pubsub_itc_fw::TechnicalEventsSubscription technical_events;
    /// The file of this instance's last trading state, which outlives the day: it records the end of the day once seen, and
    /// is read first at start-up, so that a component started again after the end exits at once. From `[end_of_day]
    /// last_state_file`.
    std::string last_state_file;
    /// The trading day the component was started for, as the number yyyymmdd, given on its command line, not in the file.
    int32_t trading_day{0};

    /// Settings in the file that have no effect as the rest of it stands, each with the reason, for the component to log.
    std::vector<std::string> settings_not_used;
};

} // namespaces

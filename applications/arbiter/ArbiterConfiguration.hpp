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
#include <pubsub_itc_fw/TechnicalEventsSubscription.hpp>
#include <pubsub_itc_fw/TestEventsConfiguration.hpp>
#include <pubsub_itc_fw/VotingPair.hpp>

namespace arbiter {

/**
 * @brief Configuration for the arbiter process.
 *
 * The arbiter pool is the third voter in deciding which instance of each
 * component pair leads. It runs as a primary/secondary pair of arbiters, and
 * votes through whichever of them is active. An arbiter is active only while
 * a majority of the two arbiters and the witness has granted it a lease.
 *
 * Components connect to both arbiters and send each lease request to both.
 * The active arbiter answers with a grant or a refusal; the passive one stays
 * silent. See docs/availability/majority_leases.md.
 *
 * See pubsub_itc_fw_topology.puml for the authoritative topology.
 */
struct ArbiterConfiguration {
    // Inbound -- connections from the instances of the pairs this arbiter votes in

    /** @brief Host address on which the arbiter listens for component connections. */
    std::string listen_host{"127.0.0.1"};

    /** @brief TCP port on which the arbiter listens for component connections. */
    uint16_t listen_port{7200};

    // HA -- arbiter identity and peer arbiter connection

    /** @brief This arbiter's identity: 1 for the primary, 2 for the secondary. The primary is preferred when both start together. */
    int32_t instance_id{1};

    /**
     * @brief Whether the venue is running as a high-availability deployment at all.
     *
     * Read from the one venue-wide `[ha] enabled` in the environment file, expanded into every
     * config that has an opinion about it. This component exists only to arbitrate between
     * instances, so when it is false the component refuses to start rather than sitting there
     * doing nothing: a running arbiter in a venue that has disowned arbitration is something an
     * operator will later trust. See docs/bug_list.md, BUG-0061.
     */
    bool ha_enabled{true};

    /**
     * @brief The peer arbiter's instance id.
     *
     * Configured rather than only learned, because it identifies the peer's vote before the two
     * have ever exchanged a message.
     */
    int32_t peer_instance_id{2};

    /** @brief Host address on which the peer listener binds for arbiter-to-arbiter PDUs. */
    std::string peer_listen_host{"127.0.0.1"};

    /** @brief TCP port on which the peer listener binds (7203 primary, 7204 secondary). */
    uint16_t peer_listen_port{7203};

    /** @brief Host address of the peer arbiter's peer listener. */
    std::string peer_host{"127.0.0.1"};

    /** @brief TCP port of the peer arbiter's peer listener (7204 primary, 7203 secondary). */
    uint16_t peer_port{7204};

    // Witness -- the third voter in deciding which arbiter is active

    /** @brief Host address of the witness process. */
    std::string witness_host{"127.0.0.1"};

    /** @brief TCP port of the witness process. */
    uint16_t witness_port{7100};

    /**
     * @brief The pairs this arbiter votes in as the third voter, from the `[[voting_pair]]` tables.
     *
     * A request for a lease in a pair not listed here is dropped and logged.
     */
    std::vector<pubsub_itc_fw::VotingPair> voting_pairs;

    /**
     * @brief The pair the two arbiters form, to decide which of them is active, from the `[own_pair]` table.
     *
     * The witness must be configured with the same number.
     */
    pubsub_itc_fw::VotingPair own_pair;

    /**
     * @brief The timings of the leases that decide which arbiter is active, and that the active
     *        arbiter grants to component instances.
     *
     * Expanded from the environment's [shared] section, because every voter and every instance
     * holding a lease must use the same values. See pubsub_itc_fw/LeaseTiming.hpp.
     */
    pubsub_itc_fw::LeaseTiming lease{};

    /**
     * @brief File in which this arbiter records the promise of its vote in deciding which arbiter is
     * active, or that it is the active arbiter.
     *
     * Read at startup. A record written during the same boot of the machine lets an arbiter
     * restarted by its supervisor carry on from it, rather than wait out a lease period while the
     * other arbiter becomes active. See pubsub_itc_fw/LeasePromiseStore.hpp. Its directory must exist.
     */
    std::string lease_promise_file;

    /**
     * @brief The trading day the arbiter was started for, as the number yyyymmdd, given on its command line.
     *
     * Written in the lease promise file and the record of leaders' statements, which belong to one trading day, so that
     * a record left from another day is refused at start-up rather than taken for this one's (TradingDayOfFile.hpp).
     * Zero writes no day.
     */
    int32_t trading_day{0};

    // Logging

    /** @brief Minimum severity written to the application log file. */
    pubsub_itc_fw::FwLogLevel applog_level{pubsub_itc_fw::FwLogLevel::Info};

    /** @brief Minimum severity written to syslog. */
    pubsub_itc_fw::FwLogLevel syslog_level{pubsub_itc_fw::FwLogLevel::Info};

    // Reactor

    /** @brief Enable CPU core pinning for registered application threads. */
    bool cpu_pinning_enabled;

    /** @brief Exclude CPU 0 from pinning candidates (for machines without isolated cores). */
    bool cpu_pinning_reserve_cpu0;

    /** @brief Path to the shared CPU registry file, under the deployment's run
     *  directory. Mandatory whenever cpu_pinning_enabled is true. */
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

    /** @brief Number of objects in each fixed-size memory pool slab. */
    int32_t event_queue_pool_objects_per_slab{64};

    /** @brief Number of event queue pool slabs pre-allocated at startup. */
    int32_t event_queue_pool_initial_slabs{1};

    // Command queue pool  (Reactor ReactorControlCommand outbound queue)

    /** @brief Number of objects in each fixed-size memory pool slab. */
    int32_t command_queue_pool_objects_per_slab{64};

    /** @brief Number of command queue pool slabs pre-allocated at startup. */
    int32_t command_queue_pool_initial_slabs{1};

    /**
     * @brief This process's Prometheus scrape endpoint; see docs/operations/metrics.md.
     *
     * Copied into ReactorConfiguration, which is where the Reactor reads it from.
     */
    pubsub_itc_fw::MetricsConfiguration metrics_configuration;

    /**
     * @brief Where to send test events, from the optional [test_events] section; see docs/availability/test_events.md.
     *
     * Only a test writes the section. Without it, no test events are sent and no connection is opened for them.
     */
    pubsub_itc_fw::TestEventsConfiguration test_events;

    /// Where the matching engine publishers serve the technical_events topic, from which this component learns of the end of
    /// the trading day (docs/venue/start_and_end_of_day.md, section 4.4, decision 10c). From `[technical_events]`.
    pubsub_itc_fw::TechnicalEventsSubscription technical_events;
    /// The file of this instance's last trading state, which outlives the day: it records the end of the day once seen, and
    /// is read first at start-up, so that a component started again after the end exits at once. From `[end_of_day]
    /// last_state_file`.
    std::string last_state_file;

    /// Settings in the file that have no effect as the rest of it stands, each with the reason, for the component to log.
    std::vector<std::string> settings_not_used;
};

} // namespaces

#pragma once

// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <chrono>
#include <cstdint> // IWYU pragma: keep
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

#include <pubsub_itc_fw/FwLogLevel.hpp>
#include <pubsub_itc_fw/MetricsConfiguration.hpp>
#include <pubsub_itc_fw/RollingLogfileConfiguration.hpp>
#include <pubsub_itc_fw/TechnicalEventsSubscription.hpp>

#include <scram_crypto/ScramCrypto.hpp>

namespace authentication_service {

/**
 * @brief Configuration for the authentication service application.
 *
 * The authentication service exposes two listeners:
 *   - PDU listener (plain TCP): for gateway SCRAM-SHA-256 exchanges.
 *   - TLS admin listener: for credential management (SetCredential). The
 *     plaintext password is protected by TLS in transit; the service derives
 *     and stores only the SCRAM-SHA-256 values.
 */
struct AuthenticationServiceConfiguration {
    // Network -- PDU listener (gateway authentication exchanges)

    /** @brief Host address on which the service listens for inbound connections. */
    std::string listen_host{"127.0.0.1"};

    /** @brief TCP port on which the service listens for inbound PDU connections. */
    uint16_t listen_port{7070};

    /**
     * @brief How long a gateway's connection may send nothing before the service closes it.
     *
     * Each order gateway sends a heartbeat on its connection at its timeouts.authentication_heartbeat_interval, so a
     * connection that is working is never idle for that long. One that is silent belongs to a gateway that has gone
     * without closing its socket, and closing it frees what the connection holds.
     */
    std::chrono::seconds connection_inactivity_limit{600};

    // Network -- TLS admin listener (credential management)

    /** @brief TCP port on which the service listens for TLS admin connections. */
    uint16_t admin_listen_port{7072};

    /** @brief Path to the PEM-encoded server certificate for the admin TLS listener. */
    std::string admin_tls_certificate_path;

    /** @brief Path to the PEM-encoded private key for the admin TLS listener. */
    std::string admin_tls_private_key_path;

    /** @brief Path to the PEM-encoded certificate of the authority that signs the certificates of the clients
     *  allowed to connect for administration, the operator's certificate authority. A client that presents no
     *  certificate, or one this authority did not sign, is refused, because a client that connects can set any
     *  member's password. Never empty: the loader refuses a configuration without it. */
    std::string admin_tls_ca_path;

    // Logging

    /** @brief Minimum severity written to the application log file. */
    pubsub_itc_fw::FwLogLevel applog_level{pubsub_itc_fw::FwLogLevel::Info};

    /** @brief Minimum severity written to syslog. */
    pubsub_itc_fw::FwLogLevel syslog_level{pubsub_itc_fw::FwLogLevel::Info};

    /** @brief Rolling parameters for the application log. */
    pubsub_itc_fw::RollingLogfileConfiguration rolling_logfile_configuration;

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

    /** @brief Number of objects in each fixed-size memory pool slab. */
    int32_t event_queue_pool_objects_per_slab{64};

    /** @brief Number of event queue pool slabs pre-allocated at startup. */
    int32_t event_queue_pool_initial_slabs{1};

    // Command queue pool  (Reactor ReactorControlCommand outbound queue)

    /** @brief Number of objects in each fixed-size memory pool slab. */
    int32_t command_queue_pool_objects_per_slab{64};

    /** @brief Number of command queue pool slabs pre-allocated at startup. */
    int32_t command_queue_pool_initial_slabs{1};

    // Credentials

    /** @brief Path to the TOML file containing per-comp_id SCRAM-SHA-256 credentials. */
    std::string credentials_file;

    /** @brief Per-comp_id SCRAM credentials populated from credentials_file at startup. */
    std::unordered_map<std::string, scram_crypto::ScramCredential> credentials;

    /**
     * @brief Per-comp_id session policy: what a gateway does with this member's resting
     *        orders when its connection goes away, and how many commands of each kind one
     *        of its sessions may send in a second.
     *
     * Held apart from ScramCredential deliberately. That struct lives in the scram_crypto
     * library and is exactly the RFC 5802 key material; these are venue policy that happens
     * to be provisioned alongside a credential, and putting them there would make a crypto
     * type depend on trading semantics.
     *
     * cancel_on_disconnect_enabled says whether a lost session's resting orders are
     * cancelled; the database always holds it for every comp id.
     *
     * cancel_on_disconnect_grace_period_seconds is how long they wait for a reconnect
     * first. It is empty when the comp id has no grace period of its own, which is the
     * usual case: the gateway's own [cancel_on_disconnect] grace_period then applies, and
     * goes on applying when an operator changes it, without every comp id being revisited.
     * Empty is therefore not the same as zero, which means cancel immediately, and stays
     * distinguishable all the way from the database column to the gateway.
     *
     * The three throttle limits are each the most commands of its kind one session may send
     * in a second; zero means no limit. A comp id with no entry in session_policies has all
     * three at zero.
     *
     * gateway_types names the kinds of gateway the comp id may log on to, such as "order"
     * and "drop_copy", from the database's comp_id_gateway_permission table. This service
     * passes them to the gateway without interpreting them; each gateway refuses a logon
     * whose list does not hold its own kind. A comp id with no entry in session_policies
     * has none, and may log on nowhere.
     */
    struct SessionPolicy {
        bool cancel_on_disconnect_enabled{false};
        std::optional<int32_t> cancel_on_disconnect_grace_period_seconds;
        int32_t max_place_per_second{0};
        int32_t max_amend_per_second{0};
        int32_t max_cancel_per_second{0};
        std::vector<std::string> gateway_types;
    };

    /** @brief Per-comp_id session policy; absent entry means the gateway's defaults apply. */
    std::unordered_map<std::string, SessionPolicy> session_policies;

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

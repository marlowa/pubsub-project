// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include "MatchingEngineConfigurationLoader.hpp"
#include "MatchingEngineConfiguration.hpp"

#include "EngineReportPacing.hpp"

#include <cstdint>
#include <string>

#include <OrderPathMetrics.hpp>
#include <pubsub_itc_fw/ConfigurationException.hpp>
#include <pubsub_itc_fw/FwLogLevel.hpp>
#include <pubsub_itc_fw/LeaseTiming.hpp>
#include <pubsub_itc_fw/MetricsConfigurationLoader.hpp>
#include <pubsub_itc_fw/TestEventsConfiguration.hpp>
#include <pubsub_itc_fw/TomlConfiguration.hpp>

#include "MatchingEngineStateMachine.hpp"
#include "ReportIdentifiers.hpp"

namespace matching_engine {

namespace {
// The fewest bytes of recent reports an engine may keep: a quarter of the ring must hold the largest report.
constexpr int64_t reports_kept_bytes_minimum = 1024L * 1024;
} // namespaces

MatchingEngineConfiguration MatchingEngineConfigurationLoader::load(const std::string& file_path) {
    pubsub_itc_fw::TomlConfiguration toml;

    auto [ok, error] = toml.load_file(file_path);
    if (!ok) {
        throw pubsub_itc_fw::ConfigurationException("MatchingEngineConfigurationLoader: failed to load '" + file_path + "': " + error);
    }

    MatchingEngineConfiguration config;

    try {
        // HA role must be read first -- it controls which other sections are required.
        toml.get_required_except("ha.enabled", config.ha_enabled);
        // Read whether or not high availability is on: with it off, the secondary refuses to start (R-0163, BUG-0061).
        toml.get_required_except("ha.role", config.ha_role);
        if (config.ha_role != "primary" && config.ha_role != "secondary") {
            throw pubsub_itc_fw::ConfigurationException("MatchingEngineConfigurationLoader: ha.role must be 'primary' or 'secondary', got '" + config.ha_role +
                                                        "'");
        }

        // Every HA section is read identically for both roles.

        // Network/sequencer sections are required for both roles.
        // The secondary needs them for pre-warmed connections (Slice C): it must
        // register the same order listener and sequencer_execution_report outbound services as
        // the primary so that on promotion it can begin processing without a
        // cold-connect delay.
        {
            toml.get_required_except("network.listen_host", config.listen_host);
            toml.get_required_except("sequencer_execution_report.host", config.sequencer_execution_report_host);
            toml.get_required_except("sequencer_execution_report_secondary.host", config.sequencer_execution_report_secondary_host);

            int32_t listen_port = 0;
            int32_t sequencer_execution_report_port = 0;
            int32_t sequencer_execution_report_secondary_port = 0;

            toml.get_required_except("network.listen_port", listen_port);
            toml.get_required_except("sequencer_execution_report.port", sequencer_execution_report_port);
            toml.get_required_except("sequencer_execution_report_secondary.port", sequencer_execution_report_secondary_port);

            auto validate_port = [&](int32_t port, const std::string& name) {
                if (port < 1 || port > 65'535) {
                    throw pubsub_itc_fw::ConfigurationException("MatchingEngineConfigurationLoader: " + name + " must be in range [1, 65535], got " +
                                                                std::to_string(port));
                }
            };

            validate_port(listen_port, "network.listen_port");
            validate_port(sequencer_execution_report_port, "sequencer_execution_report.port");
            validate_port(sequencer_execution_report_secondary_port, "sequencer_execution_report_secondary.port");

            config.listen_port = static_cast<uint16_t>(listen_port);
            config.sequencer_execution_report_port = static_cast<uint16_t>(sequencer_execution_report_port);
            config.sequencer_execution_report_secondary_port = static_cast<uint16_t>(sequencer_execution_report_secondary_port);
        }

        // The link to the peer engine, [peer] (required when ha_enabled).
        if (config.ha_enabled) {
            auto validate_port = [&](int32_t port, const std::string& name) {
                if (port < 1 || port > 65'535) {
                    throw pubsub_itc_fw::ConfigurationException("MatchingEngineConfigurationLoader: " + name + " must be in range [1, 65535], got " +
                                                                std::to_string(port));
                }
            };
            // Both halves, for both roles: each instance listens and each dials.
            toml.get_required_except("peer.host", config.peer_host);
            int32_t repl_port = 0;
            toml.get_required_except("peer.port", repl_port);
            validate_port(repl_port, "peer.port");
            config.peer_port = static_cast<uint16_t>(repl_port);

            toml.get_required_except("peer.listen_host", config.peer_listen_host);
            int32_t repl_listen_port = 0;
            toml.get_required_except("peer.listen_port", repl_listen_port);
            validate_port(repl_listen_port, "peer.listen_port");
            config.peer_listen_port = static_cast<uint16_t>(repl_listen_port);

            // Arbiter-mediated promotion (Slice C+D). Required for both roles when HA is on.
            toml.get_required_except("ha_instance.instance_id", config.instance_id);
            toml.get_required_except("ha_instance.epoch_state_file", config.epoch_state_file);

            toml.get_required_except("arbiter_primary.host", config.arbiter_primary_host);
            int32_t arbiter_primary_port = 0;
            toml.get_required_except("arbiter_primary.port", arbiter_primary_port);
            validate_port(arbiter_primary_port, "arbiter_primary.port");
            config.arbiter_primary_port = static_cast<uint16_t>(arbiter_primary_port);

            toml.get_required_except("arbiter_secondary.host", config.arbiter_secondary_host);
            int32_t arbiter_secondary_port = 0;
            toml.get_required_except("arbiter_secondary.port", arbiter_secondary_port);
            validate_port(arbiter_secondary_port, "arbiter_secondary.port");
            config.arbiter_secondary_port = static_cast<uint16_t>(arbiter_secondary_port);

            toml.get_required_except("ha_timing.catch_up_retry_seconds", config.catch_up_retry_seconds);
            if (config.catch_up_retry_seconds < 1) {
                throw pubsub_itc_fw::ConfigurationException("MatchingEngineConfigurationLoader: ha_timing.catch_up_retry_seconds must be >= 1, got " +
                                                            std::to_string(config.catch_up_retry_seconds));
            }
            config.lease = pubsub_itc_fw::LeaseTiming::load(toml, "MatchingEngineConfigurationLoader");
        } else {
            toml.declare_each_present_on_purpose({"peer", "ha_instance", "arbiter_primary", "arbiter_secondary", "ha_timing", "lease"}, "ha.enabled is false");
        }

        std::string applog_level_str;
        std::string syslog_level_str;
        toml.get_required_except("end_of_day.last_state_file", config.last_state_file);
        toml.get_required_except("logging.applog_level", applog_level_str);
        toml.get_required_except("logging.syslog_level", syslog_level_str);

        if (!pubsub_itc_fw::FwLogLevel::from_string(applog_level_str, config.applog_level)) {
            throw pubsub_itc_fw::ConfigurationException("MatchingEngineConfigurationLoader: logging.applog_level '" + applog_level_str +
                                                        "' is not a recognised log level");
        }
        if (!pubsub_itc_fw::FwLogLevel::from_string(syslog_level_str, config.syslog_level)) {
            throw pubsub_itc_fw::ConfigurationException("MatchingEngineConfigurationLoader: logging.syslog_level '" + syslog_level_str +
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

        // Outside the cpu_pinning_enabled block above: metrics and CPU pinning are unrelated
        // concerns, and the test harnesses read their ground truth from these counters, so a
        // component must expose them whether or not it is pinned.
        config.metrics_configuration = pubsub_itc_fw::MetricsConfigurationLoader::load(toml);
        config.test_events = pubsub_itc_fw::TestEventsConfigurationLoader::load(toml);

        // Read through the shared loader so this component is validated exactly as its
        // neighbours on the order path are, and only when metrics are on: a disabled endpoint
        // registers nothing, so requiring the bounds would make turning metrics off mean
        // filling in a value nothing reads.
        if (config.metrics_configuration.enabled) {
            config.order_path_elapsed_buckets = order_path_metrics::load_order_path_elapsed_buckets(toml);
        } else {
            toml.declare_present_on_purpose("metrics.order_path_elapsed_buckets", "metrics.enabled is false");
        }
        toml.get_required_except("reactor.connect_retry_warning_interval", config.connect_retry_warning_interval);

        // How long the reactor goes on looking for work before it sleeps, written with its unit -- "50ms" -- as
        // every other duration here is. "0s" means it sleeps as soon as it has nothing to do.
        toml.get_required_except("reactor.spin_before_block", config.reactor_spin_before_block);
        if (config.reactor_spin_before_block.count() < 0) {
            throw pubsub_itc_fw::ConfigurationException("reactor.spin_before_block must not be negative");
        }

        // How many quiet spins the reactor puts between one look for work and the
        // next while it is looking rather than sleeping. Asking the kernel costs about a
        // microsecond and disturbs whatever shares the physical core; a quiet spin costs about
        // thirty nanoseconds and disturbs nothing, but the reactor cannot notice work during
        // one. The number therefore sets how late work is noticed: at thirty nanoseconds a
        // spin, sixty-four of them is roughly two microseconds between looks.
        //
        // The framework's own value is 64. Zero and one both mean look every time round.
        int32_t quiet_spins_from_file{0};
        toml.get_required_except("reactor.quiet_spins_between_polls", quiet_spins_from_file);
        if (quiet_spins_from_file < 0) {
            throw pubsub_itc_fw::ConfigurationException("reactor.quiet_spins_between_polls must not be negative");
        }
        config.reactor_quiet_spins_between_polls = quiet_spins_from_file;

        // How many sends may wait for one connection before the connection is closed because its peer is not reading.
        // The framework's own value is 65,536. A test sets it low.
        int64_t waiting_sends_from_file{0};
        toml.get_required_except("reactor.connection_waiting_sends_maximum", waiting_sends_from_file);
        // The engine pauses the commands arriving once EngineReportPacing::pause_at_reports reports wait on the leading
        // sequencer's connection; reports go on being sent while the pause takes effect, so the limit must leave room
        // for them.
        if (waiting_sends_from_file < 4 * EngineReportPacing::pause_at_reports) {
            throw pubsub_itc_fw::ConfigurationException("reactor.connection_waiting_sends_maximum must be at least " +
                                                        std::to_string(4 * EngineReportPacing::pause_at_reports) +
                                                        ", four times the reports the engine lets wait before it pauses the commands arriving");
        }
        config.reactor_connection_waiting_sends_maximum = waiting_sends_from_file;
        toml.get_required_except("reactor.connection_waiting_bytes_maximum", config.reactor_connection_waiting_bytes_maximum);

        toml.get_required_except("event_queue_pool.objects_per_slab", config.event_queue_pool_objects_per_slab);
        toml.get_required_except("event_queue_pool.initial_slabs", config.event_queue_pool_initial_slabs);
        if (config.event_queue_pool_objects_per_slab < 1) {
            throw pubsub_itc_fw::ConfigurationException("MatchingEngineConfigurationLoader: event_queue_pool.objects_per_slab must be >= 1, got " +
                                                        std::to_string(config.event_queue_pool_objects_per_slab));
        }
        if (config.event_queue_pool_initial_slabs < 1) {
            throw pubsub_itc_fw::ConfigurationException("MatchingEngineConfigurationLoader: event_queue_pool.initial_slabs must be >= 1, got " +
                                                        std::to_string(config.event_queue_pool_initial_slabs));
        }

        toml.get_required_except("command_queue_pool.objects_per_slab", config.command_queue_pool_objects_per_slab);
        toml.get_required_except("command_queue_pool.initial_slabs", config.command_queue_pool_initial_slabs);
        if (config.command_queue_pool_objects_per_slab < 1) {
            throw pubsub_itc_fw::ConfigurationException("MatchingEngineConfigurationLoader: command_queue_pool.objects_per_slab must be >= 1, got " +
                                                        std::to_string(config.command_queue_pool_objects_per_slab));
        }
        if (config.command_queue_pool_initial_slabs < 1) {
            throw pubsub_itc_fw::ConfigurationException("MatchingEngineConfigurationLoader: command_queue_pool.initial_slabs must be >= 1, got " +
                                                        std::to_string(config.command_queue_pool_initial_slabs));
        }

        toml.get_required_except("order_book.initial_capacity", config.order_book_initial_capacity);
        // The size of one allocation by the order book's table at or above which the engine logs it; see
        // MatchingEngineConfiguration::order_book_growth_report_threshold_bytes.
        toml.get_required_except("order_book.growth_report_threshold_bytes", config.order_book_growth_report_threshold_bytes);
        toml.get_required_except("order_book.region_path", config.order_book_region_path);
        toml.get_required_except("order_book.region_capacity", config.order_book_region_capacity);
        toml.get_required_except("order_book.reports_kept_bytes", config.order_book_reports_kept_bytes);
        // A quarter of the ring must hold the largest report, which can be as large as the largest order, 32 KiB, and the ring
        // keeps its records in whole numbers of 32 bytes.
        if (config.order_book_reports_kept_bytes < reports_kept_bytes_minimum || config.order_book_reports_kept_bytes % 32 != 0) {
            throw pubsub_itc_fw::ConfigurationException("MatchingEngineConfigurationLoader: order_book.reports_kept_bytes must be at least " +
                                                        std::to_string(reports_kept_bytes_minimum) + " and a whole number of 32 bytes, got " +
                                                        std::to_string(config.order_book_reports_kept_bytes));
        }
        toml.get_required_except("order_book.reports_waiting_bytes_maximum", config.order_book_reports_waiting_bytes_maximum);
        if (config.order_book_reports_waiting_bytes_maximum < EngineReportPacing::largest_report_bytes) {
            throw pubsub_itc_fw::ConfigurationException("MatchingEngineConfigurationLoader: order_book.reports_waiting_bytes_maximum must be at least " +
                                                        std::to_string(EngineReportPacing::largest_report_bytes) + ", the size of the largest report, got " +
                                                        std::to_string(config.order_book_reports_waiting_bytes_maximum));
        }
        // Every report that may be on its way has to be kept, so that it can be sent again if the connection closes.
        const int64_t on_their_way = EngineReportPacing::most_bytes_on_their_way(
            config.order_book_reports_waiting_bytes_maximum,
            static_cast<int64_t>(MatchingEngineStateMachine::orders_per_piece * MatchingEngineStateMachine::sends_per_order_cancelled));
        if (config.order_book_reports_kept_bytes < on_their_way) {
            throw pubsub_itc_fw::ConfigurationException(
                "MatchingEngineConfigurationLoader: order_book.reports_kept_bytes is " + std::to_string(config.order_book_reports_kept_bytes) +
                ", and must be at least " + std::to_string(on_their_way) + " to keep every report that can be on its way to the sequencer when " +
                "order_book.reports_waiting_bytes_maximum is " + std::to_string(config.order_book_reports_waiting_bytes_maximum));
        }
        // Reaching the limit on a connection closes it, so the engine has to stop taking commands before then.
        if (config.reactor_connection_waiting_bytes_maximum < on_their_way) {
            throw pubsub_itc_fw::ConfigurationException(
                "MatchingEngineConfigurationLoader: reactor.connection_waiting_bytes_maximum is " +
                std::to_string(config.reactor_connection_waiting_bytes_maximum) + ", and must be at least " + std::to_string(on_their_way) +
                ", or the connection for reports could be closed before the engine stops taking commands, which it does at " +
                "order_book.reports_waiting_bytes_maximum, " + std::to_string(config.order_book_reports_waiting_bytes_maximum));
        }
        if (config.order_book_region_path.empty()) {
            throw pubsub_itc_fw::ConfigurationException("MatchingEngineConfigurationLoader: order_book.region_path must name a file");
        }
        if (config.order_book_region_capacity < 1) {
            throw pubsub_itc_fw::ConfigurationException("MatchingEngineConfigurationLoader: order_book.region_capacity must be >= 1, got " +
                                                        std::to_string(config.order_book_region_capacity));
        }
        // A cancel of every order names its reports by their places among the command's reports, and an identifier holds
        // places below 2^28, so the region may hold no more orders than that.
        if (config.order_book_region_capacity >= ReportIdentifiers::place_limit) {
            throw pubsub_itc_fw::ConfigurationException("MatchingEngineConfigurationLoader: order_book.region_capacity must be below " +
                                                        std::to_string(ReportIdentifiers::place_limit) +
                                                        ", the most reports an identifier can number for one "
                                                        "command, got " +
                                                        std::to_string(config.order_book_region_capacity));
        }
        toml.get_required_except("identifiers.secret_file", config.identifier_secret_file);
        if (config.identifier_secret_file.empty()) {
            throw pubsub_itc_fw::ConfigurationException("MatchingEngineConfigurationLoader: identifiers.secret_file must name a file");
        }
        if (config.order_book_initial_capacity < 1) {
            throw pubsub_itc_fw::ConfigurationException("MatchingEngineConfigurationLoader: order_book.initial_capacity must be >= 1, got " +
                                                        std::to_string(config.order_book_initial_capacity));
        }

    } catch (const pubsub_itc_fw::ConfigurationException&) {
        throw;
    }

    // Last, once everything that reads the configuration has done so.
    config.settings_not_used = toml.refuse_unread_keys("MatchingEngineConfigurationLoader");
    return config;
}

} // namespaces

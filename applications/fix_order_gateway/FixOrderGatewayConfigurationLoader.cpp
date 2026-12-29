// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <fmt/format.h>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <tuple>
#include <utility>

#include <FixOrderLimits.hpp>
#include <pubsub_itc_fw/ConfigurationException.hpp>
#include <pubsub_itc_fw/FwLogLevel.hpp>
#include <pubsub_itc_fw/LoggingConfigurationLoader.hpp>
#include <pubsub_itc_fw/MetricsConfigurationLoader.hpp>
#include <pubsub_itc_fw/QuillLogger.hpp>
#include <pubsub_itc_fw/TestEventsConfiguration.hpp>
#include <pubsub_itc_fw/TomlConfiguration.hpp>

#include "FixOrderGatewayConfiguration.hpp"
#include "FixOrderGatewayConfigurationLoader.hpp"
#include "GatewayMetrics.hpp"
#include "OrderFieldLimitsLoader.hpp"
#include "OrderPathMetrics.hpp"
#include "ReportsNotYetTaken.hpp"
#include <pubsub_itc_fw/PacedResend.hpp>
#include <pubsub_itc_fw/SettingsNotUsed.hpp>

namespace fix_order_gateway {

std::tuple<FixOrderGatewayConfiguration, std::unique_ptr<pubsub_itc_fw::QuillLogger>>
FixOrderGatewayConfigurationLoader::load_and_init_logging(const std::string& file_path, const std::string& log_file_path) {
    pubsub_itc_fw::TomlConfiguration toml;

    auto [ok, error] = toml.load_file(file_path);
    if (!ok) {
        throw pubsub_itc_fw::ConfigurationException("FixOrderGatewayConfigurationLoader: failed to load '" + file_path + "': " + error);
    }

    FixOrderGatewayConfiguration config;

    // Get the logger going early
    try {
        config.rolling_logfile_configuration = pubsub_itc_fw::LoggingConfigurationLoader::load(toml);
    } catch (const pubsub_itc_fw::ConfigurationException&) {
        throw;
    }

    auto logger =
        std::make_unique<pubsub_itc_fw::QuillLogger>(log_file_path, pubsub_itc_fw::FileOpenMode{pubsub_itc_fw::FileOpenMode::Truncate},
                                                     pubsub_itc_fw::FwLogLevel::Info, pubsub_itc_fw::FwLogLevel::Info, config.rolling_logfile_configuration);

    try {
        toml.get_required_except("network.listen_host", config.listen_host);
        toml.get_required_except("network.execution_report_listen_host", config.execution_report_listen_host);
        toml.get_required_except("authentication_service.host", config.authentication_service_host);
        toml.get_required_except("fix_session.sender_comp_id", config.sender_comp_id);

        // Which instance of this protocol's gateway this is, numbered from 1. The sequencer reports a
        // mismatch loudly, so a wrong value fails visibly rather than by reports quietly going missing.
        int32_t instance_id = 0;
        toml.get_required_except("gateway.instance_id", instance_id);
        if (instance_id < 1 || instance_id > INT16_MAX) {
            throw pubsub_itc_fw::ConfigurationException("FixOrderGatewayConfigurationLoader: gateway.instance_id must be 1 or greater "
                                                        "(instances are numbered from 1)");
        }
        config.instance_id = static_cast<int16_t>(instance_id);
        toml.get_required_except("fix_session.default_target_comp_id", config.default_target_comp_id);
        toml.get_required_except("timeouts.logon_timeout", config.logon_timeout);
        toml.get_required_except("timeouts.scram_auth_timeout", config.scram_auth_timeout);
        toml.get_required_except("timeouts.authentication_heartbeat_interval", config.authentication_heartbeat_interval);
        if (config.authentication_heartbeat_interval <= std::chrono::milliseconds::zero()) {
            throw pubsub_itc_fw::ConfigurationException(
                fmt::format("FixOrderGatewayConfigurationLoader: timeouts.authentication_heartbeat_interval must be greater than zero, got {}ms",
                            config.authentication_heartbeat_interval.count()));
        }
        toml.get_required_except("cancel_on_disconnect.enabled", config.cancel_on_disconnect_enabled);
        toml.get_required_except("cancel_on_disconnect.grace_period", config.cancel_on_disconnect_grace_period);

        toml.get_required_except("ha.enabled", config.ha_enabled);

        toml.get_required_except("sequencer.primary_host", config.sequencer_primary_host);

        int32_t listen_port = 0;
        int32_t execution_report_listen_port = 0;
        int32_t primary_port = 0;
        int32_t authentication_service_port = 0;
        int64_t raw_buffer_capacity = 0;

        toml.get_required_except("network.listen_port", listen_port);
        toml.get_required_except("network.execution_report_listen_port", execution_report_listen_port);

        toml.get_required_except("network.raw_buffer_capacity", raw_buffer_capacity);
        toml.get_required_except("sequencer.primary_port", primary_port);
        toml.get_required_except("authentication_service.port", authentication_service_port);

        auto validate_port = [&](int32_t port, const std::string& name) {
            if (port < 1 || port > 65'535) {
                throw pubsub_itc_fw::ConfigurationException("FixOrderGatewayConfigurationLoader: " + name + " must be in range [1, 65535], got " +
                                                            std::to_string(port));
            }
        };

        validate_port(listen_port, "network.listen_port");
        validate_port(execution_report_listen_port, "network.execution_report_listen_port");
        validate_port(primary_port, "sequencer.primary_port");
        validate_port(authentication_service_port, "authentication_service.port");

        if (raw_buffer_capacity <= 0) {
            throw pubsub_itc_fw::ConfigurationException("FixOrderGatewayConfigurationLoader: network.raw_buffer_capacity must be positive, got " +
                                                        std::to_string(raw_buffer_capacity));
        }

        config.listen_port = static_cast<uint16_t>(listen_port);
        config.execution_report_listen_port = static_cast<uint16_t>(execution_report_listen_port);
        config.sequencer_primary_port = static_cast<uint16_t>(primary_port);
        config.authentication_service_port = static_cast<uint16_t>(authentication_service_port);
        config.raw_buffer_capacity = raw_buffer_capacity;

        if (config.ha_enabled) {
            toml.get_required_except("sequencer.secondary_host", config.sequencer_secondary_host);
            int32_t secondary_port = 0;
            toml.get_required_except("sequencer.secondary_port", secondary_port);
            validate_port(secondary_port, "sequencer.secondary_port");
            config.sequencer_secondary_port = static_cast<uint16_t>(secondary_port);

            toml.get_required_except("authentication_service.secondary_host", config.authentication_service_secondary_host);
            int32_t authentication_service_secondary_port = 0;
            toml.get_required_except("authentication_service.secondary_port", authentication_service_secondary_port);
            validate_port(authentication_service_secondary_port, "authentication_service.secondary_port");
            config.authentication_service_secondary_port = static_cast<uint16_t>(authentication_service_secondary_port);
        } else {
            toml.declare_each_present_on_purpose(
                {"sequencer.secondary_host", "sequencer.secondary_port", "authentication_service.secondary_host", "authentication_service.secondary_port"},
                "ha.enabled is false");
        }

        std::string applog_level_str;
        std::string syslog_level_str;
        toml.get_required_except("logging.applog_level", applog_level_str);
        toml.get_required_except("logging.syslog_level", syslog_level_str);

        if (!pubsub_itc_fw::FwLogLevel::from_string(applog_level_str, config.applog_level)) {
            throw pubsub_itc_fw::ConfigurationException("FixOrderGatewayConfigurationLoader: logging.applog_level '" + applog_level_str +
                                                        "' is not a recognised log level");
        }
        if (!pubsub_itc_fw::FwLogLevel::from_string(syslog_level_str, config.syslog_level)) {
            throw pubsub_itc_fw::ConfigurationException("FixOrderGatewayConfigurationLoader: logging.syslog_level '" + syslog_level_str +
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
        // Only when metrics are on: a disabled endpoint registers nothing, so requiring the
        // bounds would make turning metrics off mean filling in a value never read -- the
        // same rule metrics.listen_host follows.
        if (config.metrics_configuration.enabled) {
            config.order_round_trip_buckets = gateway_metrics::load_order_round_trip_buckets(toml);
            config.order_ingress_to_forward_buckets = gateway_metrics::load_order_ingress_to_forward_buckets(toml);
            config.order_path_elapsed_buckets = order_path_metrics::load_order_path_elapsed_buckets(toml);
        } else {
            toml.declare_each_present_on_purpose(
                {"metrics.order_round_trip_buckets", "metrics.order_ingress_to_forward_buckets", "metrics.order_path_elapsed_buckets"},
                "metrics.enabled is false");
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

        // How many sends may wait for one connection, and how many bytes they may add up to, before the
        // connection is closed because its peer is not reading; and the size of each socket's send buffer.
        // The framework's own values are 65,536 sends, 32 MiB, and 0 for the send buffer, which leaves the size the
        // operating system gives. A test sets them low, so that a
        // peer that stops reading fills a connection's queue quickly.
        int64_t waiting_sends_from_file{0};
        toml.get_required_except("reactor.connection_waiting_sends_maximum", waiting_sends_from_file);
        // A resend of unanswered commands puts a batch at a time on a connection, so the queue must hold
        // several batches, or the first batch of a resend would fill it and close the connection again.
        if (waiting_sends_from_file < 4 * static_cast<int64_t>(pubsub_itc_fw::PacedResend::batch_size)) {
            throw pubsub_itc_fw::ConfigurationException("reactor.connection_waiting_sends_maximum must be at least " +
                                                        std::to_string(4 * pubsub_itc_fw::PacedResend::batch_size) +
                                                        ", four batches of a resend of unanswered commands");
        }
        config.reactor_connection_waiting_sends_maximum = waiting_sends_from_file;
        int64_t waiting_bytes_from_file{0};
        toml.get_required_except("reactor.connection_waiting_bytes_maximum", waiting_bytes_from_file);
        if (waiting_bytes_from_file < 1) {
            throw pubsub_itc_fw::ConfigurationException("reactor.connection_waiting_bytes_maximum must be at least 1");
        }
        config.reactor_connection_waiting_bytes_maximum = waiting_bytes_from_file;
        int32_t send_buffer_from_file{0};
        toml.get_required_except("reactor.socket_send_buffer_size", send_buffer_from_file);
        if (send_buffer_from_file < 0) {
            throw pubsub_itc_fw::ConfigurationException("reactor.socket_send_buffer_size must not be negative");
        }
        config.reactor_socket_send_buffer_size = send_buffer_from_file;

        toml.get_required_except("event_queue_pool.objects_per_slab", config.event_queue_pool_objects_per_slab);
        toml.get_required_except("event_queue_pool.initial_slabs", config.event_queue_pool_initial_slabs);
        if (config.event_queue_pool_objects_per_slab < 1) {
            throw pubsub_itc_fw::ConfigurationException("FixOrderGatewayConfigurationLoader: event_queue_pool.objects_per_slab must be >= 1, got " +
                                                        std::to_string(config.event_queue_pool_objects_per_slab));
        }
        if (config.event_queue_pool_initial_slabs < 1) {
            throw pubsub_itc_fw::ConfigurationException("FixOrderGatewayConfigurationLoader: event_queue_pool.initial_slabs must be >= 1, got " +
                                                        std::to_string(config.event_queue_pool_initial_slabs));
        }

        toml.get_required_except("command_queue_pool.objects_per_slab", config.command_queue_pool_objects_per_slab);
        toml.get_required_except("command_queue_pool.initial_slabs", config.command_queue_pool_initial_slabs);
        if (config.command_queue_pool_objects_per_slab < 1) {
            throw pubsub_itc_fw::ConfigurationException("FixOrderGatewayConfigurationLoader: command_queue_pool.objects_per_slab must be >= 1, got " +
                                                        std::to_string(config.command_queue_pool_objects_per_slab));
        }
        if (config.command_queue_pool_initial_slabs < 1) {
            throw pubsub_itc_fw::ConfigurationException("FixOrderGatewayConfigurationLoader: command_queue_pool.initial_slabs must be >= 1, got " +
                                                        std::to_string(config.command_queue_pool_initial_slabs));
        }

        toml.get_required_except("fix_tls.enabled", config.fix_tls_enabled);
        if (config.fix_tls_enabled) {
            toml.get_required_except("fix_tls.cert", config.fix_tls_cert_path);
            toml.get_required_except("fix_tls.key", config.fix_tls_key_path);
            if (config.fix_tls_cert_path.empty()) {
                throw pubsub_itc_fw::ConfigurationException("FixOrderGatewayConfigurationLoader: fix_tls.cert must not be empty when fix_tls.enabled=true");
            }
            if (config.fix_tls_key_path.empty()) {
                throw pubsub_itc_fw::ConfigurationException("FixOrderGatewayConfigurationLoader: fix_tls.key must not be empty when fix_tls.enabled=true");
            }
            int32_t tls_listen_port = 0;
            toml.get_required_except("network.tls_listen_port", tls_listen_port);
            validate_port(tls_listen_port, "network.tls_listen_port");
            config.tls_listen_port = static_cast<uint16_t>(tls_listen_port);
        } else {
            toml.declare_each_present_on_purpose({"fix_tls.cert", "fix_tls.key", "network.tls_listen_port"}, "fix_tls.enabled is false");
        }

        toml.get_required_except("fix_capture.enabled", config.fix_capture_enabled);
        toml.get_required_except("fix_capture.file", config.fix_capture_file);
        toml.get_required_except("fix_capture.ring_bytes", config.fix_capture_ring_bytes);
        if (config.fix_capture_enabled && config.fix_capture_file.empty()) {
            throw pubsub_itc_fw::ConfigurationException("FixOrderGatewayConfigurationLoader: fix_capture.file must not be empty when fix_capture.enabled=true");
        }
        if (config.fix_capture_ring_bytes < 4096) {
            throw pubsub_itc_fw::ConfigurationException("FixOrderGatewayConfigurationLoader: fix_capture.ring_bytes must be >= 4096, got " +
                                                        std::to_string(config.fix_capture_ring_bytes));
        }

        // ClOrdID length is fixed by fix_order_limits::max_cl_ord_id_length (a hard compile-time
        // bound shared with the matching engine), so it is not configurable here.
        int32_t max_symbol_length = 0;
        int32_t max_order_qty_length = 0;
        toml.get_required_except("fix_limits.max_symbol_length", max_symbol_length);
        toml.get_required_except("fix_limits.max_order_qty_length", max_order_qty_length);
        if (max_symbol_length < 1 || static_cast<size_t>(max_symbol_length) > fix_order_limits::max_symbol_length) {
            throw pubsub_itc_fw::ConfigurationException("FixOrderGatewayConfigurationLoader: fix_limits.max_symbol_length must be in [1, " +
                                                        std::to_string(fix_order_limits::max_symbol_length) + "], got " + std::to_string(max_symbol_length));
        }
        if (max_order_qty_length < 1 || static_cast<size_t>(max_order_qty_length) > fix_order_limits::max_order_qty_length) {
            throw pubsub_itc_fw::ConfigurationException("FixOrderGatewayConfigurationLoader: fix_limits.max_order_qty_length must be in [1, " +
                                                        std::to_string(fix_order_limits::max_order_qty_length) + "], got " +
                                                        std::to_string(max_order_qty_length));
        }
        config.max_symbol_length = max_symbol_length;
        config.max_order_qty_length = max_order_qty_length;
        config.order_field_limits = fix_common::load_order_field_limits(toml, "FixOrderGatewayConfigurationLoader", "fix_limits",
                                                                        static_cast<size_t>(max_symbol_length), static_cast<size_t>(max_order_qty_length));

        int64_t unanswered_commands = 0;
        int64_t unanswered_bytes = 0;
        toml.get_required_except("end_of_day.last_state_file", config.last_state_file);
        toml.get_required_except("unanswered_commands.commands", unanswered_commands);
        toml.get_required_except("unanswered_commands.bytes", unanswered_bytes);
        if (unanswered_commands < 1 || unanswered_bytes < 1) {
            throw pubsub_itc_fw::ConfigurationException("FixOrderGatewayConfigurationLoader: unanswered_commands.commands and .bytes must both be >= 1");
        }
        config.unanswered_commands_capacity = static_cast<size_t>(unanswered_commands);
        config.unanswered_commands_bytes = static_cast<size_t>(unanswered_bytes);
        int64_t unanswered_limit = 0;
        toml.get_required_except("unanswered_commands.limit", unanswered_limit);
        if (unanswered_limit < 2 || unanswered_limit > unanswered_commands) {
            throw pubsub_itc_fw::ConfigurationException(fmt::format(
                "FixOrderGatewayConfigurationLoader: unanswered_commands.limit must be at least 2 and no more than unanswered_commands.commands ({}), got {}",
                unanswered_commands, unanswered_limit));
        }
        config.unanswered_commands_limit = static_cast<size_t>(unanswered_limit);

        int64_t most_connected = 0;
        toml.get_required_except("members.most_connected", most_connected);
        if (most_connected < 1) {
            throw pubsub_itc_fw::ConfigurationException(
                fmt::format("FixOrderGatewayConfigurationLoader: members.most_connected must be at least 1, got {}", most_connected));
        }
        config.members_most_connected = static_cast<size_t>(most_connected);

        int64_t reports_waiting = 0;
        toml.get_required_except("members.reports_waiting_maximum", reports_waiting);
        // The gateway looks once in every ask_every reports, and what is waiting must stay well below what closes the connection.
        if (reports_waiting < 2 * fix_common::ReportsNotYetTaken::ask_every || reports_waiting > config.reactor_connection_waiting_sends_maximum / 2) {
            throw pubsub_itc_fw::ConfigurationException(
                fmt::format("FixOrderGatewayConfigurationLoader: members.reports_waiting_maximum must be at least {} and at most half of "
                            "reactor.connection_waiting_sends_maximum, {}, got {}",
                            2 * fix_common::ReportsNotYetTaken::ask_every, config.reactor_connection_waiting_sends_maximum / 2, reports_waiting));
        }
        config.members_reports_waiting_maximum = reports_waiting;

        int64_t taking_nothing_seconds = 0;
        toml.get_required_except("members.taking_nothing_disconnect_seconds", taking_nothing_seconds);
        if (taking_nothing_seconds < 1) {
            throw pubsub_itc_fw::ConfigurationException(fmt::format(
                "FixOrderGatewayConfigurationLoader: members.taking_nothing_disconnect_seconds must be at least 1, got {}", taking_nothing_seconds));
        }
        config.members_taking_nothing_disconnect = std::chrono::seconds{taking_nothing_seconds};

    } catch (const pubsub_itc_fw::ConfigurationException&) {
        throw;
    }

    config.settings_not_used = toml.refuse_unread_keys("FixOrderGatewayConfigurationLoader");
    pubsub_itc_fw::log_settings_not_used(*logger, config.settings_not_used);

    return std::make_tuple(std::move(config), std::move(logger));
}

} // namespaces

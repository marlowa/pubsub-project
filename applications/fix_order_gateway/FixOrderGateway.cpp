// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include "FixOrderGateway.hpp"
#include "FixOrderGatewayConfiguration.hpp"
#include "FixOrderGatewayConfigurationLoader.hpp"
#include "FixOrderGatewayThread.hpp"
#include <chrono>
#include <cstddef>
#include <exception>
#include <iostream>
#include <memory>
#include <optional>
#include <utility>

#include <fmt/format.h>

#include <ConnectionInactivityLimit.hpp>

#include <pubsub_itc_fw/ApplicationAnnouncer.hpp>
#include <pubsub_itc_fw/ApplicationThread.hpp>
#include <pubsub_itc_fw/ComponentArguments.hpp>
#include <pubsub_itc_fw/ConfigurationException.hpp>
#include <pubsub_itc_fw/CpuLayout.hpp>
#include <pubsub_itc_fw/FwLogLevel.hpp>
#include <pubsub_itc_fw/HotPathThreadCount.hpp>
#include <pubsub_itc_fw/LastStateFile.hpp>
#include <pubsub_itc_fw/LoggingMacros.hpp>
#include <pubsub_itc_fw/NetworkEndpointConfiguration.hpp>
#include <pubsub_itc_fw/ProtocolType.hpp>
#include <pubsub_itc_fw/QuillLogger.hpp>
#include <pubsub_itc_fw/Reactor.hpp>
#include <pubsub_itc_fw/TestEventChannel.hpp>
#include <pubsub_itc_fw/ThreadID.hpp>
#include <pubsub_itc_fw/TlsListenerConfiguration.hpp>

#include <venue_messages.hpp>

namespace fix_order_gateway {

FixOrderGateway::FixOrderGateway(const FixOrderGatewayConfiguration& config, std::unique_ptr<pubsub_itc_fw::QuillLogger> logger)
    : config_(config), logger_(std::move(logger)) {
    reactor_configuration_.connect_timeout = std::chrono::seconds{5};
    reactor_configuration_.socket_maximum_inactivity_interval_ = fix_common::connection_inactivity_limit;
    reactor_configuration_.inactivity_check_interval_ = std::chrono::milliseconds{500};
    reactor_configuration_.shutdown_timeout_ = std::chrono::seconds{2};
    reactor_configuration_.cpu_pinning_enabled = config_.cpu_pinning_enabled;
    reactor_configuration_.cpu_pinning_reserve_cpu0 = config_.cpu_pinning_reserve_cpu0;
    reactor_configuration_.cpu_registry_shm_path = config_.cpu_registry_shm_path;
    reactor_configuration_.cpu_registry_lock_file = config_.cpu_registry_lock_file;
    reactor_configuration_.cpu_layout_file = config_.cpu_layout_file;
    reactor_configuration_.cpu_layout_component = config_.cpu_layout_component;
    reactor_configuration_.thread_name = "fixGwReactor";
    reactor_configuration_.metrics_configuration = config_.metrics_configuration;
    reactor_configuration_.connect_retry_warning_interval_ = config_.connect_retry_warning_interval;
    reactor_configuration_.spin_before_block = config_.reactor_spin_before_block;
    // Left at the framework's default unless the deployed file named a number of its own.
    if (config_.reactor_quiet_spins_between_polls >= 0) {
        reactor_configuration_.quiet_spins_between_polls = config_.reactor_quiet_spins_between_polls;
    }
    if (config_.reactor_connection_waiting_sends_maximum > 0) {
        reactor_configuration_.connection_waiting_sends_maximum = static_cast<size_t>(config_.reactor_connection_waiting_sends_maximum);
    }
    if (config_.reactor_connection_waiting_bytes_maximum > 0) {
        reactor_configuration_.connection_waiting_bytes_maximum = static_cast<size_t>(config_.reactor_connection_waiting_bytes_maximum);
    }
    reactor_configuration_.peer_taking_nothing_maximum = config_.members_taking_nothing_disconnect;
    reactor_configuration_.socket_send_buffer_size = config_.reactor_socket_send_buffer_size;
    reactor_configuration_.command_allocator_configuration_.pool_name = "FixOrderGatewayCommandPool";
    reactor_configuration_.command_allocator_configuration_.objects_per_pool = config_.command_queue_pool_objects_per_slab;
    reactor_configuration_.command_allocator_configuration_.initial_pools = config_.command_queue_pool_initial_slabs;
    reactor_configuration_.command_allocator_configuration_.handler_for_pool_exhausted = [this](void* /*context*/, int objects_per_pool) {
        PUBSUB_LOG(*logger_, pubsub_itc_fw::FwLogLevel::Error, "FixOrderGatewayCommandPool exhausted: chaining new pool slab ({} objects)", objects_per_pool);
    };

    reactor_ = std::make_unique<pubsub_itc_fw::Reactor>(reactor_configuration_, service_registry_, *logger_);

    // Plain TCP FIX listener - always registered.
    reactor_->register_inbound_listener(pubsub_itc_fw::NetworkEndpointConfiguration{config_.listen_host, config_.listen_port}, pubsub_itc_fw::ThreadID{1},
                                        pubsub_itc_fw::ProtocolType{pubsub_itc_fw::ProtocolType::RawBytes}, config_.raw_buffer_capacity);

    // TLS FIX listener - registered in addition to the plain listener when configured.
    if (config_.fix_tls_enabled) {
        pubsub_itc_fw::TlsListenerConfiguration tls_config;
        tls_config.certificate_path = config_.fix_tls_cert_path;
        tls_config.private_key_path = config_.fix_tls_key_path;
        reactor_->register_inbound_tls_listener(pubsub_itc_fw::NetworkEndpointConfiguration{config_.listen_host, config_.tls_listen_port},
                                                pubsub_itc_fw::ThreadID{1}, config_.raw_buffer_capacity, tls_config);
    }

    // Inbound PDU listener for ExecutionReport PDUs from the matching engine.
    // Direct point-to-point connection for now; replace with pub/sub fanout once
    // the framework's fanout routing is implemented.
    // BypassIdleTimeout: this is a long-lived quiet infrastructure connection;
    // the idle timeout is for stale FIX client connections, not framework-internal links.
    reactor_->register_inbound_listener(pubsub_itc_fw::NetworkEndpointConfiguration{config_.execution_report_listen_host, config_.execution_report_listen_port},
                                        pubsub_itc_fw::ThreadID{1}, pubsub_itc_fw::ProtocolType{pubsub_itc_fw::ProtocolType::FrameworkPdu}, 0,
                                        pubsub_itc_fw::IdleTimeoutFlag{pubsub_itc_fw::IdleTimeoutFlag::BypassIdleTimeout});

    gateway_thread_ = pubsub_itc_fw::ApplicationThread::create<FixOrderGatewayThread>(*logger_, *reactor_, config_);

    reactor_->register_thread(gateway_thread_);

    // Outbound PDU connections are initiated from FixOrderGatewayThread::on_app_ready_event()
    // via connect_to_service(). The ServiceRegistry is populated here so the reactor can
    // resolve the names.
    service_registry_.add("authentication_service_primary",
                          pubsub_itc_fw::NetworkEndpointConfiguration{config_.authentication_service_host, config_.authentication_service_port},
                          pubsub_itc_fw::NetworkEndpointConfiguration{});
    if (config_.ha_enabled) {
        service_registry_.add(
            "authentication_service_secondary",
            pubsub_itc_fw::NetworkEndpointConfiguration{config_.authentication_service_secondary_host, config_.authentication_service_secondary_port},
            pubsub_itc_fw::NetworkEndpointConfiguration{});
    }
    service_registry_.add("sequencer_primary", pubsub_itc_fw::NetworkEndpointConfiguration{config_.sequencer_primary_host, config_.sequencer_primary_port},
                          pubsub_itc_fw::NetworkEndpointConfiguration{});
    if (config_.ha_enabled) {
        service_registry_.add("sequencer_secondary",
                              pubsub_itc_fw::NetworkEndpointConfiguration{config_.sequencer_secondary_host, config_.sequencer_secondary_port},
                              pubsub_itc_fw::NetworkEndpointConfiguration{});
    }
    // Only when a test started this gateway and gave it somewhere to send test events.
    if (config_.test_events.enabled) {
        service_registry_.add(std::string(pubsub_itc_fw::TestEventChannel::service_name),
                              pubsub_itc_fw::NetworkEndpointConfiguration{config_.test_events.host, config_.test_events.port},
                              pubsub_itc_fw::NetworkEndpointConfiguration{});
    }

    PUBSUB_LOG(*logger_, pubsub_itc_fw::FwLogLevel::Info, "FixOrderGateway: FIX plain listener on {}:{}", config_.listen_host, config_.listen_port);
    if (config_.fix_tls_enabled) {
        PUBSUB_LOG(*logger_, pubsub_itc_fw::FwLogLevel::Info, "FixOrderGateway: FIX TLS listener on {}:{}", config_.listen_host, config_.tls_listen_port);
    }
    PUBSUB_LOG(*logger_, pubsub_itc_fw::FwLogLevel::Info, "FixOrderGateway: ER listener on {}:{}", config_.execution_report_listen_host,
               config_.execution_report_listen_port);
    if (config_.ha_enabled) {
        PUBSUB_LOG(*logger_, pubsub_itc_fw::FwLogLevel::Info, "FixOrderGateway: authentication service primary={}:{} secondary={}:{} (HA enabled)",
                   config_.authentication_service_host, config_.authentication_service_port, config_.authentication_service_secondary_host,
                   config_.authentication_service_secondary_port);
    } else {
        PUBSUB_LOG(*logger_, pubsub_itc_fw::FwLogLevel::Info, "FixOrderGateway: authentication service primary={}:{}", config_.authentication_service_host,
                   config_.authentication_service_port);
    }
    if (config_.ha_enabled) {
        PUBSUB_LOG(*logger_, pubsub_itc_fw::FwLogLevel::Info, "FixOrderGateway: sequencer primary={}:{} secondary={}:{} (HA enabled)",
                   config_.sequencer_primary_host, config_.sequencer_primary_port, config_.sequencer_secondary_host, config_.sequencer_secondary_port);
    } else {
        PUBSUB_LOG(*logger_, pubsub_itc_fw::FwLogLevel::Info, "FixOrderGateway: sequencer primary={}:{} (HA disabled)", config_.sequencer_primary_host,
                   config_.sequencer_primary_port);
    }
}

int FixOrderGateway::run() {
    PUBSUB_LOG_STR(*logger_, pubsub_itc_fw::FwLogLevel::Info, "FixOrderGateway: starting reactor");
    const int status = reactor_->run();
    // Does not return if shutdown had to abandon a thread that would not stop: returning
    // would run the exit handlers and destroy state that thread is still using, which is
    // how a sequencer segfaulted on 2026-08-21. See docs/bug_list.md, BUG-0057.
    reactor_->abort_if_thread_abandoned();
    return status;
}

} // namespaces

int main(int argc, char* argv[]) {
    if (pubsub_itc_fw::answer_hot_path_thread_count_query(argc, argv, fix_order_gateway::FixOrderGateway::hot_path_thread_count)) {
        return 0;
    }

    const std::optional<pubsub_itc_fw::ComponentArguments> arguments = pubsub_itc_fw::parse_component_arguments(argc, argv, "fix_order_gateway", std::cerr);
    if (!arguments.has_value()) {
        return 1;
    }
    const std::string& log_file = arguments->log_file;
    const std::string& config_file = arguments->config_file;

    const std::string writable_error = pubsub_itc_fw::QuillLogger::ensure_log_file_writable(log_file);
    if (!writable_error.empty()) {
        std::cerr << "FixOrderGateway: " << writable_error << "\n";
        return 1;
    }

    pubsub_itc_fw::QuillLogger::block_signals_before_construction();

    fix_order_gateway::FixOrderGatewayConfiguration config;
    std::unique_ptr<pubsub_itc_fw::QuillLogger> logger;

    try {
        auto [loaded_config, initialized_logger] = fix_order_gateway::FixOrderGatewayConfigurationLoader::load_and_init_logging(config_file, log_file);
        config = std::move(loaded_config);
        logger = std::move(initialized_logger);
    } catch (const pubsub_itc_fw::ConfigurationException& ex) {
        std::cerr << fmt::format("FixOrderGateway: configuration error: {}\n", ex.what());
        return 1;
    }

    PUBSUB_LOG(*logger, pubsub_itc_fw::FwLogLevel::Info, "FixOrderGateway: started for trading day {}", arguments->trading_day);
    config.trading_day = arguments->trading_day;
    // A gateway started again after the end of its day has nothing to do: it exits at once for the end of day
    // (docs/venue/start_and_end_of_day.md, section 4.4).
    if (pubsub_itc_fw::LastStateFile(config.last_state_file, config.trading_day)
            .says(pubsub_itc_fw_app::to_string(pubsub_itc_fw_app::TradingPhase::EndOfDayEnd))) {
        PUBSUB_LOG(*logger, pubsub_itc_fw::FwLogLevel::Info,
                   "FixOrderGateway: {} says the end of trading day {} has been reached -- nothing to do, exiting for the end of day", config.last_state_file,
                   config.trading_day);
        return pubsub_itc_fw::Reactor::stopped_for_the_end_of_day_status;
    }
    logger->set_log_level(config.applog_level);
    logger->set_syslog_level(config.syslog_level);

    // Background by default: mask the whole process to the shared tier before it
    // creates any thread, so every thread inherits it and the Reactor only has to
    // promote the few that were allocated dedicated cores.
    if (config.cpu_pinning_enabled) {
        const auto [masked, mask_error] = pubsub_itc_fw::apply_background_affinity(config.cpu_layout_file, config.cpu_layout_component);
        if (!masked) {
            PUBSUB_LOG(*logger, pubsub_itc_fw::FwLogLevel::Error, "CPU pinning: {}", mask_error);
            return 1;
        }
    }
    pubsub_itc_fw::ApplicationAnnouncer::announce(*logger, "fix_order_gateway");

    try {
        fix_order_gateway::FixOrderGateway app{config, std::move(logger)};
        return app.run();
    } catch (const std::exception& ex) {
        std::cerr << "FixOrderGateway: fatal exception: " << ex.what() << "\n";
        return 1;
    } catch (...) {
        std::cerr << "FixOrderGateway: unknown fatal exception\n";
        return 1;
    }
}

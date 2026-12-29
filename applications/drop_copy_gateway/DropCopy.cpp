// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include "DropCopy.hpp"
#include "DropCopyConfiguration.hpp"
#include "DropCopyConfigurationLoader.hpp"
#include "DropCopyScope.hpp"
#include "DropCopyThread.hpp"
#include "SessionNumbers.hpp"
#include <cstddef>
#include <exception>
#include <fstream>
#include <iostream>
#include <memory>
#include <optional>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include <sys/stat.h>

#include <fmt/format.h>

#include <ConnectionInactivityLimit.hpp>

#include <pubsub_itc_fw/ApplicationAnnouncer.hpp>
#include <pubsub_itc_fw/ApplicationThread.hpp>
#include <pubsub_itc_fw/ComponentArguments.hpp>
#include <pubsub_itc_fw/ConfigurationException.hpp>
#include <pubsub_itc_fw/CpuLayout.hpp>
#include <pubsub_itc_fw/FileOpenMode.hpp>
#include <pubsub_itc_fw/FwLogLevel.hpp>
#include <pubsub_itc_fw/HotPathThreadCount.hpp>
#include <pubsub_itc_fw/LoggingMacros.hpp>
#include <pubsub_itc_fw/NetworkEndpointConfiguration.hpp>
#include <pubsub_itc_fw/ProtocolType.hpp>
#include <pubsub_itc_fw/QuillLogger.hpp>
#include <pubsub_itc_fw/Reactor.hpp>
#include <pubsub_itc_fw/SettingsNotUsed.hpp>
#include <pubsub_itc_fw/ThreadID.hpp>

namespace drop_copy_gateway {

DropCopy::DropCopy(DropCopyConfiguration config, std::unique_ptr<pubsub_itc_fw::QuillLogger> logger, DropCopyScope scope, std::vector<SessionNumbers> numbers)
    : config_(std::move(config)), logger_(std::move(logger)) {
    reactor_configuration_.connect_timeout = std::chrono::seconds{5};
    // A drop copy client sends at least a heartbeat in each of its heartbeat intervals, which are far shorter than this.
    reactor_configuration_.socket_maximum_inactivity_interval_ = fix_common::connection_inactivity_limit;
    reactor_configuration_.inactivity_check_interval_ = std::chrono::milliseconds{500};
    reactor_configuration_.shutdown_timeout_ = std::chrono::seconds{2};
    reactor_configuration_.cpu_pinning_enabled = config_.cpu_pinning_enabled;
    reactor_configuration_.cpu_pinning_reserve_cpu0 = config_.cpu_pinning_reserve_cpu0;
    reactor_configuration_.cpu_registry_shm_path = config_.cpu_registry_shm_path;
    reactor_configuration_.cpu_registry_lock_file = config_.cpu_registry_lock_file;
    reactor_configuration_.cpu_layout_file = config_.cpu_layout_file;
    reactor_configuration_.cpu_layout_component = config_.cpu_layout_component;
    reactor_configuration_.thread_name = "dropCopyReactor";
    reactor_configuration_.metrics_configuration = config_.metrics_configuration;
    reactor_configuration_.connect_retry_warning_interval_ = config_.connect_retry_warning_interval;
    reactor_configuration_.command_allocator_configuration_.pool_name = "DropCopyCommandPool";
    reactor_configuration_.command_allocator_configuration_.objects_per_pool = config_.command_queue_pool_objects_per_slab;
    reactor_configuration_.command_allocator_configuration_.initial_pools = config_.command_queue_pool_initial_slabs;
    reactor_configuration_.command_allocator_configuration_.handler_for_pool_exhausted = [this](void* /*context*/, int objects_per_pool) {
        PUBSUB_LOG(*logger_, pubsub_itc_fw::FwLogLevel::Error, "DropCopyCommandPool exhausted: chaining new pool slab ({} objects)", objects_per_pool);
    };

    reactor_ = std::make_unique<pubsub_itc_fw::Reactor>(reactor_configuration_, service_registry_, *logger_);

    reactor_->register_inbound_listener(pubsub_itc_fw::NetworkEndpointConfiguration{config_.listen_host, config_.listen_port}, pubsub_itc_fw::ThreadID{1},
                                        pubsub_itc_fw::ProtocolType{pubsub_itc_fw::ProtocolType::RawBytes}, config_.raw_buffer_capacity);

    thread_ = pubsub_itc_fw::ApplicationThread::create<DropCopyThread>(*logger_, *reactor_, config_, std::move(scope), std::move(numbers));
    reactor_->register_thread(thread_);

    service_registry_.add(DropCopyThread::authentication_service_primary,
                          pubsub_itc_fw::NetworkEndpointConfiguration{config_.authentication_service_host, config_.authentication_service_port},
                          pubsub_itc_fw::NetworkEndpointConfiguration{});
    if (config_.ha_enabled) {
        service_registry_.add(
            DropCopyThread::authentication_service_secondary,
            pubsub_itc_fw::NetworkEndpointConfiguration{config_.authentication_service_secondary_host, config_.authentication_service_secondary_port},
            pubsub_itc_fw::NetworkEndpointConfiguration{});
    }

    // The publishers' technical_events listeners, from which the end of the trading day is learnt.
    static_cast<void>(config_.technical_events.register_publishers(service_registry_));

    // Each session connects to the publishers on services of its own, because the reactor keeps one connection for each
    // service name (DropCopyThread.hpp).
    const pubsub_itc_fw::NetworkEndpointConfiguration primary_publisher{config_.publisher_primary_host, config_.publisher_primary_port};
    const pubsub_itc_fw::NetworkEndpointConfiguration secondary_publisher{config_.publisher_secondary_host, config_.publisher_secondary_port};
    for (size_t index = 0; index < config_.sessions.size(); ++index) {
        for (const DropCopyThread::FeedKind kind : {DropCopyThread::FeedKind::Live, DropCopyThread::FeedKind::Resend}) {
            service_registry_.add(DropCopyThread::publisher_service_name(kind, index, DropCopyThread::Publisher::Primary), primary_publisher,
                                  pubsub_itc_fw::NetworkEndpointConfiguration{});
            if (config_.ha_enabled) {
                service_registry_.add(DropCopyThread::publisher_service_name(kind, index, DropCopyThread::Publisher::Secondary), secondary_publisher,
                                      pubsub_itc_fw::NetworkEndpointConfiguration{});
            }
        }
    }

    PUBSUB_LOG(*logger_, pubsub_itc_fw::FwLogLevel::Info,
               "DropCopy: listening on {}:{} for {} drop copy session(s); reports read from {}:{}{}; authentication service {}:{}", config_.listen_host,
               config_.listen_port, config_.sessions.size(), config_.publisher_primary_host, config_.publisher_primary_port,
               config_.ha_enabled ? fmt::format(" and {}:{}", config_.publisher_secondary_host, config_.publisher_secondary_port) : std::string(),
               config_.authentication_service_host, config_.authentication_service_port);
}

int DropCopy::run() const {
    PUBSUB_LOG_STR(*logger_, pubsub_itc_fw::FwLogLevel::Info, "DropCopy: starting reactor");
    const int status = reactor_->run();
    reactor_->abort_if_thread_abandoned();
    return status;
}

namespace {

bool file_exists(const std::string& path) {
    struct stat status {};
    return ::stat(path.c_str(), &status) == 0;
}

/**
 * Opens the file of numbers of every session for the trading day.
 *
 * The first start of the day writes a marker file, and creates each session's file. A start after that, with the
 * marker there, expects every session's file to be there too: one that is missing has been lost, and the service does
 * not start, because it would number from 1 messages the client has already seen numbered (docs/venue/drop_copy.md,
 * section 9). A session added to the configuration during the day has no file either, and is refused in the same way.
 */
std::optional<std::vector<SessionNumbers>> open_numbers(const DropCopyConfiguration& config, pubsub_itc_fw::QuillLogger& logger) {
    const std::string marker = fmt::format("{}/drop_copy_gateway.{}.started", config.numbers_directory, config.trading_day);
    const bool day_started = file_exists(marker);
    if (!day_started) {
        std::ofstream marker_file(marker);
        if (!marker_file) {
            PUBSUB_LOG(logger, pubsub_itc_fw::FwLogLevel::Critical, "DropCopy: cannot write {} -- not starting", marker);
            return std::nullopt;
        }
        marker_file << "The drop copy service started trading day " << config.trading_day << ".\n";
    }
    std::vector<SessionNumbers> numbers(config.sessions.size());
    for (size_t index = 0; index < config.sessions.size(); ++index) {
        const std::string path = fmt::format("{}/{}.{}.numbers", config.numbers_directory, config.sessions[index].comp_id, config.trading_day);
        const auto [opened, error] = numbers[index].open(path, day_started ? SessionNumbers::WhenMissing::Refuse : SessionNumbers::WhenMissing::Create);
        if (!opened) {
            PUBSUB_LOG(logger, pubsub_itc_fw::FwLogLevel::Critical, "DropCopy: the file of numbers of drop copy session {}: {} -- not starting",
                       config.sessions[index].comp_id, error);
            return std::nullopt;
        }
    }
    return numbers;
}

} // namespaces

} // namespaces

namespace {

int run_program(int argc, char** argv) {
    if (pubsub_itc_fw::answer_hot_path_thread_count_query(argc, argv, drop_copy_gateway::DropCopy::hot_path_thread_count)) {
        return 0;
    }

    const std::optional<pubsub_itc_fw::ComponentArguments> arguments = pubsub_itc_fw::parse_component_arguments(argc, argv, "drop_copy_gateway", std::cerr);
    if (!arguments.has_value()) {
        return 1;
    }
    const std::string writable_error = pubsub_itc_fw::QuillLogger::ensure_log_file_writable(arguments->log_file);
    if (!writable_error.empty()) {
        std::cerr << "DropCopy: " << writable_error << "\n";
        return 1;
    }

    pubsub_itc_fw::QuillLogger::block_signals_before_construction();

    auto logger = std::make_unique<pubsub_itc_fw::QuillLogger>(arguments->log_file, pubsub_itc_fw::FileOpenMode{pubsub_itc_fw::FileOpenMode::Truncate},
                                                               pubsub_itc_fw::FwLogLevel::Info, pubsub_itc_fw::FwLogLevel::Info);
    pubsub_itc_fw::ApplicationAnnouncer::announce(*logger, "drop_copy_gateway");

    drop_copy_gateway::DropCopyConfiguration config;
    try {
        config = drop_copy_gateway::DropCopyConfigurationLoader::load(arguments->config_file);
    } catch (const pubsub_itc_fw::ConfigurationException& ex) {
        PUBSUB_LOG(*logger, pubsub_itc_fw::FwLogLevel::Error, "DropCopy: configuration error: {}", ex.what());
        return 1;
    }
    pubsub_itc_fw::log_settings_not_used(*logger, config.settings_not_used);
    config.trading_day = arguments->trading_day;
    PUBSUB_LOG(*logger, pubsub_itc_fw::FwLogLevel::Info, "DropCopy: started for trading day {}", arguments->trading_day);
    // A service started again after the end of its day has nothing to do (docs/venue/start_and_end_of_day.md, section 4.4).
    if (pubsub_itc_fw::TechnicalEventsSubscription::already_ended(config.last_state_file, config.trading_day)) {
        PUBSUB_LOG(*logger, pubsub_itc_fw::FwLogLevel::Info,
                   "DropCopy: {} says the end of trading day {} has been reached -- nothing to do, exiting for the end of day", config.last_state_file,
                   config.trading_day);
        return pubsub_itc_fw::Reactor::stopped_for_the_end_of_day_status;
    }
    logger->set_log_level(config.applog_level);
    logger->set_syslog_level(config.syslog_level);

    std::unordered_map<std::string, std::string> firm_of_comp_id;
    const auto [firms_read, firm_error] = drop_copy_gateway::DropCopyScope::read_firm_file(config.firm_file, firm_of_comp_id);
    if (!firms_read) {
        PUBSUB_LOG(*logger, pubsub_itc_fw::FwLogLevel::Critical, "DropCopy: {} -- not starting", firm_error);
        return 1;
    }
    drop_copy_gateway::DropCopyScope scope(config.sessions, firm_of_comp_id);

    std::optional<std::vector<drop_copy_gateway::SessionNumbers>> numbers = drop_copy_gateway::open_numbers(config, *logger);
    if (!numbers.has_value()) {
        return 1;
    }

    if (config.cpu_pinning_enabled) {
        const auto [masked, mask_error] = pubsub_itc_fw::apply_background_affinity(config.cpu_layout_file, config.cpu_layout_component);
        if (!masked) {
            PUBSUB_LOG(*logger, pubsub_itc_fw::FwLogLevel::Error, "CPU pinning: {}", mask_error);
            return 1;
        }
    }

    const drop_copy_gateway::DropCopy app{config, std::move(logger), std::move(scope), std::move(*numbers)};
    return app.run();
}

} // namespaces

int main(int argc, char* argv[]) {
    try {
        return run_program(argc, argv);
    } catch (const std::exception& error) {
        std::cerr << "DropCopy: fatal exception: " << error.what() << "\n";
        return 1;
    } catch (...) {
        std::cerr << "DropCopy: unknown fatal exception\n";
        return 1;
    }
}

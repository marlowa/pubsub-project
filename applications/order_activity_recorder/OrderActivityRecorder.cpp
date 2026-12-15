// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include "OrderActivityRecorder.hpp"
#include "OrderActivityRecorderConfigurationLoader.hpp"

#include <chrono>
#include <exception>
#include <iostream>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include <external_messaging/ExternalMessagingSystem.hpp>
#include <external_messaging/TestProducer.hpp>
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

namespace order_activity_recorder {

OrderActivityRecorder::OrderActivityRecorder(OrderActivityRecorderConfiguration config, std::unique_ptr<pubsub_itc_fw::QuillLogger> logger)
    : config_(std::move(config)), logger_(std::move(logger)) {
    reactor_configuration_.connect_timeout = std::chrono::seconds{5};
    reactor_configuration_.inactivity_check_interval_ = std::chrono::milliseconds{500};
    reactor_configuration_.shutdown_timeout_ = std::chrono::seconds{2};
    reactor_configuration_.cpu_pinning_enabled = config_.cpu_pinning_enabled;
    reactor_configuration_.cpu_pinning_reserve_cpu0 = config_.cpu_pinning_reserve_cpu0;
    reactor_configuration_.cpu_registry_shm_path = config_.cpu_registry_shm_path;
    reactor_configuration_.cpu_registry_lock_file = config_.cpu_registry_lock_file;
    reactor_configuration_.cpu_layout_file = config_.cpu_layout_file;
    reactor_configuration_.cpu_layout_component = config_.cpu_layout_component;
    // Linux allows a thread's name 15 characters.
    reactor_configuration_.thread_name = "recorderReactor";
    reactor_configuration_.metrics_configuration = config_.metrics_configuration;
    reactor_configuration_.connect_retry_warning_interval_ = config_.connect_retry_warning_interval;
    reactor_configuration_.command_allocator_configuration_.pool_name = "RecorderCommandPool";
    reactor_configuration_.command_allocator_configuration_.objects_per_pool = config_.command_queue_pool_objects_per_slab;
    reactor_configuration_.command_allocator_configuration_.initial_pools = config_.command_queue_pool_initial_slabs;
    reactor_configuration_.command_allocator_configuration_.handler_for_pool_exhausted = [this](void* /*context*/, int objects_per_pool) {
        PUBSUB_LOG(*logger_, pubsub_itc_fw::FwLogLevel::Error, "RecorderCommandPool exhausted: chaining new pool slab ({} objects)", objects_per_pool);
    };

    service_registry_.add(RecorderThread::publisher_primary_service,
                          pubsub_itc_fw::NetworkEndpointConfiguration{config_.publisher_primary_host, config_.publisher_primary_port},
                          pubsub_itc_fw::NetworkEndpointConfiguration{});
    if (config_.ha_enabled) {
        service_registry_.add(RecorderThread::publisher_secondary_service,
                              pubsub_itc_fw::NetworkEndpointConfiguration{config_.publisher_secondary_host, config_.publisher_secondary_port},
                              pubsub_itc_fw::NetworkEndpointConfiguration{});
    }
    const std::vector<std::string> technical_event_services = config_.technical_events.register_publishers(service_registry_);

    reactor_ = std::make_unique<pubsub_itc_fw::Reactor>(reactor_configuration_, service_registry_, *logger_);
    thread_ = pubsub_itc_fw::ApplicationThread::create<RecorderThread>(
        *logger_, *reactor_, config_, [this](external_messaging::ProducerReportSender sender) { return make_producer(sender); });
    reactor_->register_thread(thread_);

    for (const std::string& line : config_.external_messaging.describe()) {
        PUBSUB_LOG(*logger_, pubsub_itc_fw::FwLogLevel::Info, "OrderActivityRecorder: external messaging: {}", line);
    }
    PUBSUB_LOG(*logger_, pubsub_itc_fw::FwLogLevel::Info,
               "OrderActivityRecorder: execution reports read from {}:{}{}; technical events read from {} publisher(s)", config_.publisher_primary_host,
               config_.publisher_primary_port,
               config_.ha_enabled ? fmt::format(" and {}:{}", config_.publisher_secondary_host, config_.publisher_secondary_port) : std::string(),
               technical_event_services.size());
}

std::unique_ptr<external_messaging::ExternalMessagingProducerInterface> OrderActivityRecorder::make_producer(external_messaging::ProducerReportSender sender) {
    switch (config_.external_messaging.system) {
        case external_messaging::ExternalMessagingSystem::Test:
            PUBSUB_LOG_STR(*logger_, pubsub_itc_fw::FwLogLevel::Warning,
                           "OrderActivityRecorder: the external messaging system is the one for tests -- events are kept in this process's memory and reach "
                           "nobody");
            return std::make_unique<external_messaging::TestProducer>(test_system_, sender, config_.external_messaging.producer->producer_identity);
        case external_messaging::ExternalMessagingSystem::Kafka:
            break;
    }
    // The configuration loader refuses a system this build does not have.
    throw pubsub_itc_fw::ConfigurationException("OrderActivityRecorder: this build cannot publish to " +
                                                std::string(to_string(config_.external_messaging.system)));
}

int OrderActivityRecorder::run() const {
    PUBSUB_LOG_STR(*logger_, pubsub_itc_fw::FwLogLevel::Info, "OrderActivityRecorder: starting reactor");
    const int status = reactor_->run();
    reactor_->abort_if_thread_abandoned();
    return status;
}

} // namespaces

int main(int argc, char* argv[]) {
    if (pubsub_itc_fw::answer_hot_path_thread_count_query(argc, argv, order_activity_recorder::OrderActivityRecorder::hot_path_thread_count)) {
        return 0;
    }

    const std::optional<pubsub_itc_fw::ComponentArguments> arguments =
        pubsub_itc_fw::parse_component_arguments(argc, argv, "order_activity_recorder", std::cerr);
    if (!arguments.has_value()) {
        return 1;
    }
    const std::string writable_error = pubsub_itc_fw::QuillLogger::ensure_log_file_writable(arguments->log_file);
    if (!writable_error.empty()) {
        std::cerr << "OrderActivityRecorder: " << writable_error << "\n";
        return 1;
    }

    pubsub_itc_fw::QuillLogger::block_signals_before_construction();

    auto logger = std::make_unique<pubsub_itc_fw::QuillLogger>(arguments->log_file, pubsub_itc_fw::FileOpenMode{pubsub_itc_fw::FileOpenMode::Truncate},
                                                               pubsub_itc_fw::FwLogLevel::Info, pubsub_itc_fw::FwLogLevel::Info);
    pubsub_itc_fw::ApplicationAnnouncer::announce(*logger, "order_activity_recorder");

    order_activity_recorder::OrderActivityRecorderConfiguration config;
    try {
        config = order_activity_recorder::OrderActivityRecorderConfigurationLoader::load(arguments->config_file);
    } catch (const pubsub_itc_fw::ConfigurationException& ex) {
        PUBSUB_LOG(*logger, pubsub_itc_fw::FwLogLevel::Error, "OrderActivityRecorder: configuration error: {}", ex.what());
        return 1;
    }
    logger->set_log_level(config.applog_level);
    logger->set_syslog_level(config.syslog_level);

    if (config.cpu_pinning_enabled) {
        const auto [masked, mask_error] = pubsub_itc_fw::apply_background_affinity(config.cpu_layout_file, config.cpu_layout_component);
        if (!masked) {
            PUBSUB_LOG(*logger, pubsub_itc_fw::FwLogLevel::Error, "CPU pinning: {}", mask_error);
            return 1;
        }
    }

    try {
        const order_activity_recorder::OrderActivityRecorder app{config, std::move(logger)};
        return app.run();
    } catch (const std::exception& ex) {
        std::cerr << "OrderActivityRecorder: fatal exception: " << ex.what() << "\n";
        return 1;
    } catch (...) {
        std::cerr << "OrderActivityRecorder: unknown fatal exception\n";
        return 1;
    }
}

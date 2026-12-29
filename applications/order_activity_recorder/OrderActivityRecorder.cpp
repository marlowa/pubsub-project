// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include "OrderActivityRecorder.hpp"
#include "OrderActivityRecorderConfiguration.hpp"
#include "OrderActivityRecorderConfigurationLoader.hpp"
#include "RecorderThread.hpp"

#include <chrono>
#include <exception>
#include <iostream>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include <fmt/format.h>

#include <external_messaging/ProducerFactory.hpp>
#include <external_messaging/ProducerReportSender.hpp>
#include <external_messaging/SchemaRegistryStartupCheck.hpp>
#include <pubsub_itc_fw/ApplicationAnnouncer.hpp>
#include <pubsub_itc_fw/ApplicationThread.hpp>
#include <pubsub_itc_fw/ComponentArguments.hpp>
#include <pubsub_itc_fw/ConfigurationException.hpp>
#include <pubsub_itc_fw/CpuLayout.hpp>
#include <pubsub_itc_fw/FileOpenMode.hpp>
#include <pubsub_itc_fw/FwLogLevel.hpp>
#include <pubsub_itc_fw/HotPathThreadCount.hpp>
#include <pubsub_itc_fw/IdleTimeoutFlag.hpp>
#include <pubsub_itc_fw/LoggingMacros.hpp>
#include <pubsub_itc_fw/NetworkEndpointConfiguration.hpp>
#include <pubsub_itc_fw/ProtocolType.hpp>
#include <pubsub_itc_fw/QuillLogger.hpp>
#include <pubsub_itc_fw/SettingsNotUsed.hpp>
#include <pubsub_itc_fw/TestEventChannel.hpp>
#include <pubsub_itc_fw/ThreadID.hpp>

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
    if (config_.ha_enabled) {
        service_registry_.add(RecorderThread::peer_service, pubsub_itc_fw::NetworkEndpointConfiguration{config_.peer_host, config_.peer_port},
                              pubsub_itc_fw::NetworkEndpointConfiguration{});
        service_registry_.add(RecorderThread::arbiter_primary_service,
                              pubsub_itc_fw::NetworkEndpointConfiguration{config_.arbiter_primary_host, config_.arbiter_primary_port},
                              pubsub_itc_fw::NetworkEndpointConfiguration{});
        service_registry_.add(RecorderThread::arbiter_secondary_service,
                              pubsub_itc_fw::NetworkEndpointConfiguration{config_.arbiter_secondary_host, config_.arbiter_secondary_port},
                              pubsub_itc_fw::NetworkEndpointConfiguration{});
    }
    if (config_.test_events.enabled) {
        service_registry_.add(std::string(pubsub_itc_fw::TestEventChannel::service_name),
                              pubsub_itc_fw::NetworkEndpointConfiguration{config_.test_events.host, config_.test_events.port},
                              pubsub_itc_fw::NetworkEndpointConfiguration{});
    }

    reactor_ = std::make_unique<pubsub_itc_fw::Reactor>(reactor_configuration_, service_registry_, *logger_);
    // The RecorderThread is number 1.
    producer_factory_ = std::make_unique<external_messaging::ProducerFactory>(*logger_, *reactor_, config_.external_messaging, pubsub_itc_fw::ThreadID{2});
    thread_ = pubsub_itc_fw::ApplicationThread::create<RecorderThread>(
        *logger_, *reactor_, config_, [this](external_messaging::ProducerReportSender sender) { return producer_factory_->make(sender); });
    reactor_->register_thread(thread_);
    if (config_.ha_enabled) {
        reactor_->register_inbound_listener(pubsub_itc_fw::NetworkEndpointConfiguration{config_.peer_listen_host, config_.peer_listen_port},
                                            pubsub_itc_fw::ThreadID{1}, pubsub_itc_fw::ProtocolType{pubsub_itc_fw::ProtocolType::FrameworkPdu}, 0,
                                            pubsub_itc_fw::IdleTimeoutFlag{pubsub_itc_fw::IdleTimeoutFlag::BypassIdleTimeout});
    }

    for (const std::string& line : config_.external_messaging.describe()) {
        PUBSUB_LOG(*logger_, pubsub_itc_fw::FwLogLevel::Info, "OrderActivityRecorder: external messaging: {}", line);
    }
    PUBSUB_LOG(*logger_, pubsub_itc_fw::FwLogLevel::Info,
               "OrderActivityRecorder: execution reports read from {}:{}{}; technical events read from {} publisher(s)", config_.publisher_primary_host,
               config_.publisher_primary_port,
               config_.ha_enabled ? fmt::format(" and {}:{}", config_.publisher_secondary_host, config_.publisher_secondary_port) : std::string(),
               technical_event_services.size());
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
        pubsub_itc_fw::parse_replayable_component_arguments(argc, argv, "order_activity_recorder", "topic prefix", std::cerr);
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
    pubsub_itc_fw::log_settings_not_used(*logger, config.settings_not_used);
    logger->set_log_level(config.applog_level);
    logger->set_syslog_level(config.syslog_level);

    if (arguments->replay.has_value()) {
        // A replay publishes a day that has ended again, from a matching engine publisher started with --replay, to the topic
        // named with this prefix in front, while the venue is stopped (docs/pubsub/oar_external_stream.md, section 13.8). It
        // runs alone, so high availability is off for it.
        if (!config.external_messaging.kafka.has_value()) {
            PUBSUB_LOG_STR(
                *logger, pubsub_itc_fw::FwLogLevel::Error,
                "OrderActivityRecorder: refusing to replay -- --replay names a prefix for a Kafka topic, and this recorder does not publish to Kafka");
            return 1;
        }
        config.replay = true;
        config.ha_enabled = false;
        config.ha_role = "primary";
        config.external_messaging.kafka->topic_prefix = *arguments->replay + config.external_messaging.kafka->topic_prefix;
        PUBSUB_LOG(*logger, pubsub_itc_fw::FwLogLevel::Info,
                   "OrderActivityRecorder: started to publish trading day {} again, to the topics named with the prefix {}, without a lease, from the "
                   "matching engine publisher started to replay it",
                   arguments->trading_day, config.external_messaging.kafka->topic_prefix);
    }

    if (!config.ha_enabled && config.ha_role == "secondary") {
        PUBSUB_LOG_STR(
            *logger, pubsub_itc_fw::FwLogLevel::Error,
            "OrderActivityRecorder: refusing to start -- this venue has [ha] enabled = false in its environment, and this is the secondary instance: with "
            "high availability off only the primary of each pair runs. Start the primary, or set [ha] enabled = true and redeploy.");
        return 1;
    }

    const std::string schema_refusal = external_messaging::check_registered_schemas(
        *logger, config.external_messaging, order_activity_recorder::OrderActivityRecorderConfigurationLoader::published_topics());
    if (!schema_refusal.empty()) {
        PUBSUB_LOG(*logger, pubsub_itc_fw::FwLogLevel::Error, "OrderActivityRecorder: {}", schema_refusal);
        return 1;
    }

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

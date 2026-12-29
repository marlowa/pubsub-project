// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include "MatchingEnginePublisher.hpp"
#include "MatchingEnginePublisherConfiguration.hpp"
#include "MatchingEnginePublisherConfigurationLoader.hpp"
#include "MatchingEnginePublisherThread.hpp"

#include <exception>
#include <iostream>
#include <memory>
#include <optional>
#include <string>
#include <utility>

#include <pubsub_itc_fw/ApplicationAnnouncer.hpp>
#include <pubsub_itc_fw/ApplicationThread.hpp>
#include <pubsub_itc_fw/ComponentArguments.hpp>
#include <pubsub_itc_fw/ConfigurationException.hpp>
#include <pubsub_itc_fw/CpuLayout.hpp>
#include <pubsub_itc_fw/FileOpenMode.hpp>
#include <pubsub_itc_fw/FwLogLevel.hpp>
#include <pubsub_itc_fw/HotPathThreadCount.hpp>
#include <pubsub_itc_fw/LastStateFile.hpp>
#include <pubsub_itc_fw/LoggingMacros.hpp>
#include <pubsub_itc_fw/NetworkEndpointConfiguration.hpp>
#include <pubsub_itc_fw/ProtocolType.hpp>
#include <pubsub_itc_fw/QuillLogger.hpp>
#include <pubsub_itc_fw/Reactor.hpp>
#include <pubsub_itc_fw/SettingsNotUsed.hpp>
#include <pubsub_itc_fw/TestEventChannel.hpp>
#include <pubsub_itc_fw/ThreadID.hpp>

#include <venue_messages.hpp>

namespace matching_engine_publisher {

MatchingEnginePublisher::MatchingEnginePublisher(MatchingEnginePublisherConfiguration config, std::unique_ptr<pubsub_itc_fw::QuillLogger> logger)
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
    reactor_configuration_.thread_name = "mepReactor";
    reactor_configuration_.metrics_configuration = config_.metrics_configuration;
    reactor_configuration_.connect_retry_warning_interval_ = config_.connect_retry_warning_interval;
    reactor_configuration_.command_allocator_configuration_.pool_name = "MepCommandPool";
    reactor_configuration_.command_allocator_configuration_.objects_per_pool = config_.command_queue_pool_objects_per_slab;
    reactor_configuration_.command_allocator_configuration_.initial_pools = config_.command_queue_pool_initial_slabs;
    reactor_configuration_.command_allocator_configuration_.handler_for_pool_exhausted = [this](void*, int objects_per_pool) {
        PUBSUB_LOG(*logger_, pubsub_itc_fw::FwLogLevel::Error, "MepCommandPool exhausted: chaining new pool slab ({} objects)", objects_per_pool);
    };

    reactor_ = std::make_unique<pubsub_itc_fw::Reactor>(reactor_configuration_, service_registry_, *logger_);

    // Inbound listener: "orders" topic subscribers.
    reactor_->register_inbound_listener(pubsub_itc_fw::NetworkEndpointConfiguration{config_.listen_host, config_.orders_listen_port},
                                        pubsub_itc_fw::ThreadID{1}, pubsub_itc_fw::ProtocolType{pubsub_itc_fw::ProtocolType::FrameworkPdu}, 0,
                                        pubsub_itc_fw::IdleTimeoutFlag{pubsub_itc_fw::IdleTimeoutFlag::BypassIdleTimeout});

    // Inbound listener: "execution_reports" topic subscribers.
    reactor_->register_inbound_listener(pubsub_itc_fw::NetworkEndpointConfiguration{config_.listen_host, config_.execution_report_listen_port},
                                        pubsub_itc_fw::ThreadID{1}, pubsub_itc_fw::ProtocolType{pubsub_itc_fw::ProtocolType::FrameworkPdu}, 0,
                                        pubsub_itc_fw::IdleTimeoutFlag{pubsub_itc_fw::IdleTimeoutFlag::BypassIdleTimeout});

    // Inbound listener: "technical_events" topic subscribers.
    reactor_->register_inbound_listener(pubsub_itc_fw::NetworkEndpointConfiguration{config_.listen_host, config_.technical_events_listen_port},
                                        pubsub_itc_fw::ThreadID{1}, pubsub_itc_fw::ProtocolType{pubsub_itc_fw::ProtocolType::FrameworkPdu}, 0,
                                        pubsub_itc_fw::IdleTimeoutFlag{pubsub_itc_fw::IdleTimeoutFlag::BypassIdleTimeout});

    // Inbound listener: HA peer.
    if (config_.ha_enabled) {
        reactor_->register_inbound_listener(pubsub_itc_fw::NetworkEndpointConfiguration{config_.peer_listen_host, config_.peer_listen_port},
                                            pubsub_itc_fw::ThreadID{1}, pubsub_itc_fw::ProtocolType{pubsub_itc_fw::ProtocolType::FrameworkPdu}, 0,
                                            pubsub_itc_fw::IdleTimeoutFlag{pubsub_itc_fw::IdleTimeoutFlag::BypassIdleTimeout});
    }

    thread_ = pubsub_itc_fw::ApplicationThread::create<MatchingEnginePublisherThread>(*logger_, *reactor_, config_);
    reactor_->register_thread(thread_);

    // Outbound: sequencer WAL subscriber listeners.
    service_registry_.add("sequencer", pubsub_itc_fw::NetworkEndpointConfiguration{config_.sequencer_wal_host, config_.sequencer_wal_port},
                          pubsub_itc_fw::NetworkEndpointConfiguration{});
    service_registry_.add("sequencer_secondary",
                          pubsub_itc_fw::NetworkEndpointConfiguration{config_.sequencer_wal_secondary_host, config_.sequencer_wal_secondary_port},
                          pubsub_itc_fw::NetworkEndpointConfiguration{});

    // Outbound: HA.
    if (config_.ha_enabled) {
        service_registry_.add("peer", pubsub_itc_fw::NetworkEndpointConfiguration{config_.peer_host, config_.peer_port},
                              pubsub_itc_fw::NetworkEndpointConfiguration{});
        service_registry_.add("arbiter_primary", pubsub_itc_fw::NetworkEndpointConfiguration{config_.arbiter_primary_host, config_.arbiter_primary_port},
                              pubsub_itc_fw::NetworkEndpointConfiguration{});
        service_registry_.add("arbiter_secondary", pubsub_itc_fw::NetworkEndpointConfiguration{config_.arbiter_secondary_host, config_.arbiter_secondary_port},
                              pubsub_itc_fw::NetworkEndpointConfiguration{});
    }

    // Outbound: the test's event listener, only when a test started this publisher with a [test_events] section.
    if (config_.test_events.enabled) {
        service_registry_.add(std::string(pubsub_itc_fw::TestEventChannel::service_name),
                              pubsub_itc_fw::NetworkEndpointConfiguration{config_.test_events.host, config_.test_events.port},
                              pubsub_itc_fw::NetworkEndpointConfiguration{});
    }

    PUBSUB_LOG(*logger_, pubsub_itc_fw::FwLogLevel::Info,
               "MatchingEnginePublisher: orders={}:{} er={}:{} technical_events={}:{} sequencer_wal={}:{} sequencer_wal_secondary={}:{} instance_id={}",
               config_.listen_host, config_.orders_listen_port, config_.listen_host, config_.execution_report_listen_port, config_.listen_host,
               config_.technical_events_listen_port, config_.sequencer_wal_host, config_.sequencer_wal_port, config_.sequencer_wal_secondary_host,
               config_.sequencer_wal_secondary_port, config_.instance_id);
}

int MatchingEnginePublisher::run() const {
    PUBSUB_LOG_STR(*logger_, pubsub_itc_fw::FwLogLevel::Info, "MatchingEnginePublisher: starting reactor");
    const int status = reactor_->run();
    // Does not return if shutdown had to abandon a thread that would not stop: returning
    // would run the exit handlers and destroy state that thread is still using, which is
    // how a sequencer segfaulted on 2026-08-21. See docs/bug_list.md, BUG-0057.
    reactor_->abort_if_thread_abandoned();
    return status;
}

} // namespaces

int main(int argc, char* argv[]) {
    if (pubsub_itc_fw::answer_hot_path_thread_count_query(argc, argv, matching_engine_publisher::MatchingEnginePublisher::hot_path_thread_count)) {
        return 0;
    }

    const std::optional<pubsub_itc_fw::ComponentArguments> arguments =
        pubsub_itc_fw::parse_replayable_component_arguments(argc, argv, "matching_engine_publisher", "directory of a copy of the archived WAL", std::cerr);
    if (!arguments.has_value()) {
        return 1;
    }
    const std::string& log_file = arguments->log_file;
    const std::string& config_file = arguments->config_file;

    const std::string writable_error = pubsub_itc_fw::QuillLogger::ensure_log_file_writable(log_file);
    if (!writable_error.empty()) {
        std::cerr << "MatchingEnginePublisher: " << writable_error << "\n";
        return 1;
    }

    pubsub_itc_fw::QuillLogger::block_signals_before_construction();

    auto logger = std::make_unique<pubsub_itc_fw::QuillLogger>(log_file, pubsub_itc_fw::FileOpenMode{pubsub_itc_fw::FileOpenMode::Truncate},
                                                               pubsub_itc_fw::FwLogLevel::Info, pubsub_itc_fw::FwLogLevel::Info);
    pubsub_itc_fw::ApplicationAnnouncer::announce(*logger, "matching_engine_publisher");

    matching_engine_publisher::MatchingEnginePublisherConfiguration config;
    try {
        config = matching_engine_publisher::MatchingEnginePublisherConfigurationLoader::load(config_file);
    } catch (const pubsub_itc_fw::ConfigurationException& ex) {
        PUBSUB_LOG(*logger, pubsub_itc_fw::FwLogLevel::Error, "MatchingEnginePublisher: configuration error: {}", ex.what());
        return 1;
    }
    pubsub_itc_fw::log_settings_not_used(*logger, config.settings_not_used);

    config.trading_day = arguments->trading_day;
    if (arguments->replay.has_value()) {
        // A replay publishes a day that has ended again, from a copy of its archived WAL, while the venue is stopped
        // (docs/pubsub/oar_external_stream.md, section 13.8). It runs alone, so high availability is off for it, and it does
        // not read the last-state file, which says the day is over.
        config.replay = true;
        config.wal_directory = *arguments->replay;
        if (config.replay_execution_reports_per_second > 0) {
            // The copy is read from, and the records are written at the rate into a new WAL beside it, which is what the
            // recorder is given.
            config.replay_source_directory = *arguments->replay;
            config.wal_directory = *arguments->replay + ".paced";
        }
        config.ha_enabled = false;
        config.ha_role = "primary";
        PUBSUB_LOG(*logger, pubsub_itc_fw::FwLogLevel::Info, "MatchingEnginePublisher: started to publish trading day {} again, from the WAL in {}",
                   arguments->trading_day, config.wal_directory);
        if (!config.recorder_backlog_enabled) {
            PUBSUB_LOG_STR((*logger), pubsub_itc_fw::FwLogLevel::Error,
                           "MatchingEnginePublisher: refusing to replay -- this environment does not run the order activity recorder ([recorder_backlog] "
                           "enabled is false), and a replay exists only to give the recorder a day again");
            return 1;
        }
    } else {
        PUBSUB_LOG(*logger, pubsub_itc_fw::FwLogLevel::Info, "MatchingEnginePublisher: started for trading day {}", arguments->trading_day);
    }
    // A publisher started again after the end of its day has nothing to do: it exits at once for the end of day
    // (docs/venue/start_and_end_of_day.md, section 4.4).
    if (!config.replay && pubsub_itc_fw::LastStateFile(config.last_state_file, config.trading_day)
                              .says(pubsub_itc_fw_app::to_string(pubsub_itc_fw_app::TradingPhase::EndOfDayEnd))) {
        PUBSUB_LOG(*logger, pubsub_itc_fw::FwLogLevel::Info,
                   "MatchingEnginePublisher: {} says the end of trading day {} has been reached -- nothing to do, exiting for the end of day",
                   config.last_state_file, config.trading_day);
        return pubsub_itc_fw::Reactor::stopped_for_the_end_of_day_status;
    }
    logger->set_log_level(config.applog_level);
    logger->set_syslog_level(config.syslog_level);

    // With high availability off only the primary of each pair runs. A secondary started then would be an instance that
    // nothing sends anything to: the venue would accept members' orders and answer none of them. So it refuses, as the
    // arbiter and the witness do, and says why (R-0163; docs/bug_list.md, BUG-0061).
    if (!config.ha_enabled && config.ha_role == "secondary") {
        // TEST CONTRACT -- ha_test.py matches "refusing to start" and "[ha] enabled = false" (scenarios 46 and 47).
        PUBSUB_LOG_STR(
            (*logger), pubsub_itc_fw::FwLogLevel::Error,
            "MatchingEnginePublisher: refusing to start -- this venue has [ha] enabled = false in its environment, and this is the secondary instance: with "
            "high availability off only the primary of each pair runs. Start the primary, or set [ha] enabled = true and redeploy.");
        return 1;
    }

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

    try {
        const matching_engine_publisher::MatchingEnginePublisher app{config, std::move(logger)};
        return app.run();
    } catch (const std::exception& ex) {
        std::cerr << "MatchingEnginePublisher: fatal exception: " << ex.what() << "\n";
        return 1;
    } catch (...) {
        std::cerr << "MatchingEnginePublisher: unknown fatal exception\n";
        return 1;
    }
}

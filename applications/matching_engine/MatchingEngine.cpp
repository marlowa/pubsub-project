// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include "MatchingEngine.hpp"
#include "MatchingEngineConfiguration.hpp"
#include "MatchingEngineConfigurationLoader.hpp"
#include "MatchingEngineThread.hpp"

#include <chrono>
#include <cstddef>
#include <exception>
#include <iostream>
#include <memory>
#include <optional>
#include <utility>

#include <pubsub_itc_fw/ApplicationAnnouncer.hpp>
#include <pubsub_itc_fw/ApplicationThread.hpp>
#include <pubsub_itc_fw/ComponentArguments.hpp>
#include <pubsub_itc_fw/ConfigurationException.hpp>
#include <pubsub_itc_fw/CpuLayout.hpp>
#include <pubsub_itc_fw/FileOpenMode.hpp>
#include <pubsub_itc_fw/FwLogLevel.hpp>
#include <pubsub_itc_fw/HotPathThreadCount.hpp>
#include <pubsub_itc_fw/IdleTimeoutFlag.hpp>
#include <pubsub_itc_fw/LastStateFile.hpp>
#include <pubsub_itc_fw/LoggingMacros.hpp>
#include <pubsub_itc_fw/NetworkEndpointConfiguration.hpp>
#include <pubsub_itc_fw/ProtocolType.hpp>
#include <pubsub_itc_fw/QuillLogger.hpp>
#include <pubsub_itc_fw/Reactor.hpp>
#include <pubsub_itc_fw/SettingsNotUsed.hpp>
#include <pubsub_itc_fw/TestEventChannel.hpp>
#include <pubsub_itc_fw/ThreadID.hpp>
#include <pubsub_itc_fw/TradingDayOfFile.hpp>

#include <venue_messages.hpp>

namespace matching_engine {

MatchingEngine::MatchingEngine(MatchingEngineConfiguration config, std::unique_ptr<pubsub_itc_fw::QuillLogger> logger)
    : config_(std::move(config)), logger_(std::move(logger)) {
    reactor_configuration_.connect_timeout = std::chrono::seconds{5};
    reactor_configuration_.socket_maximum_inactivity_interval_ = std::chrono::seconds{600};
    reactor_configuration_.inactivity_check_interval_ = std::chrono::milliseconds{500};
    reactor_configuration_.shutdown_timeout_ = std::chrono::seconds{2};
    reactor_configuration_.cpu_pinning_enabled = config_.cpu_pinning_enabled;
    reactor_configuration_.cpu_pinning_reserve_cpu0 = config_.cpu_pinning_reserve_cpu0;
    reactor_configuration_.cpu_registry_shm_path = config_.cpu_registry_shm_path;
    reactor_configuration_.cpu_registry_lock_file = config_.cpu_registry_lock_file;
    reactor_configuration_.cpu_layout_file = config_.cpu_layout_file;
    reactor_configuration_.cpu_layout_component = config_.cpu_layout_component;
    reactor_configuration_.thread_name = "meReactor";
    reactor_configuration_.metrics_configuration = config_.metrics_configuration;
    reactor_configuration_.connect_retry_warning_interval_ = config_.connect_retry_warning_interval;
    // The reactor starts without looking for work before sleeping: the engine thread turns the configured time on when the
    // instance leads, and off again when it does not (MatchingEngineThread::keep_looking_for_work_while_leading).
    reactor_configuration_.spin_before_block = std::chrono::microseconds{0};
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
    reactor_configuration_.command_allocator_configuration_.pool_name = "MatchingEngineCommandPool";
    reactor_configuration_.command_allocator_configuration_.objects_per_pool = config_.command_queue_pool_objects_per_slab;
    reactor_configuration_.command_allocator_configuration_.initial_pools = config_.command_queue_pool_initial_slabs;
    reactor_configuration_.command_allocator_configuration_.handler_for_pool_exhausted = [this](void* /*context*/, int objects_per_pool) {
        PUBSUB_LOG(*logger_, pubsub_itc_fw::FwLogLevel::Error, "MatchingEngineCommandPool exhausted: chaining new pool slab ({} objects)", objects_per_pool);
    };

    reactor_ = std::make_unique<pubsub_itc_fw::Reactor>(reactor_configuration_, service_registry_, *logger_);

    // Nothing here branches on the configured role: both instances listen for their peer and both dial it.

    // Both roles listen for sequenced order PDUs on the order port. The primary
    // processes them immediately; the secondary discards them while in FOLLOWER
    // mode and only begins processing once promoted (Slice C+D). Pre-warming this
    // listener means the sequencer's connection is already established when the
    // secondary is promoted, so WAL reconciliation can begin without a connect delay.
    //
    // BypassIdleTimeout because being idle is what this connection does. On the secondary the
    // sequencer's connection carries no orders at all until promotion, so the inactivity
    // reaper would close it on schedule and undo the pre-warming above -- leaving the link to
    // be established at the one moment it is needed. On the primary the same listener is busy,
    // so the flag costs nothing there.
    reactor_->register_inbound_listener(pubsub_itc_fw::NetworkEndpointConfiguration{config_.listen_host, config_.listen_port}, pubsub_itc_fw::ThreadID{1},
                                        pubsub_itc_fw::ProtocolType{pubsub_itc_fw::ProtocolType::FrameworkPdu}, 0,
                                        pubsub_itc_fw::IdleTimeoutFlag{pubsub_itc_fw::IdleTimeoutFlag::BypassIdleTimeout});

    if (config_.ha_enabled) {
        // Both roles listen for their peer, as both dial it ([peer]): the link carries the lease requests and grants
        // between the pair, the role announcements and the settings check, in both directions, and with only one
        // direction held a failover would leave the instance that needs it with no connection to its peer.
        //
        // Exempt from the idle timeout, so that a quiet spell never costs the pair the link their leases travel on.
        reactor_->register_inbound_listener(pubsub_itc_fw::NetworkEndpointConfiguration{config_.peer_listen_host, config_.peer_listen_port},
                                            pubsub_itc_fw::ThreadID{1}, pubsub_itc_fw::ProtocolType{pubsub_itc_fw::ProtocolType::FrameworkPdu}, 0,
                                            pubsub_itc_fw::IdleTimeoutFlag{pubsub_itc_fw::IdleTimeoutFlag::BypassIdleTimeout});
    }

    matching_engine_thread_ = pubsub_itc_fw::ApplicationThread::create<MatchingEngineThread>(*logger_, *reactor_, config_);

    reactor_->register_thread(matching_engine_thread_);

    // Both roles connect outbound to the sequencers' listeners for reports. The leader sends its reports on them; the
    // follower holds them so that the reports it kept go at once when it takes the lead.
    service_registry_.add("sequencer_execution_report",
                          pubsub_itc_fw::NetworkEndpointConfiguration{config_.sequencer_execution_report_host, config_.sequencer_execution_report_port},
                          pubsub_itc_fw::NetworkEndpointConfiguration{});
    service_registry_.add(
        "sequencer_execution_report_secondary",
        pubsub_itc_fw::NetworkEndpointConfiguration{config_.sequencer_execution_report_secondary_host, config_.sequencer_execution_report_secondary_port},
        pubsub_itc_fw::NetworkEndpointConfiguration{});

    if (config_.ha_enabled) {
        // Both roles dial their peer's listener, and both listen on their own, so a role change needs no connection
        // work.
        service_registry_.add("me_peer", pubsub_itc_fw::NetworkEndpointConfiguration{config_.peer_host, config_.peer_port},
                              pubsub_itc_fw::NetworkEndpointConfiguration{});

        // Both roles connect to the arbiter pool. The primary heartbeats the
        // arbiter to hold its lease; the secondary uses these connections to
        // request arbitration on primary loss.
        service_registry_.add("arbiter_primary", pubsub_itc_fw::NetworkEndpointConfiguration{config_.arbiter_primary_host, config_.arbiter_primary_port},
                              pubsub_itc_fw::NetworkEndpointConfiguration{});
        service_registry_.add("arbiter_secondary", pubsub_itc_fw::NetworkEndpointConfiguration{config_.arbiter_secondary_host, config_.arbiter_secondary_port},
                              pubsub_itc_fw::NetworkEndpointConfiguration{});
    }
    // Only when a test started this instance and gave it somewhere to send test events.
    if (config_.test_events.enabled) {
        service_registry_.add(std::string(pubsub_itc_fw::TestEventChannel::service_name),
                              pubsub_itc_fw::NetworkEndpointConfiguration{config_.test_events.host, config_.test_events.port},
                              pubsub_itc_fw::NetworkEndpointConfiguration{});
    }

    PUBSUB_LOG(*logger_, pubsub_itc_fw::FwLogLevel::Info, "MatchingEngine: listening for sequenced PDUs on {}:{}", config_.listen_host, config_.listen_port);
    PUBSUB_LOG(*logger_, pubsub_itc_fw::FwLogLevel::Info, "MatchingEngine: primary ER connection to sequencer at {}:{}",
               config_.sequencer_execution_report_host, config_.sequencer_execution_report_port);
    PUBSUB_LOG(*logger_, pubsub_itc_fw::FwLogLevel::Info, "MatchingEngine: secondary ER connection to sequencer at {}:{}",
               config_.sequencer_execution_report_secondary_host, config_.sequencer_execution_report_secondary_port);
    if (config_.ha_enabled) {
        PUBSUB_LOG(*logger_, pubsub_itc_fw::FwLogLevel::Info,
                   "MatchingEngine: HA link to the peer engine -- listening on {}:{} and dialling the peer at {}:{} (both held)", config_.peer_listen_host,
                   config_.peer_listen_port, config_.peer_host, config_.peer_port);
        PUBSUB_LOG(*logger_, pubsub_itc_fw::FwLogLevel::Info, "MatchingEngine: HA arbiter pool at {}:{} and {}:{} (instance_id={})",
                   config_.arbiter_primary_host, config_.arbiter_primary_port, config_.arbiter_secondary_host, config_.arbiter_secondary_port,
                   config_.instance_id);
    }
}

int MatchingEngine::run() {
    PUBSUB_LOG_STR(*logger_, pubsub_itc_fw::FwLogLevel::Info, "MatchingEngine: starting reactor");
    const int status = reactor_->run();
    // Does not return if shutdown had to abandon a thread that would not stop: returning
    // would run the exit handlers and destroy state that thread is still using, which is
    // how a sequencer segfaulted on 2026-08-21. See docs/bug_list.md, BUG-0057.
    reactor_->abort_if_thread_abandoned();
    return status;
}

} // namespaces

int main(int argc, char* argv[]) {
    if (pubsub_itc_fw::answer_hot_path_thread_count_query(argc, argv, matching_engine::MatchingEngine::hot_path_thread_count)) {
        return 0;
    }

    const std::optional<pubsub_itc_fw::ComponentArguments> arguments = pubsub_itc_fw::parse_component_arguments(argc, argv, "matching_engine", std::cerr);
    if (!arguments.has_value()) {
        return 1;
    }
    const std::string& log_file = arguments->log_file;
    const std::string& config_file = arguments->config_file;

    const std::string writable_error = pubsub_itc_fw::QuillLogger::ensure_log_file_writable(log_file);
    if (!writable_error.empty()) {
        std::cerr << "MatchingEngine: " << writable_error << "\n";
        return 1;
    }

    pubsub_itc_fw::QuillLogger::block_signals_before_construction();

    auto logger = std::make_unique<pubsub_itc_fw::QuillLogger>(log_file, pubsub_itc_fw::FileOpenMode{pubsub_itc_fw::FileOpenMode::Truncate},
                                                               pubsub_itc_fw::FwLogLevel::Info, pubsub_itc_fw::FwLogLevel::Info);
    pubsub_itc_fw::ApplicationAnnouncer::announce(*logger, "matching_engine");

    matching_engine::MatchingEngineConfiguration config;
    try {
        config = matching_engine::MatchingEngineConfigurationLoader::load(config_file);
    } catch (const pubsub_itc_fw::ConfigurationException& ex) {
        PUBSUB_LOG(*logger, pubsub_itc_fw::FwLogLevel::Error, "MatchingEngine: configuration error: {}", ex.what());
        return 1;
    }
    pubsub_itc_fw::log_settings_not_used(*logger, config.settings_not_used);

    config.trading_day = arguments->trading_day;
    PUBSUB_LOG(*logger, pubsub_itc_fw::FwLogLevel::Info, "MatchingEngine: started for trading day {}", arguments->trading_day);

    // Every file the matching engine writes during a trading day records the day, and one left from another day is never taken for a
    // restart of this one (docs/venue/start_and_end_of_day.md, section 5; BUG-0137).
    // TEST CONTRACT -- ha_test.py matches "refusing to start" and "trading day" in this Error.
    const std::string another_day = pubsub_itc_fw::files_of_another_day(
        config.trading_day, {{config.epoch_state_file, pubsub_itc_fw::recorded_trading_day(config.epoch_state_file)},
                             {config.epoch_state_file + ".lease_promise", pubsub_itc_fw::recorded_trading_day(config.epoch_state_file + ".lease_promise")}});
    if (!another_day.empty()) {
        PUBSUB_LOG(*logger, pubsub_itc_fw::FwLogLevel::Error,
                   "MatchingEngine: refusing to start for trading day {} -- {}. The matching engine leaves them as they are: {}", config.trading_day,
                   another_day, pubsub_itc_fw::another_days_files_remedy);
        return 1;
    }
    // An engine started again after the end of its day has nothing to do: it exits at once for the end of day, and its
    // launcher archives what of its files is still present (docs/venue/start_and_end_of_day.md, section 4.2, decisions 5
    // and 8).
    if (pubsub_itc_fw::LastStateFile(config.last_state_file, config.trading_day)
            .says(pubsub_itc_fw_app::to_string(pubsub_itc_fw_app::TradingPhase::EndOfDayEnd))) {
        PUBSUB_LOG(*logger, pubsub_itc_fw::FwLogLevel::Info,
                   "MatchingEngine: {} says the end of trading day {} has been reached -- nothing to do, exiting for the end of day", config.last_state_file,
                   config.trading_day);
        return pubsub_itc_fw::Reactor::stopped_for_the_end_of_day_status;
    }
    logger->set_log_level(config.applog_level);
    logger->set_syslog_level(config.syslog_level);

    // With high availability off only the primary of each pair runs. A secondary started then would be an instance that
    // nothing sends anything to: the venue would accept members' orders and answer none of them. So it refuses, as the
    // arbiter and the witness do, and says why (R-0163; docs/bug_list.md, BUG-0061).
    if (!config.ha_enabled && config.ha_role == "secondary") {
        // TEST CONTRACT -- ha_test.py matches "refusing to start" and "[ha] enabled = false" (scenarios 46 and 47).
        PUBSUB_LOG_STR(*logger, pubsub_itc_fw::FwLogLevel::Error,
                       "MatchingEngine: refusing to start -- this venue has [ha] enabled = false in its environment, and this is the secondary instance: with "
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
        matching_engine::MatchingEngine app{config, std::move(logger)};
        return app.run();
    } catch (const std::exception& ex) {
        std::cerr << "MatchingEngine: fatal exception: " << ex.what() << "\n";
        return 1;
    } catch (...) {
        std::cerr << "MatchingEngine: unknown fatal exception\n";
        return 1;
    }
}

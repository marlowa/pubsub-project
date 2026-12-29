// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

// The arbiter program: reads its configuration and runs the library's Arbiter, which is the voting
// service described in docs/venue/arbiter.md.

#include <exception>
#include <iostream>
#include <memory>
#include <optional>
#include <string>
#include <utility>

#include "Arbiter.hpp"
#include "ArbiterConfiguration.hpp"
#include "ArbiterConfigurationLoader.hpp"
#include <pubsub_itc_fw/ApplicationAnnouncer.hpp>
#include <pubsub_itc_fw/ComponentArguments.hpp>
#include <pubsub_itc_fw/ConfigurationException.hpp>
#include <pubsub_itc_fw/CpuLayout.hpp>
#include <pubsub_itc_fw/FileOpenMode.hpp>
#include <pubsub_itc_fw/FwLogLevel.hpp>
#include <pubsub_itc_fw/LoggingMacros.hpp>
#include <pubsub_itc_fw/QuillLogger.hpp>
#include <pubsub_itc_fw/Reactor.hpp>
#include <pubsub_itc_fw/SettingsNotUsed.hpp>
#include <pubsub_itc_fw/TechnicalEventsSubscription.hpp>
#include <pubsub_itc_fw/TradingDayOfFile.hpp>

int main(int argc, char* argv[]) {
    const std::optional<pubsub_itc_fw::ComponentArguments> arguments = pubsub_itc_fw::parse_component_arguments(argc, argv, "arbiter", std::cerr);
    if (!arguments.has_value()) {
        return 1;
    }
    const std::string& log_file = arguments->log_file;
    const std::string& config_file = arguments->config_file;

    const std::string writable_error = pubsub_itc_fw::QuillLogger::ensure_log_file_writable(log_file);
    if (!writable_error.empty()) {
        std::cerr << "Arbiter: " << writable_error << "\n";
        return 1;
    }

    pubsub_itc_fw::QuillLogger::block_signals_before_construction();

    auto logger = std::make_unique<pubsub_itc_fw::QuillLogger>(log_file, pubsub_itc_fw::FileOpenMode{pubsub_itc_fw::FileOpenMode::Truncate},
                                                               pubsub_itc_fw::FwLogLevel::Info, pubsub_itc_fw::FwLogLevel::Info);
    pubsub_itc_fw::ApplicationAnnouncer::announce(*logger, "arbiter");

    arbiter::ArbiterConfiguration config;
    try {
        config = arbiter::ArbiterConfigurationLoader::load(config_file);
    } catch (const pubsub_itc_fw::ConfigurationException& ex) {
        PUBSUB_LOG(*logger, pubsub_itc_fw::FwLogLevel::Error, "Arbiter: configuration error: {}", ex.what());
        return 1;
    }
    pubsub_itc_fw::log_settings_not_used(*logger, config.settings_not_used);

    config.trading_day = arguments->trading_day;
    PUBSUB_LOG(*logger, pubsub_itc_fw::FwLogLevel::Info, "Arbiter: started for trading day {}", arguments->trading_day);
    // A arbiter started again after the end of its day has nothing to do: it exits at once for the end of day
    // (docs/venue/start_and_end_of_day.md, section 4.4).
    if (pubsub_itc_fw::TechnicalEventsSubscription::already_ended(config.last_state_file, config.trading_day)) {
        PUBSUB_LOG(*logger, pubsub_itc_fw::FwLogLevel::Info,
                   "Arbiter: {} says the end of trading day {} has been reached -- nothing to do, exiting for the end of day", config.last_state_file,
                   config.trading_day);
        return pubsub_itc_fw::Reactor::stopped_for_the_end_of_day_status;
    }

    // Every file the arbiter writes during a trading day records the day, and one left from another day is never taken for a
    // restart of this one (docs/venue/start_and_end_of_day.md, section 5; BUG-0137).
    // TEST CONTRACT -- ha_test.py matches "refusing to start" and "trading day" in this Error.
    const std::string another_day = pubsub_itc_fw::files_of_another_day(
        config.trading_day,
        {{config.lease_promise_file, config.lease_promise_file.empty() ? std::nullopt : pubsub_itc_fw::recorded_trading_day(config.lease_promise_file)},
         {config.lease_promise_file + ".component_statements",
          config.lease_promise_file.empty() ? std::nullopt : pubsub_itc_fw::recorded_trading_day(config.lease_promise_file + ".component_statements")}});
    if (!another_day.empty()) {
        PUBSUB_LOG(*logger, pubsub_itc_fw::FwLogLevel::Error, "Arbiter: refusing to start for trading day {} -- {}. The arbiter leaves them as they are: {}",
                   config.trading_day, another_day, pubsub_itc_fw::another_days_files_remedy);
        return 1;
    }
    logger->set_log_level(config.applog_level);
    logger->set_syslog_level(config.syslog_level);

    // Refuse to run in a venue that has disowned high availability. Not launching this component
    // is what devenv.py already does; refusing is what protects the case it does not cover -- a
    // hand-started process, or a supervisor with a stale manifest. With high availability off there is one instance of everything and no role to assign.
    //
    // An operator who sees arbiter running will believe the venue has the mechanism it
    // names. Being present and idle is the failure worth preventing here, not being absent.
    // See docs/bug_list.md, BUG-0061.
    if (!config.ha_enabled) {
        // TEST CONTRACT -- ha_test.py matches this text (scenarios 44 and 45), because what it checks is that an operator is told why.
        PUBSUB_LOG_STR(*logger, pubsub_itc_fw::FwLogLevel::Error,
                       "Arbiter: refusing to start -- this venue has [ha] enabled = false in its environment, so there is nothing to "
                       "arbitrate. Set [ha] enabled = true and redeploy, or do not start this component.");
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
        const arbiter::Arbiter app{config, std::move(logger)};
        return app.run();
    } catch (const std::exception& ex) {
        std::cerr << "Arbiter: fatal exception: " << ex.what() << "\n";
        return 1;
    } catch (...) {
        std::cerr << "Arbiter: unknown fatal exception\n";
        return 1;
    }
}

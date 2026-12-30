// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include "Sequencer.hpp"
#include "EngineRecordFromWal.hpp"
#include "EngineRoutedStamp.hpp"
#include "FullyReportedThrough.hpp"
#include "PublisherRecordFromWal.hpp"
#include "SequencerConfiguration.hpp"
#include "SequencerConfigurationLoader.hpp"
#include "SequencerThread.hpp"
#include "WithholdFromCatchUp.hpp"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <iostream>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <pubsub_itc_fw/AllocatorConfiguration.hpp>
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
#include <pubsub_itc_fw/QueueConfiguration.hpp>
#include <pubsub_itc_fw/QuillLogger.hpp>
#include <pubsub_itc_fw/Reactor.hpp>
#include <pubsub_itc_fw/SettingsNotUsed.hpp>
#include <pubsub_itc_fw/TestEventChannel.hpp>
#include <pubsub_itc_fw/ThreadID.hpp>
#include <pubsub_itc_fw/TlsListenerConfiguration.hpp>
#include <pubsub_itc_fw/TradingDayOfFile.hpp>
#include <pubsub_itc_fw/WalEntryContents.hpp>
#include <pubsub_itc_fw/WalFollowing.hpp>
#include <pubsub_itc_fw/WalReadingThread.hpp>

#include <venue_messages.hpp>

#include <replication_messages.hpp>

namespace sequencer {

Sequencer::Sequencer(SequencerConfiguration config, std::unique_ptr<pubsub_itc_fw::QuillLogger> logger)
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
    reactor_configuration_.thread_name = "seqReactor";
    reactor_configuration_.metrics_configuration = config_.metrics_configuration;
    reactor_configuration_.connect_retry_warning_interval_ = config_.connect_retry_warning_interval;
    reactor_configuration_.spin_before_block = config_.reactor_spin_before_block;
    // Left at the framework's default unless the deployed file named a number of its own.
    if (config_.reactor_quiet_spins_between_polls >= 0) {
        reactor_configuration_.quiet_spins_between_polls = config_.reactor_quiet_spins_between_polls;
    }
    reactor_configuration_.command_allocator_configuration_.pool_name = "SequencerCommandPool";
    reactor_configuration_.command_allocator_configuration_.objects_per_pool = config_.command_queue_pool_objects_per_slab;
    reactor_configuration_.command_allocator_configuration_.initial_pools = config_.command_queue_pool_initial_slabs;
    reactor_configuration_.command_allocator_configuration_.handler_for_pool_exhausted = [this](void* /*context*/, int objects_per_pool) {
        PUBSUB_LOG(*logger_, pubsub_itc_fw::FwLogLevel::Error, "SequencerCommandPool exhausted: chaining new pool slab ({} objects)", objects_per_pool);
    };

    reactor_ = std::make_unique<pubsub_itc_fw::Reactor>(reactor_configuration_, service_registry_, *logger_);

    // Inbound PDU listener for order PDUs from gateways.
    // Exempt from idle timeout: the gateway connection is long-lived and may be
    // legitimately quiet during periods of low order flow.
    reactor_->register_inbound_listener(pubsub_itc_fw::NetworkEndpointConfiguration{config_.listen_host, config_.listen_port}, pubsub_itc_fw::ThreadID{1},
                                        pubsub_itc_fw::ProtocolType{pubsub_itc_fw::ProtocolType::FrameworkPdu}, 0,
                                        pubsub_itc_fw::IdleTimeoutFlag{pubsub_itc_fw::IdleTimeoutFlag::BypassIdleTimeout});

    // Inbound PDU listener for ExecutionReport PDUs from the matching engine.
    // Exempt from idle timeout: the ME connection is long-lived and quiet between bursts.
    reactor_->register_inbound_listener(pubsub_itc_fw::NetworkEndpointConfiguration{config_.execution_report_listen_host, config_.execution_report_listen_port},
                                        pubsub_itc_fw::ThreadID{1}, pubsub_itc_fw::ProtocolType{pubsub_itc_fw::ProtocolType::FrameworkPdu}, 0,
                                        pubsub_itc_fw::IdleTimeoutFlag{pubsub_itc_fw::IdleTimeoutFlag::BypassIdleTimeout});

    // Inbound PDU listener for the messages of the other sequencer of the pair.
    // Exempt from idle timeout: the peer connection is long-lived; heartbeats are
    // application-level and do not produce TCP data on every interval.
    //
    // Not opened at all with high availability off, and the reason is not tidiness. The loader
    // reads peer.* only when ha_enabled is true, so with it false peer_listen_port keeps its
    // struct default -- and two instances started on one host then both try to bind that same
    // default and the second dies with "Address already in use". A sequencer with no peer has
    // nothing to listen for. Found by ha_test.py scenario 47; see docs/bug_list.md, BUG-0061.
    if (config_.ha_enabled) {
        reactor_->register_inbound_listener(pubsub_itc_fw::NetworkEndpointConfiguration{config_.peer_listen_host, config_.peer_listen_port},
                                            pubsub_itc_fw::ThreadID{1}, pubsub_itc_fw::ProtocolType{pubsub_itc_fw::ProtocolType::FrameworkPdu}, 0,
                                            pubsub_itc_fw::IdleTimeoutFlag{pubsub_itc_fw::IdleTimeoutFlag::BypassIdleTimeout});
    }

    // Inbound PDU listener for external WAL subscribers (MEP primary and secondary).
    // Exempt from idle timeout: subscribers are long-lived; WalAck PDUs are sparse.
    reactor_->register_inbound_listener(pubsub_itc_fw::NetworkEndpointConfiguration{config_.wal_subscriber_listen_host, config_.wal_subscriber_listen_port},
                                        pubsub_itc_fw::ThreadID{1}, pubsub_itc_fw::ProtocolType{pubsub_itc_fw::ProtocolType::FrameworkPdu}, 0,
                                        pubsub_itc_fw::IdleTimeoutFlag{pubsub_itc_fw::IdleTimeoutFlag::BypassIdleTimeout});

    // The listener for operators, who halt trading or lift a halt over it (docs/availability/voided_commands.md, section
    // 6.2). TLS only, and a client is accepted only with a certificate the operator's certificate authority signed. The
    // bytes reach SequencerThread::on_raw_socket_message, which reads each request whole. A request is a few dozen bytes,
    // so a small buffer is ample.
    reactor_->register_inbound_tls_listener(
        pubsub_itc_fw::NetworkEndpointConfiguration{config_.operator_listen_host, config_.operator_listen_port}, pubsub_itc_fw::ThreadID{1}, 65'536,
        pubsub_itc_fw::TlsListenerConfiguration{config_.operator_tls_certificate_path, config_.operator_tls_private_key_path, config_.operator_tls_ca_path,
                                                pubsub_itc_fw::ClientCertificateFlag{pubsub_itc_fw::ClientCertificateFlag::ClientCertificateRequired}});

    sequencer_thread_ = pubsub_itc_fw::ApplicationThread::create<SequencerThread>(*logger_, *reactor_, config_, wal_positions_);

    reactor_->register_thread(sequencer_thread_);

    // The thread that reads the WAL for its followers, so that the sequencer's own thread, which
    // sequences every order, never does (docs/availability/following_the_wal.md). It stays on the
    // background cores, so the CPU layout needs no core for it. It sends a rejoining follower sequencer
    // the records it lacks as ReplicatedRecord messages, exactly as the replicated WAL sends new ones. With high
    // availability off as well, so that every catch-up is paced by what the follower's connection takes and is off the
    // sequencer's thread, whatever the configuration (docs/availability/far_back_catch_up.md, section 4).
    // In the order of their numbers: SequencerThread::peer_converter, SequencerThread::engine_converter, then
    // SequencerThread::publisher_converter.
    std::vector<pubsub_itc_fw::WalRecordConverter> converters;
    converters.emplace_back([](int64_t seq_no, const pubsub_itc_fw::WalEntryContents& entry, std::vector<uint8_t>& out) -> pubsub_itc_fw::ConvertedRecord {
        pubsub_itc_fw::ReplicatedRecord record{};
        record.seq_no = seq_no;
        record.leader_epoch = entry.leader_epoch;
        record.wall_time_ns = entry.wall_time_ns;
        record.pdu_id = entry.pdu_id;
        record.payload = pubsub_itc_fw::BytesView{entry.bytes, entry.size};
        size_t written = 0;
        size_t needed = 0;
        static_cast<void>(pubsub_itc_fw::encode(record, nullptr, 0, written, needed));
        out.resize(needed);
        if (!pubsub_itc_fw::encode(record, out.data(), out.size(), written, needed)) {
            out.clear();
            return pubsub_itc_fw::ConvertedRecord::damaged();
        }
        out.resize(written);
        return pubsub_itc_fw::ConvertedRecord::send(pubsub_itc_fw::ReplicatedRecord::message_pdu_id);
    });
    // A matching engine is sent each order and cancel as the same WalRecord the sequencer's thread
    // would send it, and nothing else. A WalRecord that does not decode may have been an order, so it is
    // found damaged: the engine is then not handed over, and the sequencer says why
    // (SequencerThread::follower_cannot_be_served). The arena is the reading thread's own: only it calls this.
    auto engine_arena = std::make_shared<std::vector<uint8_t>>(64 * 1024);
    converters.emplace_back(
        [engine_arena](int64_t /*seq_no*/, const pubsub_itc_fw::WalEntryContents& entry, std::vector<uint8_t>& out) -> pubsub_itc_fw::ConvertedRecord {
            pubsub_itc_fw_app::WalRecord envelope{};
            const EngineRecordFromWal found = engine_record_from_wal(entry.pdu_id, entry.bytes, entry.size, *engine_arena, envelope);
            if (found == EngineRecordFromWal::NotDecodable) {
                return pubsub_itc_fw::ConvertedRecord::damaged();
            }
            if (found != EngineRecordFromWal::ForEngine) {
                return pubsub_itc_fw::ConvertedRecord::pass_over();
            }
            size_t written = 0;
            size_t needed = 0;
            static_cast<void>(pubsub_itc_fw_app::encode(envelope, nullptr, 0, written, needed));
            out.resize(needed);
            if (!pubsub_itc_fw_app::encode(envelope, out.data(), out.size(), written, needed)) {
                out.clear();
                return pubsub_itc_fw::ConvertedRecord::damaged();
            }
            out.resize(written);
            return pubsub_itc_fw::ConvertedRecord::send(pubsub_itc_fw_app::WalRecord::message_pdu_id);
        });
    // A matching engine publisher is sent every record, as the WalRecord envelope the WAL holds.
    converters.emplace_back(make_publisher_converter(64 * 1024));
    if (!config_.test_events.withhold_from_catch_up_cl_ord_id.empty()) {
        // Only when a test asked for it: the order named is lost once, on its way to an engine that catches up.
        const WithholdFromCatchUp withholding(config_.test_events.withhold_from_catch_up_cl_ord_id);
        for (const int converter : {SequencerThread::engine_converter, SequencerThread::publisher_converter}) {
            pubsub_itc_fw::WalRecordConverter& wrapped = converters[static_cast<size_t>(converter)];
            wrapped = withholding.wrap(std::move(wrapped));
        }
    }
    pubsub_itc_fw::QueueConfiguration queue_configuration{};
    queue_configuration.low_watermark = 1;
    queue_configuration.high_watermark = 64;
    pubsub_itc_fw::AllocatorConfiguration allocator_configuration{};
    allocator_configuration.pool_name = "WalReadingPool";
    allocator_configuration.objects_per_pool = config_.event_queue_pool_objects_per_slab;
    allocator_configuration.initial_pools = 1;
    // The last command the WAL holds every report of, told to a matching engine that is catching up so that it does
    // not send those reports again (docs/availability/far_back_catch_up.md, section 2). Its own arena: only the
    // reading thread calls it.
    auto reports_arena = std::make_shared<std::vector<uint8_t>>(64 * 1024);
    pubsub_itc_fw::WalApplicationValueReader fully_reported_reader = [reports_arena](int64_t /*seq_no*/,
                                                                                     const pubsub_itc_fw::WalEntryContents& entry) -> std::optional<int64_t> {
        return fully_reported_through(entry.pdu_id, entry.bytes, entry.size, *reports_arena);
    };
    wal_reading_thread_ = pubsub_itc_fw::ApplicationThread::create<pubsub_itc_fw::WalReadingThread>(
        *logger_, *reactor_, "WalReadingThread", SequencerThread::wal_reading_thread_id, queue_configuration, allocator_configuration,
        pubsub_itc_fw::ThreadID{1}, config_.wal_directory, wal_positions_, std::move(converters), std::move(fully_reported_reader));
    reactor_->register_thread(wal_reading_thread_);

    // Outbound connections are initiated from SequencerThread::on_app_ready_event()
    // via connect_to_service(). The ServiceRegistry is populated here.
    // One service per configured gateway process. The name carries both axes -- see
    // GatewayEndpoint::service_name() -- so instance 1 of the FIX gateway and instance 1
    // of the binary gateway cannot alias onto the same entry.
    for (const auto& endpoint : config_.gateway_endpoints) {
        service_registry_.add(endpoint.service_name(), pubsub_itc_fw::NetworkEndpointConfiguration{endpoint.host, endpoint.port},
                              pubsub_itc_fw::NetworkEndpointConfiguration{});
    }
    service_registry_.add("matching_engine", pubsub_itc_fw::NetworkEndpointConfiguration{config_.matching_engine_host, config_.matching_engine_port},
                          pubsub_itc_fw::NetworkEndpointConfiguration{});
    if (config_.ha_enabled) {
        // Pre-warmed standby connection to ME-secondary. Promoted to the active
        // ME order connection when ME-secondary sends a WalFollowRequest on failover.
        service_registry_.add("matching_engine_secondary",
                              pubsub_itc_fw::NetworkEndpointConfiguration{config_.matching_engine_secondary_host, config_.matching_engine_secondary_port},
                              pubsub_itc_fw::NetworkEndpointConfiguration{});
    }
    service_registry_.add("arbiter_primary", pubsub_itc_fw::NetworkEndpointConfiguration{config_.arbiter_primary_host, config_.arbiter_primary_port},
                          pubsub_itc_fw::NetworkEndpointConfiguration{});
    service_registry_.add("arbiter_secondary", pubsub_itc_fw::NetworkEndpointConfiguration{config_.arbiter_secondary_host, config_.arbiter_secondary_port},
                          pubsub_itc_fw::NetworkEndpointConfiguration{});
    service_registry_.add("peer", pubsub_itc_fw::NetworkEndpointConfiguration{config_.peer_host, config_.peer_port},
                          pubsub_itc_fw::NetworkEndpointConfiguration{});
    // Only when a test started this instance and gave it somewhere to send test events.
    if (config_.test_events.enabled) {
        service_registry_.add(std::string(pubsub_itc_fw::TestEventChannel::service_name),
                              pubsub_itc_fw::NetworkEndpointConfiguration{config_.test_events.host, config_.test_events.port},
                              pubsub_itc_fw::NetworkEndpointConfiguration{});
    }

    PUBSUB_LOG(*logger_, pubsub_itc_fw::FwLogLevel::Info, "Sequencer: order={}:{} er={}:{} wal_subscriber={}:{} instance_id={}", config_.listen_host,
               config_.listen_port, config_.execution_report_listen_host, config_.execution_report_listen_port, config_.wal_subscriber_listen_host,
               config_.wal_subscriber_listen_port, config_.instance_id);
    PUBSUB_LOG(*logger_, pubsub_itc_fw::FwLogLevel::Info,
               "Sequencer: matching_engine={}:{} arbiter_primary={}:{} arbiter_secondary={}:{} peer_listen={}:{} peer={}:{}", config_.matching_engine_host,
               config_.matching_engine_port, config_.arbiter_primary_host, config_.arbiter_primary_port, config_.arbiter_secondary_host,
               config_.arbiter_secondary_port, config_.peer_listen_host, config_.peer_listen_port, config_.peer_host, config_.peer_port);
    // Logged one per line rather than folded into the line above: the count is variable, and
    // which gateways a sequencer actually dials is the first thing worth knowing from a log
    // when reports are not arriving where they should.
    for (const auto& endpoint : config_.gateway_endpoints) {
        PUBSUB_LOG(*logger_, pubsub_itc_fw::FwLogLevel::Info, "Sequencer: gateway protocol={} instance={} endpoint={}:{} service='{}'", endpoint.protocol,
                   endpoint.instance, endpoint.host, endpoint.port, endpoint.service_name());
    }
}

int Sequencer::run() const {
    PUBSUB_LOG_STR(*logger_, pubsub_itc_fw::FwLogLevel::Info, "Sequencer: starting reactor");
    const int status = reactor_->run();
    // Does not return if shutdown had to abandon a thread that would not stop: returning
    // would run the exit handlers and destroy state that thread is still using, which is
    // how a sequencer segfaulted on 2026-08-21. See docs/bug_list.md, BUG-0057.
    reactor_->abort_if_thread_abandoned();
    return status;
}

} // namespaces

int main(int argc, char* argv[]) {
    if (pubsub_itc_fw::answer_hot_path_thread_count_query(argc, argv, sequencer::Sequencer::hot_path_thread_count)) {
        return 0;
    }

    // The trading day is given to the run, and never computed from the clock (R-0164; docs/venue/start_and_end_of_day.md).
    const std::optional<pubsub_itc_fw::ComponentArguments> arguments = pubsub_itc_fw::parse_component_arguments(argc, argv, "sequencer", std::cerr);
    if (!arguments.has_value()) {
        return 1;
    }
    const std::string& log_file = arguments->log_file;
    const std::string& config_file = arguments->config_file;

    const std::string writable_error = pubsub_itc_fw::QuillLogger::ensure_log_file_writable(log_file);
    if (!writable_error.empty()) {
        std::cerr << "Sequencer: " << writable_error << "\n";
        return 1;
    }

    pubsub_itc_fw::QuillLogger::block_signals_before_construction();

    auto logger = std::make_unique<pubsub_itc_fw::QuillLogger>(log_file, pubsub_itc_fw::FileOpenMode{pubsub_itc_fw::FileOpenMode::Truncate},
                                                               pubsub_itc_fw::FwLogLevel::Info, pubsub_itc_fw::FwLogLevel::Info);
    pubsub_itc_fw::ApplicationAnnouncer::announce(*logger, "sequencer");

    sequencer::SequencerConfiguration config;
    try {
        config = sequencer::SequencerConfigurationLoader::load(config_file);
    } catch (const pubsub_itc_fw::ConfigurationException& ex) {
        PUBSUB_LOG(*logger, pubsub_itc_fw::FwLogLevel::Error, "Sequencer: configuration error: {}", ex.what());
        return 1;
    }
    pubsub_itc_fw::log_settings_not_used(*logger, config.settings_not_used);

    config.trading_day = arguments->trading_day;
    PUBSUB_LOG(*logger, pubsub_itc_fw::FwLogLevel::Info, "Sequencer: started for trading day {}", config.trading_day);

    // Every file the sequencer writes during a trading day records the day, and one left from another day is never taken for a
    // restart of this one (docs/venue/start_and_end_of_day.md, section 5; BUG-0137).
    // TEST CONTRACT -- ha_test.py matches "refusing to start" and "trading day" in this Error.
    const std::string another_day = pubsub_itc_fw::files_of_another_day(
        config.trading_day,
        {{config.wal_directory + "/epoch.state", pubsub_itc_fw::recorded_trading_day(config.wal_directory + "/epoch.state")},
         {config.wal_directory + "/lease_promise.state", pubsub_itc_fw::recorded_trading_day(config.wal_directory + "/lease_promise.state")},
         {config.wal_directory + "/" + sequencer::EngineRoutedStamp::file_name, sequencer::EngineRoutedStamp::recorded_trading_day(config.wal_directory)}});
    if (!another_day.empty()) {
        PUBSUB_LOG(*logger, pubsub_itc_fw::FwLogLevel::Error,
                   "Sequencer: refusing to start for trading day {} -- {}. The sequencer leaves them as they are: {}", config.trading_day, another_day,
                   pubsub_itc_fw::another_days_files_remedy);
        return 1;
    }
    // A sequencer started again after the end of its day has nothing to do: it exits at once for the end of day, and its
    // launcher archives what of its files is still present (docs/venue/start_and_end_of_day.md, section 4.2, decisions 5
    // and 8).
    if (pubsub_itc_fw::LastStateFile(config.last_state_file, config.trading_day)
            .says(pubsub_itc_fw_app::to_string(pubsub_itc_fw_app::TradingPhase::EndOfDayEnd))) {
        PUBSUB_LOG(*logger, pubsub_itc_fw::FwLogLevel::Info,
                   "Sequencer: {} says the end of trading day {} has been reached -- nothing to do, exiting for the end of day", config.last_state_file,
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
                       "Sequencer: refusing to start -- this venue has [ha] enabled = false in its environment, and this is the secondary instance: with "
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
        const sequencer::Sequencer app{config, std::move(logger)};
        return app.run();
    } catch (const std::exception& ex) {
        std::cerr << "Sequencer: fatal exception: " << ex.what() << "\n";
        return 1;
    } catch (...) {
        std::cerr << "Sequencer: unknown fatal exception\n";
        return 1;
    }
}

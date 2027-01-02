// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include "MatchingEngineThread.hpp"
#include "EngineReportPacing.hpp"
#include "EngineReportSending.hpp"
#include "EngineRole.hpp"
#include "HeldEngineReport.hpp"
#include "MatchingEngineConfiguration.hpp"
#include "MatchingEngineStateMachine.hpp"
#include "NumberedReports.hpp"
#include "UnreadableCommand.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <fmt/format.h>

#include <GatewayIds.hpp>
#include <LeasePairNumbers.hpp>
#include <OrderPathMetrics.hpp>
#include <SessionIdentity.hpp>
#include <VoidedCommandList.hpp>
#include <fix_orders.hpp>
#include <lease_messages.hpp>
#include <matching_engine_replication.hpp>
#include <matching_engine_test_events.hpp>
#include <pubsub_itc_fw/AllocatorConfiguration.hpp>
#include <pubsub_itc_fw/ApplicationThread.hpp>
#include <pubsub_itc_fw/ApplicationThreadConfiguration.hpp>
#include <pubsub_itc_fw/BumpAllocator.hpp>
#include <pubsub_itc_fw/ConfigurationException.hpp>
#include <pubsub_itc_fw/ConnectionID.hpp>
#include <pubsub_itc_fw/EventMessage.hpp>
#include <pubsub_itc_fw/FileInUseException.hpp>
#include <pubsub_itc_fw/FwLogLevel.hpp>
#include <pubsub_itc_fw/InstancesBarredFromLeading.hpp>
#include <pubsub_itc_fw/LeaderStatement.hpp>
#include <pubsub_itc_fw/LockedMemory.hpp>
#include <pubsub_itc_fw/LoggingMacros.hpp>
#include <pubsub_itc_fw/PairLeaseAgent.hpp>
#include <pubsub_itc_fw/PeerStatementsFlag.hpp>
#include <pubsub_itc_fw/PubSubItcException.hpp>
#include <pubsub_itc_fw/QueueConfiguration.hpp>
#include <pubsub_itc_fw/QuillLogger.hpp>
#include <pubsub_itc_fw/Reactor.hpp>
#include <pubsub_itc_fw/RequiredValue.hpp>
#include <pubsub_itc_fw/StoreCapacityDiffersException.hpp>
#include <pubsub_itc_fw/TestEventChannel.hpp>
#include <pubsub_itc_fw/ThreadID.hpp>
#include <pubsub_itc_fw/TimerType.hpp>
#include <pubsub_itc_fw/TradingDayOfFile.hpp>
#include <replication_messages.hpp>
#include <test_events.hpp>
#include <venue_messages.hpp>

namespace matching_engine {

namespace {

// The arbiter pool's identity as a voter in deciding which matching engine leads. The engines are 1 and 2.
constexpr int64_t arbiter_pool_voter_id = 3;

// What a record in the ring of recent reports means, as MappedRecordRing::open() asks. Raised whenever
// RecentReportHeader or what follows it changes.
constexpr uint32_t recent_report_record_format = 1;

// The owner's values in the ring of recent reports: the trading day it belongs to, and the first command whose reports
// it holds whole. The ring holds every report of the commands from that one on, until it first writes over a report.
constexpr size_t recent_reports_trading_day_value = 0;
constexpr size_t recent_reports_complete_from_value = 1;

// Before each report in the ring of recent reports, the rest of what sending it again needs; the encoded report follows.
// The command that produced it is the record's key.
struct RecentReportHeader {
    int64_t answers;
    fix_common::SessionIdentity session;
    bool poss_resend;
};
constexpr char promise_recorder_thread_name[] = "mePromiseRec";

// Which session an inbound envelope belongs to.
//
// The comp id is the identity; the connection id that also rides on the envelope is only
// where that session happened to be when it sent this, and is deliberately not consulted
// here. An envelope with no comp id yields an empty identity: that is a record with no
// originating client session at all, and it keys nothing.
template <typename EnvelopeT> fix_common::SessionIdentity session_identity_from(const EnvelopeT& envelope) {
    if (!envelope.has_sender_comp_id || envelope.sender_comp_id.empty()) {
        return fix_common::SessionIdentity{};
    }
    return fix_common::SessionIdentity::make(envelope.sender_comp_id,
                                             envelope.has_origin_gateway_id ? envelope.origin_gateway_id : gateway_ids::default_when_absent);
}

pubsub_itc_fw::QueueConfiguration make_queue_config() {
    pubsub_itc_fw::QueueConfiguration queue_configuration{};
    queue_configuration.low_watermark = 1;
    queue_configuration.high_watermark = 64;
    return queue_configuration;
}

// A named helper rather than a designated initialiser at the call site: this project builds
// as C++17, where designated initialisers are a C++20 feature and -Werror rejects them.
pubsub_itc_fw::ApplicationThreadConfiguration make_thread_config() {
    pubsub_itc_fw::ApplicationThreadConfiguration configuration;
    configuration.metrics_scope = "matching_engine_thread";
    return configuration;
}

pubsub_itc_fw::AllocatorConfiguration make_allocator_config(const MatchingEngineConfiguration& config, pubsub_itc_fw::QuillLogger& logger) {
    pubsub_itc_fw::AllocatorConfiguration allocator_configuration{};
    allocator_configuration.pool_name = "MatchingEnginePool";
    allocator_configuration.objects_per_pool = config.event_queue_pool_objects_per_slab;
    allocator_configuration.initial_pools = config.event_queue_pool_initial_slabs;
    allocator_configuration.handler_for_pool_exhausted = [&logger](void* /*context*/, int objects_per_pool) {
        PUBSUB_LOG(logger, pubsub_itc_fw::FwLogLevel::Error, "MatchingEnginePool exhausted: chaining new pool slab ({} objects)", objects_per_pool);
    };
    return allocator_configuration;
}

} // un-named namespace

MatchingEngineThread::MatchingEngineThread(pubsub_itc_fw::ApplicationThread::ConstructorToken token, pubsub_itc_fw::QuillLogger& logger,
                                           pubsub_itc_fw::Reactor& reactor, const MatchingEngineConfiguration& config)
    : ApplicationThread(token, logger, reactor, "MatchingEngineThread", pubsub_itc_fw::ThreadID{1}, make_queue_config(), make_allocator_config(config, logger),
                        make_thread_config())
    , config_(config)
    , ha_enabled_(config.ha_enabled)
    , is_primary_(!config.ha_enabled || config.ha_role == "primary")
    , order_book_(&book_growth_reporter_)
    , epoch_recording_(config.epoch_state_file, config.trading_day, "MatchingEngineThread", logger)
    , epoch_recorded_before_asking_(epoch_recording_, config.lease.period, "MatchingEngineThread", logger)
    , lease_promise_store_(config.epoch_state_file + ".lease_promise", pubsub_itc_fw::LeasePromiseStore::current_boot_id(), config.trading_day) {
    // The thread is made once, as the process starts, so this is when the process started, near enough to tell one process
    // from the next: a restart takes seconds.
    process_started_ns_ = std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::system_clock::now().time_since_epoch()).count();
    // Wired before the reserve below, so even the initial capacity is reported if it is
    // large. The book is the venue's biggest consumer of memory and was, until this,
    // completely uninstrumented: the pool and slab allocators cover objects with a message
    // lifecycle, and the book is neither, so it grew to 9.9 GB on the OS heap and the
    // process was OOM-killed having logged no memory warning at all.
    //
    // IncrementalRehashMap allocates a whole table at a time, so this fires roughly two dozen
    // times over the life of a process, never per order. Note that during a migration the map
    // holds two tables at once, so peak resident size is larger than the reported figure for
    // the new table alone -- the reporter names what was just allocated, not the total.
    book_growth_reporter_.report_threshold_bytes = static_cast<size_t>(config_.order_book_growth_report_threshold_bytes);
    book_growth_reporter_.on_large_allocation = [&logger](size_t bytes, size_t largest) {
        PUBSUB_LOG(logger, pubsub_itc_fw::FwLogLevel::Warning,
                   "MatchingEngineThread: order book storage growing -- allocating {} MB (largest so far {} MB). "
                   "The book is not bounded; sustained growth ends in the OOM killer.",
                   bytes / (1024UL * 1024UL), largest / (1024UL * 1024UL));
    };

    // The region holds the orders themselves and is sized to the most that may be open at
    // once; the map beside it is sized to the same expectation but may grow past it.
    bool region_existed = false;
    try {
        region_existed = order_book_.open(config_.order_book_region_path, static_cast<OrderBook::SlotIndex>(config_.order_book_region_capacity),
                                          static_cast<size_t>(config_.order_book_initial_capacity));
    } catch (const pubsub_itc_fw::StoreCapacityDiffersException& error) {
        // The region is intact, but was created holding a different number of orders from the number configured. It is
        // not rebuilt from the WAL with the configured capacity, because that can give a different book from the one
        // members were told of: with fewer records, an order accepted at the time is refused by the rebuild once the
        // smaller region fills; with more, an order refused at the time because the region was full is accepted. The
        // capacity may change only between trading days, so this refuses to start and says how to put it back. The
        // region is left exactly as it was. See docs/availability/region_capacity_changed_during_a_day.md.
        // TEST CONTRACT -- ha_test.py matches "refusing to start" and "region_capacity" in this Error.
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Error,
                   "MatchingEngineThread: refusing to start -- the order book region at {} was created holding {} order(s), and [order_book] "
                   "region_capacity is {}. A rebuild with a different capacity can give a different book from the one members were told of, so the "
                   "capacity may change only between trading days. Set region_capacity back to {} for the rest of this trading day, and change it "
                   "after the day has ended. The region is left as it was.",
                   config_.order_book_region_path, error.capacity_held(), config_.order_book_region_capacity, error.capacity_held());
        throw pubsub_itc_fw::ConfigurationException("the order book region at " + config_.order_book_region_path + " was created holding " +
                                                    std::to_string(error.capacity_held()) + " order(s), and [order_book] region_capacity is " +
                                                    std::to_string(config_.order_book_region_capacity));
    } catch (const pubsub_itc_fw::FileInUseException&) {
        // Another matching engine is running on this region. Nothing is wrong with it, so it is not moved aside: that would take the running
        // engine's open orders away from it. This process stops instead.
        throw;
    } catch (const pubsub_itc_fw::PubSubItcException& error) {
        // Damaged, or written by a different build. R-0102 says such a record is not to be
        // used, and it is not: it is moved aside intact so that somebody can look at it, and a
        // new one is started. What was in it is now unknown to this process, so the book cannot
        // be vouched for and trading must not simply resume -- R-0123 decides what happens
        // instead, once the sequencer's record has been asked.
        catch_up_.region_found_unusable();
        region_unusable_reason_ = error.what();
        const std::string kept = config_.order_book_region_path + ".unusable";
        const bool moved = std::rename(config_.order_book_region_path.c_str(), kept.c_str()) == 0;
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Error,
                   "MatchingEngineThread: the order book region at {} cannot be used -- {}. It is {} and a new one started; what it held will be established "
                   "from the sequencer's record instead (R-0102, R-0123)",
                   config_.order_book_region_path, error.what(), moved ? "kept at " + kept : "left where it is");
        region_existed = order_book_.open(config_.order_book_region_path, static_cast<OrderBook::SlotIndex>(config_.order_book_region_capacity),
                                          static_cast<size_t>(config_.order_book_initial_capacity));
    }
    PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info, "MatchingEngineThread: order book region {} at {} holding up to {} order(s)",
               region_existed ? "opened" : "created", config_.order_book_region_path, order_book_.region_capacity());

    // The region belongs to one trading day. One left from another day must never be taken for a restart of this one: its
    // orders are yesterday's, and acting on them would cancel them, tell members, and halt the new day (BUG-0137). The
    // region is left exactly as it was.
    // TEST CONTRACT -- ha_test.py matches "refusing to start" and "trading day" in this Error.
    if (region_existed && order_book_.trading_day() != config_.trading_day) {
        const std::string problem = pubsub_itc_fw::another_days_file(config_.order_book_region_path, order_book_.trading_day(), config_.trading_day);
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Error,
                   "MatchingEngineThread: refusing to start for trading day {} -- {}. The region is left as it was: {}", config_.trading_day, problem,
                   pubsub_itc_fw::another_days_files_remedy);
        throw pubsub_itc_fw::ConfigurationException(problem);
    }
    order_book_.set_trading_day(config_.trading_day);
    open_recent_reports(region_existed);

    hold_memory_from_the_start();
    recover_open_orders(region_existed);

    // Registered unconditionally: this component has exactly one application thread and
    // names its scope above, so there is no second thread to collide with. The handle is a
    // no-op when metrics are disabled, and the application and component tokens come from
    // configuration rather than from here. See docs/operations/metrics.md.
    orders_processed_counter_ = get_reactor().metrics().register_counter("matching_engine_thread", "orders_processed_total",
                                                                         "New orders accepted onto the book by the matching engine");
    orders_refused_full_book_counter_ = get_reactor().metrics().register_counter("matching_engine_thread", "orders_refused_full_book_total",
                                                                                 "New orders refused because the open-order region is full");
    follower_report_differences_counter_ =
        get_reactor().metrics().register_counter("matching_engine_thread", "follower_report_differences_total",
                                                 "Reports this engine produced while following that differ from the leader's of the same command");

    // HA classification. A non-HA ME is a plain single instance (Unknown state,
    // full processing). With HA on, both instances begin Unknown, whichever is configured as
    // primary: each catches up from the WAL when the first sequencer connects, and leads or
    // follows only once a majority has settled which (BUG-0195). The state is logged so that
    // someone reading a log from a machine that has just come up can see what it thinks it is
    // before anything else happens.
    if (ha_enabled_) {
        // Recover the leadership generation before anything can elect. Without this
        // the node starts at zero, and a pair restarted together would agree on a
        // generation the venue has already used -- see pubsub_itc_fw::EpochStore.
        epoch_ = epoch_recording_.load();

        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info, "MatchingEngineThread: HA enabled, starting as {} (instance_id={}, configured {}, epoch={})",
                   me_role_name(role_.role()), config_.instance_id, is_primary_ ? "primary" : "secondary", epoch_);
        if (epoch_ > 0) {
            PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info, "MatchingEngineThread: recovered epoch={} from {}", epoch_, epoch_recording_.path());
        } else {
            PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info, "MatchingEngineThread: no stored epoch at {} -- starting from epoch 0",
                       epoch_recording_.path());
        }
    } else {
        PUBSUB_LOG_STR(get_logger(), pubsub_itc_fw::FwLogLevel::Info, "MatchingEngineThread: HA disabled -- single instance, no arbitration and no peer");
    }
    peer_settings_check_.emplace(static_cast<int64_t>(order_book_.region_capacity()), report_identifiers_.secret_fingerprint(), peer_instance_id(),
                                 config_.identifier_secret_file, settings_links_, get_logger());
    if (ha_enabled_) {
        background_promise_recorder_.emplace(lease_promise_store_, promise_recorder_thread_name);
        register_extra_thread(background_promise_recorder_->writer_pthread_id(), promise_recorder_thread_name);
    }
    register_extra_thread(last_state_.writer_pthread_id(), last_state_thread_name);
}

void MatchingEngineThread::on_initial_event() {
    // The constructor opened and recovered the book on the thread that built this engine. The
    // first event delivered on this thread is this one, so the book is handed to it here, before
    // anything on this thread uses it.
    order_book_.hand_over_ownership();

    // Created now, while the thread initialises, and started and stopped as the engine needs them during the day.
    reconciliation_timer_id_ = create_timer(pubsub_itc_fw::TimerType(pubsub_itc_fw::TimerType::Recurring));
    peer_answer_timer_id_ = create_timer(pubsub_itc_fw::TimerType(pubsub_itc_fw::TimerType::SingleShot));
    void_request_timer_id_ = create_timer(pubsub_itc_fw::TimerType(pubsub_itc_fw::TimerType::Recurring));
    lose_and_regain_lease_timer_id_ = create_timer(pubsub_itc_fw::TimerType(pubsub_itc_fw::TimerType::SingleShot));
}

void MatchingEngineThread::on_app_ready_event() {
    // Registered here rather than in the constructor because the reactor's metrics
    // endpoint is what gauges bind to, and it is ready by this point.
    book_metrics_.register_metrics(get_reactor().metrics(), book_metrics_scope);

    if (!config_.order_path_elapsed_buckets.empty()) {
        order_in_elapsed_histogram_ =
            get_reactor().metrics().register_histogram(order_path_metrics::order_in_scope, order_path_metrics::order_path_elapsed_metric_name,
                                                       order_path_metrics::order_path_elapsed_help, config_.order_path_elapsed_buckets);
        execution_report_out_elapsed_histogram_ =
            get_reactor().metrics().register_histogram(order_path_metrics::execution_report_out_scope, order_path_metrics::order_path_elapsed_metric_name,
                                                       order_path_metrics::order_path_elapsed_help, config_.order_path_elapsed_buckets);
    }
    book_metrics_timer_id_ = create_timer(pubsub_itc_fw::TimerType(pubsub_itc_fw::TimerType::Recurring));
    start_timer(book_metrics_timer_id_, book_metrics_sample_interval);
    publish_book_metrics();

    // How changes of leader go when the disk is slow (BUG-0228). Each is recorded on this thread, its one writer.
    const std::vector<double> lease_milliseconds_buckets{1, 2, 5, 10, 20, 50, 100, 200, 500, 1000, 2000, 5000};
    epoch_recording_.measure_into(
        get_reactor().metrics().register_histogram("matching_engine_thread", "matching_engine_epoch_record_milliseconds",
                                                   "Milliseconds taken to record a new epoch on disk, on this thread, before the new generation is acted on",
                                                   lease_milliseconds_buckets),
        get_reactor().metrics().register_histogram(
            "matching_engine_thread", "matching_engine_lease_left_when_leading_milliseconds",
            "Milliseconds of the lease left when this instance acted on taking the lead, after recording its epoch; 0 if none was left",
            lease_milliseconds_buckets));
    // How fast the disk holding the epoch syncs, said once at start-up (BUG-0228); only with high availability on, the
    // only time the engine records an epoch.
    if (ha_enabled_) {
        static_cast<void>(epoch_recording_.check_disk(
            config_.lease.period, get_reactor().metrics().register_gauge("matching_engine_thread", "matching_engine_disk_check_worst_milliseconds",
                                                                         "The longest of the trial records of the epoch made at start-up, in milliseconds: "
                                                                         "how fast the disk holding the epoch syncs. Expected to be well under a quarter of "
                                                                         "the lease")));
    }
    pubsub_itc_fw::LeaseMetrics lease_metrics{};
    lease_metrics.promise_record_milliseconds =
        get_reactor().metrics().register_histogram("matching_engine_thread", "matching_engine_promise_record_milliseconds",
                                                   "Milliseconds each background write of the lease promise record took", lease_milliseconds_buckets);
    lease_metrics.leases_run_out = get_reactor().metrics().register_counter("matching_engine_thread", "matching_engine_leases_run_out_total",
                                                                            "Times this instance stopped leading because its lease ran out. Expected to be 0");

    // Only when a test started this instance (docs/availability/test_events.md).
    if (config_.test_events.enabled) {
        test_events_.emplace(test_event_links_, config_.test_events.component, static_cast<int64_t>(config_.instance_id), "MatchingEngineThread");
        connect_to_service(std::string(pubsub_itc_fw::TestEventChannel::service_name));
    }

    // Both roles connect outbound to the sequencer ER listeners (pre-warmed so
    // ERs, including the cancel-on-failover burst, flow immediately on promotion).
    report_pacing_.set_pausing(config_.test_events.pace_reports);
    connect_to_service("sequencer_execution_report");
    connect_to_service("sequencer_execution_report_secondary");

    if (ha_enabled_) {
        // Both roles dial, and both listen: holding both connections to the peer permanently means a role change costs
        // no connection work at the moment the venue can least afford it.
        connect_to_service("me_peer");
    }

    if (ha_enabled_) {
        const auto self_id = static_cast<int64_t>(config_.instance_id);
        lease_agent_.emplace("MatchingEngineThread", get_logger(), lease_links_, fix_common::pair_id_of(pubsub_itc_fw_app::ComponentGroup::matching_engine),
                             self_id, peer_instance_id(), arbiter_pool_voter_id, "the arbiter", config_.lease, std::chrono::steady_clock::now(), epoch_,
                             pubsub_itc_fw::PeerStatementsFlag{pubsub_itc_fw::PeerStatementsFlag::SayWhenPeerMayNotLead});
        lease_agent_->record_metrics_to(lease_metrics);
        lease_agent_->record_epoch_before_asking_through(epoch_recorded_before_asking_);
        if (test_events_.has_value()) {
            lease_agent_->report_test_events_to(*test_events_);
        }
        pubsub_itc_fw::required_value(lease_agent_, "MatchingEngineThread: the lease agent")
            .keep_promises_in(pubsub_itc_fw::required_value(background_promise_recorder_, "MatchingEngineThread: the background promise recorder"),
                              lease_promise_store_.load(), lease_promise_store_.load_statement(), std::chrono::steady_clock::now());
        lease_tick_timer_id_ = create_recurring_timer_checked_between_messages();
        start_timer(lease_tick_timer_id_, pubsub_itc_fw::LeaseTiming::tick_interval);
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info,
                   "MatchingEngineThread: leading only while the peer or the arbiter grants a lease (period={} ms); nothing is asked for during the first "
                   "period",
                   config_.lease.period.count());
    }

    if (ha_enabled_) {
        // Both roles connect to the arbiter pool, which is one of the three voters.
        connect_to_service("arbiter_primary");
        connect_to_service("arbiter_secondary");
    }

    died_applying_check_.begin(ha_enabled_);
}

void MatchingEngineThread::on_connection_established(pubsub_itc_fw::ConnectionID id) {
    if (test_events_.has_value() && test_events_->on_connection_established(id)) {
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info, "MatchingEngineThread: connection {} to the test's event listener established",
                   id.get_value());
        // A role taken, or a catch-up begun or finished, before the connection was made is reported now, so that the test
        // learns it whenever it connects.
        report_present_state();
        if (role_.role() == MeRole::Leader || role_.role() == MeRole::Follower) {
            report_role_change(MeRole::Unknown, role_.role());
        }
        return;
    }
    const std::string_view service = id.service_name();
    const std::string peer_inbound_service = "inbound:" + std::to_string(config_.peer_listen_port);

    if (service == "sequencer_execution_report") {
        report_sending_.connection_established(EngineReportSending::Sequencer::primary, id);
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info, "MatchingEngineThread: primary sequencer ER connection {} established", id.get_value());
        ask_which_reports_were_received(id);
        announce_role();
    } else if (service == "sequencer_execution_report_secondary") {
        report_sending_.connection_established(EngineReportSending::Sequencer::secondary, id);
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info, "MatchingEngineThread: secondary sequencer ER connection {} established", id.get_value());
        ask_which_reports_were_received(id);
        announce_role();
    } else if (service == "me_peer") {
        // Our dial to the peer's listener, for the lease requests between the pair and the settings check.
        outbound_peer_connection_id_ = id;
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info, "MatchingEngineThread: connection {} to the peer engine established", id.get_value());
        send_engine_settings(id);
        died_applying_check_.peer_connected();
    } else if (service == "arbiter_primary") {
        arbiter_primary_connection_id_ = id;
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info, "MatchingEngineThread: arbiter-primary connection {} established", id.get_value());
    } else if (service == "arbiter_secondary") {
        arbiter_secondary_connection_id_ = id;
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info, "MatchingEngineThread: arbiter-secondary connection {} established", id.get_value());
    } else if (ha_enabled_ && service == peer_inbound_service) {
        // The peer's dial to us, which carries the same as ours. The settings go on it too: lease messages use whichever
        // connection to the peer is up, so the peer must learn this instance's settings on either (BUG-0231).
        inbound_peer_connection_id_ = id;
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info, "MatchingEngineThread: connection {} from the peer engine established", id.get_value());
        send_engine_settings(id);
        died_applying_check_.peer_connected();
    } else if (holds_sequencer_connection(id)) {
        return;
    } else {
        // An inbound order connection from a sequencer, alike for either configured role.
        sequencer_order_connection_established(id);
    }
}

bool MatchingEngineThread::holds_sequencer_connection(const pubsub_itc_fw::ConnectionID& id) {
    // Only for a test that sets hold_sequencer_connections_until_role_decided, and only while this instance does not yet
    // know whether it leads or follows: see that setting in TestEventsConfiguration.
    if (!ha_enabled_ || !config_.test_events.hold_sequencer_connections_until_role_decided || role_decided()) {
        return false;
    }
    pause_reading(id);
    held_sequencer_connections_.push_back(id);
    PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info,
               "MatchingEngineThread: inbound sequencer order connection {} held, by a setting used only by tests, until this instance knows whether it "
               "leads or follows",
               id.get_value());
    return true;
}

bool MatchingEngineThread::role_decided() const {
    switch (role_.situation()) {
        case EngineRole::Situation::starting:
        case EngineRole::Situation::catching_up_to_become_current:
        case EngineRole::Situation::current:
            return false;
        case EngineRole::Situation::catching_up_to_lead:
        case EngineRole::Situation::leading:
        case EngineRole::Situation::catching_up_to_follow_again:
        case EngineRole::Situation::following:
            return true;
    }
    return false;
}

void MatchingEngineThread::release_held_sequencer_connections() {
    if (held_sequencer_connections_.empty() || !role_decided()) {
        return;
    }
    // Moved out first: handling a connection can change the role, and must not find itself in the list.
    std::vector<pubsub_itc_fw::ConnectionID> held;
    held.swap(held_sequencer_connections_);
    for (const pubsub_itc_fw::ConnectionID& id : held) {
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info,
                   "MatchingEngineThread: this instance now knows whether it leads or follows (role {}) -- inbound sequencer order connection {} "
                   "is no longer held",
                   me_role_name(role_.role()), id.get_value());
        resume_reading(id);
        sequencer_order_connection_established(id);
    }
}

void MatchingEngineThread::sequencer_order_connection_established(const pubsub_itc_fw::ConnectionID& id) {
    sequencer_order_connection_ids_.insert(id);
    // So that pausing the commands for the reports' sake takes effect within this many commands, rather than after every
    // command the reactor has already read into this thread's queue (docs/framework/bounding_messages_waiting.md).
    limit_messages_waiting(id, EngineReportPacing::commands_waiting_at_most);
    if (report_pacing_.paused() || state_machine_.cancel_under_way()) {
        // Commands are not read while the leading sequencer catches up with the reports, or while a cancel has pieces left, from
        // any sequencer; the end of either resumes every connection in sequencer_order_connection_ids_.
        pause_reading(id);
    }
    PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info, "MatchingEngineThread: inbound sequencer order connection {} established", id.get_value());
    died_applying_check_.sequencer_connected();
    if (role_.role() == MeRole::Reconciling) {
        // Either reconciliation was begun before any sequencer had dialled in, so the request
        // could not be sent, and sending it now is what keeps that from stranding the venue
        // with no engine leading -- the outage BUG-0043 recorded; or it was sent on another
        // connection, and only this one is still to be asked.
        ask_on_new_sequencer_connection(id);
    } else if (!role_.catch_up_completed() && role_.role() != MeRole::Follower) {
        // The catch-up belongs here, at the moment this instance first has somewhere to ask
        // and before it has served anything, rather than later when a role is settled. An
        // instance that starts and works for fifteen seconds while an arbiter makes up its
        // mind has already applied those orders; it is the orders taken BEFORE it started
        // that it has not seen, and this is the only moment it can ask about them without
        // mistaking live traffic for replay.
        //
        // An instance that already follows is excluded: it follows the WAL, and asks again itself when it needs to.
        //
        // An order in the venue's WAL that no engine has applied, such as one a sequencer
        // wrote and then died before sending on, is in no engine's book, so this ask is the
        // only thing that recovers it. See BUG-0064.
        //
        // Becoming current, not taking the role: who may act is the arbiter's to say, and
        // an instance that promoted itself on the strength of having caught up would be
        // deciding that for itself.
        role_.start_catching_up_to_become_current();
        begin_reconciliation();
    }
}

void MatchingEngineThread::on_connection_lost(const pubsub_itc_fw::ConnectionID& id, const std::string& reason) {
    if (test_events_.has_value() && test_events_->on_connection_lost(id, reason)) {
        PUBSUB_LOG(get_logger(), departure_level(),
                   "MatchingEngineThread: the connection to the test's event listener is lost ({}) -- no more test events are sent", reason);
        return;
    }
    if (id == report_sending_.connection(EngineReportSending::Sequencer::primary)) {
        report_pacing_.connection_lost(id, "primary");
        primary_sequencer_role_ = AnnouncedSequencerRole{};
        report_sending_.connection_lost(EngineReportSending::Sequencer::primary);
        pace_on_leading_sequencer();
        PUBSUB_LOG(get_logger(), departure_level(), "MatchingEngineThread: primary sequencer ER connection {} lost: {}", id.get_value(), reason);
    } else if (id == report_sending_.connection(EngineReportSending::Sequencer::secondary)) {
        report_pacing_.connection_lost(id, "secondary");
        secondary_sequencer_role_ = AnnouncedSequencerRole{};
        report_sending_.connection_lost(EngineReportSending::Sequencer::secondary);
        pace_on_leading_sequencer();
        PUBSUB_LOG(get_logger(), departure_level(), "MatchingEngineThread: secondary sequencer ER connection {} lost: {}", id.get_value(), reason);
    } else if (id == outbound_peer_connection_id_) {
        outbound_peer_connection_id_ = pubsub_itc_fw::ConnectionID{};
        PUBSUB_LOG(get_logger(), departure_level(), "MatchingEngineThread: connection {} to the peer engine lost: {}", id.get_value(), reason);
    } else if (id == inbound_peer_connection_id_) {
        inbound_peer_connection_id_ = pubsub_itc_fw::ConnectionID{};
        PUBSUB_LOG(get_logger(), departure_level(), "MatchingEngineThread: connection {} from the peer engine lost: {}", id.get_value(), reason);
        // Nothing is armed here. Losing the link is not how a follower decides its leader has gone:
        // the lease rules decide, when the promise this instance made to the leader runs out.
    } else if (id == arbiter_primary_connection_id_) {
        arbiter_primary_connection_id_ = pubsub_itc_fw::ConnectionID{};
        PUBSUB_LOG(get_logger(), departure_level(), "MatchingEngineThread: arbiter-primary connection {} lost: {}", id.get_value(), reason);
    } else if (id == arbiter_secondary_connection_id_) {
        arbiter_secondary_connection_id_ = pubsub_itc_fw::ConnectionID{};
        PUBSUB_LOG(get_logger(), departure_level(), "MatchingEngineThread: arbiter-secondary connection {} lost: {}", id.get_value(), reason);
    } else if (const auto held = std::find(held_sequencer_connections_.begin(), held_sequencer_connections_.end(), id);
               held != held_sequencer_connections_.end()) {
        held_sequencer_connections_.erase(held);
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info, "MatchingEngineThread: held inbound sequencer order connection {} lost: {}", id.get_value(),
                   reason);
    } else if (sequencer_order_connection_ids_.count(id) > 0) {
        sequencer_order_connection_ids_.erase(id);
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info, "MatchingEngineThread: inbound sequencer order connection {} lost: {}", id.get_value(),
                   reason);
        if (following_the_wal() && catch_up_.followed_records_lost_with(id)) {
            follow_the_wal_again("the connection the leading sequencer sent the WAL's records on was lost, and what it was sending with it");
        }
    } else {
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info, "MatchingEngineThread: inbound connection {} lost: {}", id.get_value(), reason);
    }
}

void MatchingEngineThread::on_framework_pdu_message(const pubsub_itc_fw::EventMessage& message) {
    if (test_events_.has_value() && test_events_->on_framework_pdu_message(message)) {
        release_pdu_payload(message);
        return;
    }
    const auto pdu_id = message.pdu_id();

    // Forgotten here, at the start of every message, and remembered again further down only
    // where a client order is being handled. Clearing it first is what stops the time
    // belonging to one order being read while a later, unrelated message is being processed.
    has_current_order_ingress_ns_ = false;
    current_order_ingress_ns_ = 0;

    PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Debug, "MatchingEngineThread: sequenced PDU received on connection {} pdu_id={}",
               message.connection_id().get_value(), pdu_id);

    // ---- HA control PDUs (Slice C+D) --------------------------------------
    if (pdu_id == pubsub_itc_fw::LeaseRequest::message_pdu_id) {
        handle_lease_request(message.connection_id(), message);
        release_pdu_payload(message);
        return;
    }
    if (pdu_id == pubsub_itc_fw::LeaseGrant::message_pdu_id) {
        handle_lease_grant(message);
        release_pdu_payload(message);
        return;
    }
    if (pdu_id == pubsub_itc_fw::LeaseRefusal::message_pdu_id) {
        handle_lease_refusal(message);
        release_pdu_payload(message);
        return;
    }
    if (pdu_id == pubsub_itc_fw::StatementHeld::message_pdu_id) {
        handle_statement_held(message);
        release_pdu_payload(message);
        return;
    }
    if (pdu_id == pubsub_itc_fw::StatementFromAnotherPair::message_pdu_id) {
        handle_statement_from_sequencer(message);
        release_pdu_payload(message);
        return;
    }
    if (pdu_id == pubsub_itc_fw_app::RoleAnnouncement::message_pdu_id) {
        // A sequencer announces its role on this engine's connection for reports to it, so that the engine paces its
        // reports by the one that leads. One arriving from the peer engine is ignored: which instance leads is decided by
        // leases.
        handle_sequencer_role_announcement(message);
        release_pdu_payload(message);
        return;
    }
    if (pdu_id == pubsub_itc_fw_app::ReportsReceived::message_pdu_id) {
        handle_reports_received(message);
        release_pdu_payload(message);
        return;
    }

    // While a cancel has pieces left, nothing from a sequencer's order connection is acted on: a command would change the
    // book between the pieces, and anything else, such as the end of a catch-up, could overtake the commands held before
    // it. The same while too many reports wait unwritten: up to 1,024 messages can have been read before the pause took
    // effect, and each may send hundreds of reports. Each is held, with its payload, and acted on in order afterwards.
    if (cancel_pieces_.holds() && sequencer_order_connection_ids_.count(message.connection_id()) != 0) {
        // The same message, owning the same payload in the reactor's inbound slab, which is released once it is acted on.
        cancel_pieces_.hold(pubsub_itc_fw::EventMessage::create_framework_pdu_message(message.payload(), message.payload_size(), message.slab_id(),
                                                                                      message.connection_id(), pdu_id, message.seq_no()));
        return;
    }

    if (pdu_id == pubsub_itc_fw::WalFollowStarted::message_pdu_id) {
        handle_follow_started(message);
        release_pdu_payload(message);
        return;
    }
    if (pdu_id == pubsub_itc_fw::WalFollowCaughtUp::message_pdu_id) {
        handle_caught_up(message);
        release_pdu_payload(message);
        return;
    }
    if (pdu_id == pubsub_itc_fw::WalFollowDeclined::message_pdu_id) {
        handle_follow_declined(message);
        release_pdu_payload(message);
        return;
    }
    if (pdu_id == pubsub_itc_fw::WalLeaderChanged::message_pdu_id) {
        handle_leader_changed(message);
        release_pdu_payload(message);
        return;
    }
    if (pdu_id == pubsub_itc_fw_app::EnginePositionQuery::message_pdu_id) {
        handle_engine_position_query(message);
        release_pdu_payload(message);
        return;
    }
    if (pdu_id == pubsub_itc_fw_app::EngineSettings::message_pdu_id) {
        handle_engine_settings(message);
        release_pdu_payload(message);
        return;
    }
    if (pdu_id == pubsub_itc_fw_app::VoidedCommands::message_pdu_id) {
        handle_voided_commands(message);
        release_pdu_payload(message);
        return;
    }
    if (pdu_id == pubsub_itc_fw_app::VoidDeclined::message_pdu_id) {
        handle_void_declined(message);
        release_pdu_payload(message);
        return;
    }
    if (pdu_id == pubsub_itc_fw_app::AppliedThroughQuery::message_pdu_id) {
        handle_applied_through_query(message);
        release_pdu_payload(message);
        return;
    }
    if (pdu_id == pubsub_itc_fw_app::AppliedThrough::message_pdu_id) {
        handle_applied_through(message);
        release_pdu_payload(message);
        return;
    }

    if (pdu_id != pubsub_itc_fw_app::WalRecord::message_pdu_id) {
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Warning, "MatchingEngineThread: unsupported sequenced PDU id {} -- dropping", pdu_id);
        release_pdu_payload(message);
        return;
    }
    if (following_the_wal() && !next_followed_record(message.seq_no())) {
        release_pdu_payload(message);
        return;
    }
    if (from_an_earlier_answer(message.connection_id())) {
        catch_up_.ignored_a_record_from_an_earlier_answer();
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Debug,
                   "MatchingEngineThread: record seq={} on connection {} is from an earlier answer to a catch-up request -- ignored", message.seq_no(),
                   message.connection_id().get_value());
        release_pdu_payload(message);
        return;
    }

    // Orders arrive wrapped in a WalRecord envelope from the sequencer: the routing
    // and sequencing metadata rides on the envelope, the DD-derived FIX PDU is the
    // payload. Unwrap the envelope, then dispatch the inner NOS/OCR using the
    // envelope's wall_time_ns as the sequencing time (transact_time during replay).
    auto& arena_buffer = decode_arena_buffer();
    pubsub_itc_fw::BumpAllocator arena(arena_buffer.data(), arena_buffer.size());
    arena.reset();
    size_t arena_bytes_needed = 0;
    size_t bytes_consumed = 0;
    pubsub_itc_fw_app::WalRecordView envelope{};
    if (!pubsub_itc_fw_app::decode(envelope, message.payload(), static_cast<size_t>(message.payload_size()), bytes_consumed, arena, arena_bytes_needed)) {
        // Only the venue's own software writes a WAL record, so this is its fault, or the record's damage, and is an Error.
        // During a catch-up the record is counted as offered all the same: the sequencer counted it among the records it
        // sent, and a catch-up is complete only when the two counts agree (R-0101).
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Error,
                   "MatchingEngineThread: the envelope of the WAL record at seq={} could not be decoded -- passed over", message.seq_no());
        if (role_.role() == MeRole::Reconciling) {
            catch_up_.record_offered(message.seq_no());
        }
        release_pdu_payload(message);
        return;
    }

    const int16_t inner_pdu_id = envelope.pdu_id;
    // A CancelBook, a TechnicalEvent or a VoidCommands command is gated as an order is: it changes the book, whether
    // trading is halted, or which commands are applied, so it is applied live only by the instance that leads, and by a
    // follower as it follows the WAL.
    const bool is_order_pdu = (inner_pdu_id == static_cast<int16_t>(pubsub_itc_fw_app::PduId::PduIdTag::NewOrderSingle)) ||
                              (inner_pdu_id == static_cast<int16_t>(pubsub_itc_fw_app::PduId::PduIdTag::OrderCancelRequest)) ||
                              (inner_pdu_id == static_cast<int16_t>(pubsub_itc_fw_app::CancelBook::message_pdu_id)) ||
                              (inner_pdu_id == static_cast<int16_t>(pubsub_itc_fw_app::TechnicalEvent::message_pdu_id)) ||
                              (inner_pdu_id == static_cast<int16_t>(pubsub_itc_fw_app::VoidCommands::message_pdu_id)) ||
                              (inner_pdu_id == static_cast<int16_t>(pubsub_itc_fw_app::CancelSessionOrders::message_pdu_id));

    // ---- Order PDU gating by HA state -------------------------------------
    if (is_order_pdu && role_.role() == MeRole::Follower && !following_the_wal()) {
        // A follower applies only what it is sent as a follower of the WAL. A command reaching it otherwise, from order
        // routing before the sequencer learned it follows, is in the WAL, and reaches it as a follower in its turn.
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Debug, "MatchingEngineThread: FOLLOWER -- discarding order PDU inner_pdu_id={} on connection {}",
                   inner_pdu_id, message.connection_id().get_value());
        release_pdu_payload(message);
        return;
    }
    if (is_order_pdu && ha_enabled_ && role_.role() == MeRole::Unknown && !following_the_wal()) {
        // With high availability on, Unknown means this instance holds no lease: it has not yet
        // been granted one, or it has caught up and is waiting to be. It must not match orders,
        // or an instance that no majority chose would be acting (R-0146). Nothing is lost by
        // discarding them: they are in the sequencer's log, and whichever instance leads catches
        // up from that log before it acts. With high availability off, Unknown is the ordinary
        // state of the single instance, and it processes everything.
        //
        // Discarding one means this instance is no longer current, even if it caught up a moment
        // ago. So it is marked as needing a catch-up, and becoming leader then catches up again,
        // including this order, before it acts.
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Debug,
                   "MatchingEngineThread: holding no lease -- discarding order PDU inner_pdu_id={} on connection {}", inner_pdu_id,
                   message.connection_id().get_value());
        role_.command_discarded_without_a_lease();
        release_pdu_payload(message);
        return;
    }

    if (is_order_pdu && stopped_applying_by_test_) {
        // A test's setting, [test_events] stop_applying_after_cl_ord_id: the command is passed over, as an engine with a
        // fault that drops commands without failing would.
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Debug, "MatchingEngineThread: passing over the command at seq={} -- stopped applying by a test",
                   message.seq_no());
        release_pdu_payload(message);
        return;
    }
    if (is_order_pdu) {
        apply_command(message, envelope, arena);
    } else if (inner_pdu_id == static_cast<int16_t>(pubsub_itc_fw_app::PduId::PduIdTag::ExecutionReport)) {
        // A report record: the engine produces reports and applies none. One that follows the WAL is sent every record,
        // so during its catch-up a report record is one of the records sent, and is counted as arrived (R-0101).
        if (role_.role() == MeRole::Reconciling) {
            catch_up_.record_offered(message.seq_no());
        }
        // Compared under the command whose application produced it, which every report has, rather than the command it
        // answers, which a cancel of a session's orders does not (docs/bug_list.md, BUG-0263).
        if (keeps_its_reports()) {
            report_comparison_.leader_report(message.seq_no(), envelope.produced_by_seq_no, envelope.payload.data, envelope.payload.size,
                                             catch_up_.reports_in_wal_through());
        }
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Debug,
                   "MatchingEngineThread: ExecutionReport envelope on connection {} -- not applied (the engine produces reports and applies none)",
                   message.connection_id().get_value());
    } else if (inner_pdu_id == static_cast<int16_t>(pubsub_itc_fw_app::SessionEnded::message_pdu_id) ||
               inner_pdu_id == static_cast<int16_t>(pubsub_itc_fw_app::SessionEndWithdrawn::message_pdu_id) ||
               inner_pdu_id == static_cast<int16_t>(pubsub_itc_fw_app::TradingSchedule::message_pdu_id) ||
               inner_pdu_id == static_cast<int16_t>(pubsub_itc_fw_app::FirmSharesForTheDay::message_pdu_id) ||
               inner_pdu_id == static_cast<int16_t>(pubsub_itc_fw_app::FirmShareChanged::message_pdu_id)) {
        // A record the leading sequencer keeps for itself, for cancel on disconnect, for the day's schedule, or for the
        // firms' shares of new orders and an operator's change of one, which no engine applies. An engine following the
        // WAL, and an engine catching up from a stream of every record, is sent it with every other record and passes
        // over it. During a catch-up it is counted as offered, as a report record is, because the sequencer counts it
        // among the records it sent, and the catch-up is complete only when the two counts agree (R-0101).
        if (role_.role() == MeRole::Reconciling) {
            catch_up_.record_offered(message.seq_no());
        }
    } else {
        // Counted during a catch-up for the same reason as a record whose envelope could not be decoded.
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Error,
                   "MatchingEngineThread: the WAL record at seq={} holds pdu_id {}, which no engine applies -- passed over", message.seq_no(), inner_pdu_id);
        if (role_.role() == MeRole::Reconciling) {
            catch_up_.record_offered(message.seq_no());
        }
    }

    release_pdu_payload(message);
}

void MatchingEngineThread::apply_command(const pubsub_itc_fw::EventMessage& message, const pubsub_itc_fw_app::WalRecordView& envelope,
                                         pubsub_itc_fw::BumpAllocator& arena) {
    const int16_t inner_pdu_id = envelope.pdu_id;
    size_t arena_bytes_needed = 0;
    size_t bytes_consumed = 0;
    // Recorded before anything is applied, and cleared only after the command's reports are sent, so that a process that
    // dies anywhere in between leaves the command in the region for the next one to find (DiedApplyingCheck).
    order_book_.set_applying(message.seq_no());

    if (inner_pdu_id == static_cast<int16_t>(pubsub_itc_fw_app::PduId::PduIdTag::NewOrderSingle)) {
        pubsub_itc_fw_app::NewOrderSingleView view{};
        const size_t arena_bytes_available = arena.bytes_remaining();
        if (!pubsub_itc_fw_app::decode(view, envelope.payload.data, envelope.payload.size, bytes_consumed, arena, arena_bytes_needed)) {
            refuse_unreadable_command(message, envelope, unreadable_new_order(envelope, view, cause_of_failure(arena_bytes_needed, arena_bytes_available)));
        } else {
            // Before the matching work rather than after it, so the stage this closes is the
            // journey to here and the stage it opens is what this component does. New orders
            // only, which is the same set of orders the round trip is measured over; a cancel
            // arriving here is a different journey and belongs to no round trip.
            order_path_metrics::observe_checkpoint(order_in_elapsed_histogram_, envelope.has_gateway_ingress_ns, envelope.gateway_ingress_ns,
                                                   config_.wall_clock->now_ns());

            // Remembered for as long as this one order is being handled. Any acknowledgement the
            // matching engine produces from here until this message is finished with was caused
            // by this order, which is how send_er_to_sequencer can time the acknowledgement
            // leaving without the state machine having to carry the value.
            has_current_order_ingress_ns_ = envelope.has_gateway_ingress_ns;
            current_order_ingress_ns_ = envelope.gateway_ingress_ns;

            const CommandSource source = command_source_for(message.seq_no());
            die_if_named(view.cl_ord_id, fix_common::VoidedKind::new_order, message.seq_no());
            state_machine_.apply_new_order(view, message.seq_no(), envelope.wall_time_ns, envelope.has_trading_date ? envelope.trading_date : 0,
                                           session_identity_from(envelope), source);
            lose_and_regain_lease_if_named(view);
            stop_applying_if_named(view);
            stop_sending_reports_if_named(view);
        }

    } else if (inner_pdu_id == static_cast<int16_t>(pubsub_itc_fw_app::PduId::PduIdTag::OrderCancelRequest)) {
        pubsub_itc_fw_app::OrderCancelRequestView view{};
        if (!pubsub_itc_fw_app::decode(view, envelope.payload.data, envelope.payload.size, bytes_consumed, arena, arena_bytes_needed)) {
            refuse_unreadable_command(message, envelope, unreadable_cancel(envelope));
        } else {
            die_if_named(view.cl_ord_id, fix_common::VoidedKind::cancel, message.seq_no());
            const CommandSource source = command_source_for(message.seq_no());
            state_machine_.apply_cancel(view, message.seq_no(), envelope.wall_time_ns, envelope.has_trading_date ? envelope.trading_date : 0,
                                        session_identity_from(envelope), source);
        }

    } else if (inner_pdu_id == static_cast<int16_t>(pubsub_itc_fw_app::CancelBook::message_pdu_id)) {
        pubsub_itc_fw_app::CancelBookView view{};
        if (!pubsub_itc_fw_app::decode(view, envelope.payload.data, envelope.payload.size, bytes_consumed, arena, arena_bytes_needed)) {
            state_machine_.pass_over_unreadable_command(message.seq_no(), inner_pdu_id, command_source_for(message.seq_no()));
        } else {
            const CommandSource source = command_source_for(message.seq_no());
            apply_cancel_book_command(view, message.seq_no(), envelope.wall_time_ns, envelope.has_trading_date ? envelope.trading_date : 0, source);
        }

    } else if (inner_pdu_id == static_cast<int16_t>(pubsub_itc_fw_app::TechnicalEvent::message_pdu_id)) {
        pubsub_itc_fw_app::TechnicalEventView view{};
        if (!pubsub_itc_fw_app::decode(view, envelope.payload.data, envelope.payload.size, bytes_consumed, arena, arena_bytes_needed)) {
            state_machine_.pass_over_unreadable_command(message.seq_no(), inner_pdu_id, command_source_for(message.seq_no()));
        } else {
            const CommandSource source = command_source_for(message.seq_no());
            apply_technical_event_command(view, message.seq_no(), envelope.wall_time_ns, envelope.has_trading_date ? envelope.trading_date : 0, source);
        }

    } else if (inner_pdu_id == static_cast<int16_t>(pubsub_itc_fw_app::CancelSessionOrders::message_pdu_id)) {
        pubsub_itc_fw_app::CancelSessionOrdersView view{};
        if (!pubsub_itc_fw_app::decode(view, envelope.payload.data, envelope.payload.size, bytes_consumed, arena, arena_bytes_needed)) {
            state_machine_.pass_over_unreadable_command(message.seq_no(), inner_pdu_id, command_source_for(message.seq_no()));
        } else {
            const CommandSource source = command_source_for(message.seq_no());
            const fix_common::SessionIdentity session = fix_common::SessionIdentity::make(view.comp_id, view.gateway_protocol_id);
            const MatchingEngineStateMachine::SessionOrdersCancelled result = state_machine_.apply_cancel_session_orders(
                MatchingEngineStateMachine::SessionCancel{session, view.orders_placed_through, view.most_orders}, message.seq_no(), envelope.wall_time_ns,
                envelope.has_trading_date ? envelope.trading_date : 0, source);
            if (result.applied && result.finished) {
                report_session_orders_cancelled(session, message.seq_no(), result);
            }
        }

    } else if (inner_pdu_id == static_cast<int16_t>(pubsub_itc_fw_app::VoidCommands::message_pdu_id)) {
        pubsub_itc_fw_app::VoidCommandsView view{};
        if (!pubsub_itc_fw_app::decode(view, envelope.payload.data, envelope.payload.size, bytes_consumed, arena, arena_bytes_needed)) {
            state_machine_.pass_over_unreadable_command(message.seq_no(), inner_pdu_id, command_source_for(message.seq_no()));
        } else {
            const CommandSource source = command_source_for(message.seq_no());
            apply_void_commands_command(view, message.seq_no(), source);
        }
    }

    after_applying_a_command();
}

// A piece starts with fewer than the pacing threshold's reports waiting, or it would not have been carried out, so what
// waits on a connection for reports stays below twice that threshold, and well below the lowest limit on waiting sends
// the engine accepts, four times it (docs/availability/pacing_the_engines_reports.md, section 7).
static_assert(static_cast<int64_t>(MatchingEngineStateMachine::orders_per_piece * MatchingEngineStateMachine::sends_per_order_cancelled) <=
                  EngineReportPacing::pause_at_reports,
              "a piece of a cancel must send no more than the reports at which pacing pauses");
// Every report the sequencer may not have received has to be kept, so that it can be sent again after the connection closes:
// those on their way when the engine pauses, and those of the command it is part of the way through.
static_assert(EngineReportSending::numbered_report_capacity >=
                  EngineReportPacing::pause_at_reports +
                      static_cast<int64_t>(MatchingEngineStateMachine::orders_per_piece * MatchingEngineStateMachine::sends_per_order_cancelled),
              "the engine must keep every report that may be on its way");

void MatchingEngineThread::refuse_unreadable_command(const pubsub_itc_fw::EventMessage& message, const pubsub_itc_fw_app::WalRecordView& envelope,
                                                     const UnreadableCommand& command) {
    const CommandSource source = command_source_for(message.seq_no());
    state_machine_.refuse_unreadable_command(command, message.seq_no(), envelope.wall_time_ns, envelope.has_trading_date ? envelope.trading_date : 0,
                                             session_identity_from(envelope), source);
}

void MatchingEngineThread::after_applying_a_command() {
    if (!state_machine_.cancel_under_way()) {
        order_book_.set_applying(0);
    }
    cancel_pieces_.after_command();
}

void MatchingEngineThread::CancelPiecesLinks::set_commands_paused(bool paused) {
    for (const pubsub_itc_fw::ConnectionID& connection : owner_.sequencer_order_connection_ids_) {
        if (paused) {
            owner_.pause_reading(connection);
        } else {
            owner_.resume_reading(connection);
        }
    }
}

void MatchingEngineThread::CancelPiecesLinks::post_continuation() {
    owner_.post_message(owner_.get_thread_id(), pubsub_itc_fw::EventMessage::create_itc_message(owner_.get_thread_id(), nullptr, 0));
}

bool MatchingEngineThread::CancelPiecesLinks::carry_out_piece() {
    const std::optional<MatchingEngineStateMachine::CancelFinished> finished = owner_.state_machine_.continue_cancel();
    if (!finished.has_value()) {
        return false;
    }
    if (finished->command == MatchingEngineStateMachine::CancelFinished::Command::cancel_book) {
        owner_.report_cancel_book(owner_.cancel_book_under_way_, finished->book);
        owner_.cancel_book_under_way_ = 0;
    } else if (finished->command == MatchingEngineStateMachine::CancelFinished::Command::cancel_session_orders) {
        owner_.report_session_orders_cancelled(finished->session_cancelled, finished->sequence_number, finished->session);
    }
    owner_.order_book_.set_applying(0);
    return true;
}

bool MatchingEngineThread::CancelPiecesLinks::cancel_under_way() const {
    return owner_.state_machine_.cancel_under_way();
}

void MatchingEngineThread::CancelPiecesLinks::act_on(const pubsub_itc_fw::EventMessage& message) {
    owner_.on_framework_pdu_message(message);
}

void MatchingEngineThread::die_if_named(std::string_view cl_ord_id, fix_common::VoidedKind kind, int64_t sequence_number) {
    const std::string& named = config_.test_events.die_applying_cl_ord_id;
    if (named.empty() || cl_ord_id != named) {
        return;
    }
    // A command applied already is passed over, and a voided one is rejected, so neither would reach what kills it.
    if (sequence_number <= state_machine_.highest_applied() || state_machine_.voids().voiding(sequence_number, kind) != nullptr) {
        return;
    }
    if (config_.test_events.die_applying_once && died_applying_check_.command() == sequence_number) {
        return;
    }
    // Written straight to the standard error: the Quill log is written by a thread of its own, which the abort stops.
    fmt::print(stderr, "MatchingEngineThread: dying applying the command {} at seq={}, as [test_events] die_applying_cl_ord_id says\n", named, sequence_number);
    std::fflush(stderr); // NOLINT(cert-err33-c) -- the process aborts next whatever the flush returns
    std::abort();
}

void MatchingEngineThread::stop_sending_reports_if_named(const pubsub_itc_fw_app::NewOrderSingleView& view) {
    const std::string& named = config_.test_events.stop_sending_reports_after_cl_ord_id;
    if (named.empty() || view.cl_ord_id != named || stopped_sending_reports_by_test_ || (ha_enabled_ && role_.role() != MeRole::Leader)) {
        return;
    }
    stopped_sending_reports_by_test_ = true;
    PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Warning,
               "MatchingEngineThread: applied the new order {}, which [test_events] stop_sending_reports_after_cl_ord_id names -- holding every report from "
               "now on, while applying commands, staying connected and renewing the lease",
               named);
}

void MatchingEngineThread::stop_applying_if_named(const pubsub_itc_fw_app::NewOrderSingleView& view) {
    const std::string& named = config_.test_events.stop_applying_after_cl_ord_id;
    if (named.empty() || view.cl_ord_id != named || stopped_applying_by_test_ || (ha_enabled_ && role_.role() != MeRole::Leader)) {
        return;
    }
    stopped_applying_by_test_ = true;
    PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Warning,
               "MatchingEngineThread: applied the new order {}, which [test_events] stop_applying_after_cl_ord_id names -- applying no further command, "
               "while staying connected and renewing the lease",
               named);
}

void MatchingEngineThread::lose_and_regain_lease_if_named(const pubsub_itc_fw_app::NewOrderSingleView& view) {
    const std::string& named = config_.test_events.lose_and_regain_lease_after_cl_ord_id;
    if (named.empty() || view.cl_ord_id != named || lost_and_regained_lease_ || !ha_enabled_ || role_.role() != MeRole::Leader) {
        return;
    }
    lost_and_regained_lease_ = true;
    // From a timer rather than here, so that the order is finished with first, as it is when a lease runs out between
    // two orders.
    start_timer(lose_and_regain_lease_timer_id_, std::chrono::milliseconds{1});
}

CommandSource MatchingEngineThread::command_source_for(int64_t sequence_number) {
    current_command_follows_ = keeps_its_reports();
    if (following_the_wal()) {
        // Applied as a catch-up applies a command: one applied already is passed over, and the book is published after
        // every command. None of its reports is sent: the leader's are the ones the members are sent.
        return CommandSource::catch_up;
    }
    if (role_.role() != MeRole::Reconciling) {
        return CommandSource::live;
    }
    // Counted before the state machine decides anything, a refusal included: the catch-up is complete
    // when every record has been offered, and a record refused before it was counted would leave it
    // looking incomplete for ever (R-0101).
    catch_up_.record_offered(sequence_number);
    return CommandSource::catch_up;
}

void MatchingEngineThread::EngineOutputs::send_report(const pubsub_itc_fw_app::ExecutionReport& report, int64_t produced_by, int64_t answers,
                                                      const fix_common::SessionIdentity& session, ReportIsRepeat repeat) {
    // Whether the WAL holds every report of a command is a question about the command that produced the report, which a
    // cancel answering no member's command has as much as any other report.
    if (owner_.current_command_follows_) {
        ++owner_.followed_reports_withheld_;
        if (produced_by <= owner_.catch_up_.reports_in_wal_through()) {
            owner_.catch_up_.report_left_out(); // the WAL holds every report of this command already
            return;
        }
        owner_.keep_report(report, produced_by, answers, session);
        return;
    }
    // Every report a catch-up produces is marked as a possible repeat, and no other report is. One for a command the WAL
    // already holds every report of is not sent: the member has it, or is sent it, by the sequencers.
    if (repeat == ReportIsRepeat::yes) {
        if (produced_by <= owner_.catch_up_.reports_in_wal_through()) {
            owner_.catch_up_.report_left_out();
            return;
        }
        owner_.catch_up_.report_sent();
    }
    owner_.send_er_to_sequencer(report, produced_by, answers, session, repeat);
}

void MatchingEngineThread::EngineOutputs::order_outcome(const fix_common::SessionIdentity& session, std::string_view cl_ord_id,
                                                        pubsub_itc_fw_app::OrderOutcomeKind outcome, ReportIsRepeat repeat, int64_t sequence_number,
                                                        std::string_view orig_cl_ord_id) {
    owner_.report_order_outcome(session, cl_ord_id, outcome, repeat, sequence_number, orig_cl_ord_id);
}

void MatchingEngineThread::EngineOutputs::order_accepted() {
    // Counts orders accepted onto the book, not order PDUs arriving: a catch-up applies orders to the
    // book without this, and a follower discards them, so counting arrivals would make the series jump
    // by the whole replayed backlog at each change of leader and stop meaning orders the venue processed.
    owner_.orders_processed_counter_.increment();
}

void MatchingEngineThread::EngineOutputs::order_refused_for_a_full_book() {
    owner_.orders_refused_full_book_counter_.increment();
}

bool MatchingEngineThread::holding_reports_until_entitled() const {
    // Only a catch-up done at startup. A promotion's catch-up is a different case: that instance
    // has been told it will lead, and its reports go out as they are produced. With high
    // availability off there is no peer to defer to and nothing to wait for.
    // A test's setting, [test_events] stop_sending_reports_after_cl_ord_id, holds every report as well.
    return role_.holding_reports_until_entitled() || stopped_sending_reports_by_test_;
}

void MatchingEngineThread::send_er_to_sequencer(const pubsub_itc_fw_app::ExecutionReport& execution_report, int64_t produced_by, int64_t answers,
                                                const fix_common::SessionIdentity& session, ReportIsRepeat repeat) {
    // Encode the ER, then wrap it in a WalRecord envelope. The echoed seq_no travels in
    // the transport header, which is how the leading sequencer usually routes an ER: it looks
    // the order's sequence up and finds the session that placed it. The session identity on
    // the envelope says whose order the report is about without saying where that member is,
    // which the ME cannot know and which may have changed. It is what routes a report with
    // no originating sequence, such as the seq_no==0 cancel-on-failover reports, and a report
    // a sequencer kept while it was not leading, which has no record of who sent which order.
    // Measure then fit: a zero-size out buffer makes encode report bytes_needed, then
    // the reusable buffer is grown to hold it -- no fixed cap that could silently drop
    // an over-large ER, and no per-ER allocation once the buffer reaches its high-water
    // mark.
    size_t bytes_written = 0;
    size_t bytes_needed = 0;
    [[maybe_unused]] const bool measured = pubsub_itc_fw_app::encode(execution_report, nullptr, 0, bytes_written, bytes_needed);
    if (execution_report_encode_buffer_.size() < bytes_needed) {
        execution_report_encode_buffer_.resize(bytes_needed);
    }
    if (!pubsub_itc_fw_app::encode(execution_report, execution_report_encode_buffer_.data(), execution_report_encode_buffer_.size(), bytes_written,
                                   bytes_needed)) {
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Error, "MatchingEngineThread: failed to encode ExecutionReport ({} bytes needed) -- not sent",
                   bytes_needed);
        return;
    }

    // Sent to both sequencers, or kept: while this instance is becoming current without having been told it may serve,
    // or while there is no connection for reports. Only a report sent now is timed.
    const EngineReportSending::Report report{execution_report_encode_buffer_.data(),
                                             bytes_written,
                                             answers,
                                             produced_by,
                                             &session,
                                             repeat == ReportIsRepeat::yes,
                                             has_current_order_ingress_ns_,
                                             current_order_ingress_ns_};
    // Kept before it is sent, so that it is there for an engine started again if this process dies before the WAL has it.
    keep_recent_report(report);
    if (!report_sending_.send(report, epoch_, holding_reports_until_entitled())) {
        return;
    }
    if (execution_report.ord_status == pubsub_itc_fw_app::OrdStatus::New) {
        order_path_metrics::observe_checkpoint(execution_report_out_elapsed_histogram_, has_current_order_ingress_ns_, current_order_ingress_ns_,
                                               config_.wall_clock->now_ns());
    }
}

void MatchingEngineThread::ReportSendingLinks::send_report(const pubsub_itc_fw::ConnectionID& connection, int64_t seq_no,
                                                           const pubsub_itc_fw_app::WalRecord& envelope) {
    owner_.send_pdu(connection, pubsub_itc_fw_app::WalRecord::message_pdu_id, seq_no, envelope,
                    pubsub_itc_fw::SendLatencyClass{pubsub_itc_fw::SendLatencyClass::Waited});
    owner_.report_pacing_.report_sent(connection, seq_no, static_cast<int64_t>(envelope.payload.size));
}

void MatchingEngineThread::ReportPacingLinks::pause_reading_commands() {
    PUBSUB_LOG(owner_.get_logger(), pubsub_itc_fw::FwLogLevel::Debug,
               "MatchingEngineThread: {} reports may still be waiting to be written to the leading sequencer, and the limits are {} reports and {} bytes -- "
               "reading the commands from the sequencers paused",
               owner_.report_pacing_.not_known_written(owner_.report_pacing_.paced_connection()), EngineReportPacing::pause_at_reports,
               owner_.config_.order_book_reports_waiting_bytes_maximum);
    owner_.cancel_pieces_.pacing_pauses();
}

void MatchingEngineThread::ReportPacingLinks::resume_reading_commands() {
    PUBSUB_LOG_STR(owner_.get_logger(), pubsub_itc_fw::FwLogLevel::Debug,
                   "MatchingEngineThread: the leading sequencer has read the reports waiting -- reading the commands from the sequencers again");
    // A cancel waiting for the reports to be written goes on with its next piece.
    owner_.cancel_pieces_.pacing_resumes();
}

void MatchingEngineThread::ReportPacingLinks::request_written_notification(const pubsub_itc_fw::ConnectionID& connection) {
    owner_.request_writable_notification(connection);
}

void MatchingEngineThread::on_connection_writable(pubsub_itc_fw::ConnectionID id) {
    report_pacing_.connection_written(id);
    report_sending_.connection_written(id);
}

int64_t MatchingEngineThread::reports_held_for_leading_sequencer() const {
    // Reports held only for the sequencer that does not lead, or for one whose connection is down, wait for a connection,
    // not for this engine: the leading sequencer must not take them as reports this engine has stopped sending.
    const pubsub_itc_fw::ConnectionID& primary = report_sending_.connection(EngineReportSending::Sequencer::primary);
    const pubsub_itc_fw::ConnectionID& secondary = report_sending_.connection(EngineReportSending::Sequencer::secondary);
    const bool primary_leads = primary.is_valid() && primary_sequencer_role_.role == pubsub_itc_fw_app::Role::leader;
    const bool secondary_leads = secondary.is_valid() && secondary_sequencer_role_.role == pubsub_itc_fw_app::Role::leader;
    if (primary_leads && (!secondary_leads || primary_sequencer_role_.epoch >= secondary_sequencer_role_.epoch)) {
        return static_cast<int64_t>(report_sending_.held_not_sent_to(EngineReportSending::Sequencer::primary));
    }
    if (secondary_leads) {
        return static_cast<int64_t>(report_sending_.held_not_sent_to(EngineReportSending::Sequencer::secondary));
    }
    return 0;
}

void MatchingEngineThread::pace_on_leading_sequencer() {
    const pubsub_itc_fw::ConnectionID& primary = report_sending_.connection(EngineReportSending::Sequencer::primary);
    const pubsub_itc_fw::ConnectionID& secondary = report_sending_.connection(EngineReportSending::Sequencer::secondary);
    const bool primary_leads = primary.is_valid() && primary_sequencer_role_.role == pubsub_itc_fw_app::Role::leader;
    const bool secondary_leads = secondary.is_valid() && secondary_sequencer_role_.role == pubsub_itc_fw_app::Role::leader;
    if (primary_leads && (!secondary_leads || primary_sequencer_role_.epoch >= secondary_sequencer_role_.epoch)) {
        report_pacing_.pace_on(primary);
    } else if (secondary_leads) {
        report_pacing_.pace_on(secondary);
    } else {
        report_pacing_.pace_on(pubsub_itc_fw::ConnectionID{});
    }
}

void MatchingEngineThread::handle_statement_from_sequencer(const pubsub_itc_fw::EventMessage& message) {
    auto& arena_buffer = decode_arena_buffer();
    pubsub_itc_fw::BumpAllocator arena(arena_buffer.data(), arena_buffer.size());
    size_t arena_bytes_needed = 0;
    size_t bytes_consumed = 0;
    pubsub_itc_fw::StatementFromAnotherPairView view{};
    if (!pubsub_itc_fw::decode(view, message.payload(), static_cast<size_t>(message.payload_size()), bytes_consumed, arena, arena_bytes_needed)) {
        PUBSUB_LOG_STR(get_logger(), pubsub_itc_fw::FwLogLevel::Error, "MatchingEngineThread: failed to decode a StatementFromAnotherPair -- dropping");
        return;
    }
    if (view.pair_id != fix_common::pair_id_of(pubsub_itc_fw_app::ComponentGroup::matching_engine) ||
        view.maker_pair_id != fix_common::pair_id_of(pubsub_itc_fw_app::ComponentGroup::sequencer)) {
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Warning,
                   "MatchingEngineThread: a statement by pair {} about pair {}, not the sequencers' about the matching engines -- dropping", view.maker_pair_id,
                   view.pair_id);
        return;
    }
    if (statement_from_sequencer_.offer(pubsub_itc_fw::HeldStatementFromAnotherPair::Statement{
            view.maker_epoch, view.number, pubsub_itc_fw::InstancesBarredFromLeading{view.first_may_not_lead, view.second_may_not_lead}})) {
        apply_statement_from_sequencer();
        stop_if_barred_after_leading(view.maker_epoch, view.number);
    }
}

void MatchingEngineThread::stop_if_barred_after_leading(int32_t statement_epoch, int64_t statement_number) {
    if (!ha_enabled_ || !has_led_ || stopping_because_barred_ || !statement_from_sequencer_.barred_instances().contains(config_.instance_id)) {
        return;
    }
    stopping_because_barred_ = true;
    PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Error,
               "MatchingEngineThread: the leading sequencer says this engine (instance {}) may not lead (statement {} at epoch {}), having judged it to "
               "have stopped working while it led -- stopping with a failure status, so that it can come back only as a new process",
               config_.instance_id, statement_number, statement_epoch);
    if (test_events_.has_value()) {
        test_events_->send_event(pubsub_itc_fw_app::StoppingBecauseBarred::message_pdu_id,
                                 pubsub_itc_fw_app::StoppingBecauseBarred{process_started_ns_, statement_epoch, statement_number});
    }
    get_reactor().shutdown_for_a_failure("the leading sequencer says this matching engine may not lead, having judged it to have stopped working");
}

void MatchingEngineThread::apply_statement_from_sequencer() {
    if (lease_agent_.has_value()) {
        lease_agent_->set_instances_said_may_not_lead(statement_from_sequencer_.barred_instances());
    }
}

void MatchingEngineThread::handle_sequencer_role_announcement(const pubsub_itc_fw::EventMessage& message) {
    auto& arena_buffer = decode_arena_buffer();
    pubsub_itc_fw::BumpAllocator arena(arena_buffer.data(), arena_buffer.size());
    size_t arena_bytes_needed = 0;
    size_t bytes_consumed = 0;
    pubsub_itc_fw_app::RoleAnnouncementView announcement{};
    if (!pubsub_itc_fw_app::decode(announcement, message.payload(), static_cast<size_t>(message.payload_size()), bytes_consumed, arena, arena_bytes_needed)) {
        PUBSUB_LOG_STR(get_logger(), pubsub_itc_fw::FwLogLevel::Error, "MatchingEngineThread: failed to decode a sequencer's RoleAnnouncement -- dropping");
        return;
    }
    const pubsub_itc_fw::ConnectionID& connection = message.connection_id();
    const bool from_primary = connection == report_sending_.connection(EngineReportSending::Sequencer::primary);
    if (!from_primary && connection != report_sending_.connection(EngineReportSending::Sequencer::secondary)) {
        return;
    }
    AnnouncedSequencerRole& announced = from_primary ? primary_sequencer_role_ : secondary_sequencer_role_;
    const char* which = from_primary ? "primary" : "secondary";
    announced.role = announcement.current_role;
    announced.epoch = announcement.epoch;
    // A sequencer leading at a later epoch has made no statement yet: one an earlier leadership made no longer stands.
    if (statement_from_sequencer_.maker_epoch_known(announcement.epoch)) {
        apply_statement_from_sequencer();
    }
    PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info,
               "MatchingEngineThread: the {} sequencer (instance {}) says on connection {} that it is {} at epoch {}", which, announcement.instance_id,
               connection.get_value(), pubsub_itc_fw_app::to_string(announcement.current_role), announcement.epoch);
    pace_on_leading_sequencer();
}

void MatchingEngineThread::ask_which_reports_were_received(const pubsub_itc_fw::ConnectionID& connection) {
    send_pdu(connection, pubsub_itc_fw_app::ReportsReceivedQuery::message_pdu_id, 0,
             pubsub_itc_fw_app::ReportsReceivedQuery{static_cast<int64_t>(config_.instance_id)});
}

void MatchingEngineThread::handle_reports_received(const pubsub_itc_fw::EventMessage& message) {
    auto& arena_buffer = decode_arena_buffer();
    pubsub_itc_fw::BumpAllocator arena(arena_buffer.data(), arena_buffer.size());
    size_t arena_bytes_needed = 0;
    size_t bytes_consumed = 0;
    pubsub_itc_fw_app::ReportsReceivedView view{};
    if (!pubsub_itc_fw_app::decode(view, message.payload(), static_cast<size_t>(message.payload_size()), bytes_consumed, arena, arena_bytes_needed)) {
        PUBSUB_LOG_STR(get_logger(), pubsub_itc_fw::FwLogLevel::Error, "MatchingEngineThread: failed to decode a sequencer's ReportsReceived -- dropping");
        return;
    }
    for (const EngineReportSending::Sequencer sequencer : {EngineReportSending::Sequencer::primary, EngineReportSending::Sequencer::secondary}) {
        if (message.connection_id() == report_sending_.connection(sequencer)) {
            report_sending_.received_through(sequencer, NumberedReports::Position{view.report_engine_epoch, view.report_number});
        }
    }
}

void MatchingEngineThread::ReportSendingLinks::reports_lost(EngineReportSending::Sequencer sequencer, const NumberedReports::Position& received,
                                                            const NumberedReports::Position& lost) {
    // To a sequencer that follows, such as one started late in the day, it is no loss: the WAL it is sent holds the reports.
    const bool primary = sequencer == EngineReportSending::Sequencer::primary;
    const bool leads = (primary ? owner_.primary_sequencer_role_ : owner_.secondary_sequencer_role_).role == pubsub_itc_fw_app::Role::leader;
    PUBSUB_LOG(owner_.get_logger(), leads ? pubsub_itc_fw::FwLogLevel::Error : pubsub_itc_fw::FwLogLevel::Info,
               "MatchingEngineThread: the {} sequencer, which {}, received the reports through number {} under epoch {}, and those up to number {} under "
               "epoch {} can no longer be sent to it, because later ones have taken their place{}",
               primary ? "primary" : "secondary", leads ? "leads" : "does not lead", received.number, received.epoch, lost.number, lost.epoch,
               leads ? " -- their members may not be told" : "");
}

void MatchingEngineThread::ReportSendingLinks::reports_held(int64_t count) {
    if (owner_.test_events_.has_value()) {
        owner_.test_events_->send_event(pubsub_itc_fw_app::ReportsHeld::message_pdu_id, pubsub_itc_fw_app::ReportsHeld{count});
    }
}

void MatchingEngineThread::ReportSendingLinks::reports_released(pubsub_itc_fw_app::ReleaseReason reason, int64_t count) {
    if (owner_.test_events_.has_value()) {
        owner_.test_events_->send_event(pubsub_itc_fw_app::ReportsReleased::message_pdu_id, pubsub_itc_fw_app::ReportsReleased{reason, count});
    }
}

void MatchingEngineThread::ReportSendingLinks::reports_discarded(int64_t count) {
    if (owner_.test_events_.has_value()) {
        owner_.test_events_->send_event(pubsub_itc_fw_app::ReportsDiscarded::message_pdu_id, pubsub_itc_fw_app::ReportsDiscarded{count});
    }
}

void MatchingEngineThread::on_timer_event(pubsub_itc_fw::TimerID id) {
    if (id == book_metrics_timer_id_) {
        publish_book_metrics();
        return;
    }

    if (id == lose_and_regain_lease_timer_id_) {
        // What the lease agent reports when the lease runs out and the peer grants another before the request to follow
        // is answered, one after the other, as on the death of both arbiters (BUG-0218).
        PUBSUB_LOG_STR(get_logger(), pubsub_itc_fw::FwLogLevel::Warning,
                       "MatchingEngineThread: acting as if the lease ran out and was at once granted again, as [test_events] "
                       "lose_and_regain_lease_after_cl_ord_id says");
        act_on(pubsub_itc_fw::PairLeaseAgent::Change::StoppedLeading);
        act_on(pubsub_itc_fw::PairLeaseAgent::Change::BecameLeader);
        return;
    }

    if (id == reconciliation_timer_id_) {
        catch_up_.on_retry_tick(role_.role() == MeRole::Reconciling, catch_up_context());
        return;
    }

    if (id == peer_answer_timer_id_) {
        died_applying_check_.peer_answer_timer_fired();
        return;
    }

    if (id == void_request_timer_id_) {
        died_applying_check_.void_request_timer_fired();
        return;
    }

    if (id == lease_tick_timer_id_) {
        act_on(pubsub_itc_fw::required_value(lease_agent_, "MatchingEngineThread: the lease agent").on_tick(std::chrono::steady_clock::now()));
        return;
    }
}

void MatchingEngineThread::on_itc_message([[maybe_unused]] const pubsub_itc_fw::EventMessage& message) {
    // The only message this thread sends itself: carry on with the cancel under way.
    cancel_pieces_.continuation_arrived();
}

// HA state machine (Slice C+D)

void MatchingEngineThread::publish_book_metrics() {
    // capacity() spans both tables while the book is being moved into a larger one,
    // so it steps up during a migration and back down when the old table goes. That
    // is the memory genuinely held at that moment, and migrating_ is published
    // alongside it so a step in slots is not mistaken for a step in the book.
    book_metrics_.update(order_book_.size(), order_book_.capacity(), order_book_.is_migrating(),
                         book_growth_reporter_.largest_allocation_bytes.load(std::memory_order_relaxed));
}

void MatchingEngineThread::set_epoch(int32_t new_epoch) {
    if (new_epoch < epoch_) {
        // Nothing should ask for this. Refusing keeps the counter monotonic even if
        // some future caller gets it wrong, because an epoch that moves backwards
        // silently disarms every downstream check at once.
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Warning, "MatchingEngineThread: refusing to move epoch backwards ({} -> {}) -- keeping {}", epoch_,
                   new_epoch, epoch_);
        return;
    }
    if (new_epoch == epoch_) {
        return;
    }

    const int32_t previous = epoch_;
    epoch_ = new_epoch;

    // Written before the new epoch is acted on, so a crash in the gap cannot bring
    // the node back believing it still owns a generation it has spent. An epoch this
    // instance asked to lead in was written before it asked, and is not written again.
    if (!epoch_recording_.record(epoch_, config_.lease.period)) {
        // Carry on in the new generation regardless. Stopping would take out a
        // matching engine that is otherwise healthy, and the in-memory epoch is
        // still correct for as long as this process lives. What is lost is the
        // guarantee across a restart, and that is worth an alert.
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Error,
                   "MatchingEngineThread: epoch advanced {} -> {} but could not be written to {} -- a restart from here may reuse a spent generation", previous,
                   epoch_, epoch_recording_.path());
        return;
    }
    PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info, "MatchingEngineThread: epoch advanced {} -> {} (recorded)", previous, epoch_);
}

const char* MatchingEngineThread::me_role_name(MeRole role) {
    switch (role) {
        case MeRole::Unknown:
            return "UNKNOWN";
        case MeRole::Follower:
            return "FOLLOWER";
        case MeRole::Reconciling:
            return "RECONCILING";
        case MeRole::Leader:
            return "LEADER";
    }
    return "UNKNOWN";
}

void MatchingEngineThread::adopt_leader_role() {
    if (role_.role() == MeRole::Leader) {
        return;
    }
    PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info, "MatchingEngineThread: adopting LEADER role (epoch={})", epoch_);
    report_role_change(role_.role(), MeRole::Leader);
    role_.became_leader();
    has_led_ = true;
    keep_looking_for_work_while_leading();
    announce_role();

    // This instance is going to serve, so anything it caught up on and held back is owed to the
    // members who placed those orders.
    if (!stopped_sending_reports_by_test_) {
        report_sending_.release_now_serving(epoch_);
    }
}

void MatchingEngineThread::act_on(pubsub_itc_fw::PairLeaseAgent::Change change) {
    // On taking the lead the epoch was written before the request was sent, so nothing is written here then.
    const auto recording_began = std::chrono::steady_clock::now();
    set_epoch(pubsub_itc_fw::required_value(lease_agent_, "MatchingEngineThread: the lease agent").highest_epoch());
    const auto spent_recording = std::chrono::steady_clock::now() - recording_began;
    switch (change) {
        case pubsub_itc_fw::PairLeaseAgent::Change::BecameLeader:
            // How much of the lease is left now that the epoch is recorded, and how long recording it took since the grant.
            epoch_recording_.acted_on_taking_the_lead(pubsub_itc_fw::required_value(lease_agent_, "MatchingEngineThread: the lease agent").lease_expires_at(),
                                                      std::chrono::steady_clock::now(), spent_recording);
            // The lease settles the role. An instance that is not already leading catches up from
            // the WAL before it acts on it, whatever it has done so far.
            become_leader_when_current();
            if (peer_settings_check_.has_value()) {
                static_cast<void>(peer_settings_check_->bar_peer_if_settings_differ());
            }
            break;
        case pubsub_itc_fw::PairLeaseAgent::Change::StoppedLeading:
            // Said at Error if a slow record of the epoch, before this instance acted on the lead, is the probable cause.
            static_cast<void>(epoch_recording_.stopped_leading(config_.lease.period));
            // Stops matching at once, whatever it was doing, and tells the sequencers so they stop
            // routing orders here.
            enter_follower_state();
            break;
        case pubsub_itc_fw::PairLeaseAgent::Change::AgreedPeerLeads: {
            const int32_t peer_epoch = pubsub_itc_fw::required_value(lease_agent_, "MatchingEngineThread: the lease agent").highest_epoch();
            if (role_.catching_up() && !role_.catching_up_to_lead()) {
                // Catching up at startup: follow once the catch-up ends.
                role_.note_peer_leader(peer_instance_id(), peer_epoch);
            } else if (role_.role() == MeRole::Unknown) {
                static_cast<void>(follow_peer_claiming_leadership(peer_instance_id(), peer_epoch));
            }
            break;
        }
        case pubsub_itc_fw::PairLeaseAgent::Change::Nothing:
            break;
    }
    release_held_sequencer_connections();
}

void MatchingEngineThread::EngineLeaseLinks::send_request_to_peer(const pubsub_itc_fw::LeaseRequest& request) {
    const pubsub_itc_fw::ConnectionID peer =
        owner_.outbound_peer_connection_id_.is_valid() ? owner_.outbound_peer_connection_id_ : owner_.inbound_peer_connection_id_;
    if (peer.is_valid()) {
        owner_.send_pdu(peer, pubsub_itc_fw::LeaseRequest::message_pdu_id, 0, request);
    }
}

void MatchingEngineThread::EngineLeaseLinks::send_request_to_third_voter(const pubsub_itc_fw::LeaseRequest& request) {
    // Both arbiters: only the active one answers, and which one that is may have changed.
    for (const pubsub_itc_fw::ConnectionID& connection_id : {owner_.arbiter_primary_connection_id_, owner_.arbiter_secondary_connection_id_}) {
        if (connection_id.is_valid()) {
            owner_.send_pdu(connection_id, pubsub_itc_fw::LeaseRequest::message_pdu_id, 0, request);
        }
    }
}

void MatchingEngineThread::EngineLeaseLinks::send_grant(const pubsub_itc_fw::ConnectionID& connection_id, const pubsub_itc_fw::LeaseGrant& grant) {
    owner_.send_pdu(connection_id, pubsub_itc_fw::LeaseGrant::message_pdu_id, 0, grant);
}

void MatchingEngineThread::EngineTestEventLinks::send_test_event(const pubsub_itc_fw::ConnectionID& connection, int16_t pdu_id, const uint8_t* bytes,
                                                                 size_t size) {
    owner_.send_pdu_payload(connection, pdu_id, 0, bytes, size);
}

namespace {

// An engine role as a test event names it: an instance still becoming current neither leads nor follows yet.
pubsub_itc_fw::LeadershipRole leadership_role(MeRole role) {
    switch (role) {
        case MeRole::Leader:
            return pubsub_itc_fw::LeadershipRole::Leader;
        case MeRole::Follower:
            return pubsub_itc_fw::LeadershipRole::Follower;
        case MeRole::Unknown:
        case MeRole::Reconciling:
            break;
    }
    return pubsub_itc_fw::LeadershipRole::Unknown;
}

} // un-named namespace

void MatchingEngineThread::keep_looking_for_work_while_leading() {
    // The configured time to look for work before sleeping applies only while this instance leads. A leader is on the
    // order path, and a reactor that sleeps between orders costs each order the time an idle core takes to wake (about
    // 20 microseconds a round trip, BUG-0151). An instance that follows or is catching up is not on the order path, and
    // looking would hold a core for nothing.
    const bool leads = role_.role() == MeRole::Leader;
    get_reactor().set_spin_before_block(leads ? config_.reactor_spin_before_block : std::chrono::microseconds{0});
}

void MatchingEngineThread::report_role_change(MeRole from, MeRole to) {
    if (test_events_.has_value()) {
        test_events_->role_changed("MatchingEngineThread", static_cast<int64_t>(config_.instance_id), leadership_role(from), leadership_role(to), epoch_);
    }
}

void MatchingEngineThread::report_catch_up(pubsub_itc_fw_app::CatchUpStage stage, int64_t through_seq_no, int64_t records_sent) {
    if (!test_events_.has_value()) {
        return;
    }
    pubsub_itc_fw_app::CatchUp event{};
    event.stage = stage;
    event.through_seq_no = through_seq_no;
    event.records_applied = catch_up_.records_seen();
    event.records_sent = records_sent;
    event.reports_sent = catch_up_.reports_sent();
    event.book_size = static_cast<int64_t>(order_book_.size());
    event.reports_left_out = catch_up_.reports_left_out();
    test_events_->send_event(pubsub_itc_fw_app::CatchUp::message_pdu_id, event);
}

void MatchingEngineThread::report_present_state() {
    if (!test_events_.has_value()) {
        return;
    }
    if (!region_unusable_reason_.empty()) {
        test_events_->send_event(pubsub_itc_fw_app::RegionUnusable::message_pdu_id, pubsub_itc_fw_app::RegionUnusable{region_unusable_reason_});
    }
    if (halt_reason_.has_value()) {
        test_events_->send_event(pubsub_itc_fw_app::Halted::message_pdu_id, pubsub_itc_fw_app::Halted{*halt_reason_});
    }
    if (peer_settings_check_.has_value()) {
        peer_settings_check_->report_present_state();
    }
    const std::optional<pubsub_itc_fw_app::DiedApplyingOutcome>& died_applying = died_applying_check_.outcome();
    if (died_applying.has_value()) {
        test_events_->send_event(pubsub_itc_fw_app::DiedApplying::message_pdu_id,
                                 pubsub_itc_fw_app::DiedApplying{died_applying_check_.command(), *died_applying});
    }
    if (role_.role() == MeRole::Reconciling) {
        report_catch_up(pubsub_itc_fw_app::CatchUpStage::Started, catch_up_.position(), 0);
        return;
    }
    if (!role_.catch_up_completed()) {
        return;
    }
    report_catch_up(pubsub_itc_fw_app::CatchUpStage::Completed, catch_up_.position(), catch_up_.last_records_sent());
    if (role_.role() == MeRole::Unknown) {
        report_catch_up(pubsub_itc_fw_app::CatchUpStage::CurrentAndWaiting, catch_up_.position(), catch_up_.last_records_sent());
    }
}

void MatchingEngineThread::report_order_outcome(const fix_common::SessionIdentity& session, std::string_view cl_ord_id,
                                                pubsub_itc_fw_app::OrderOutcomeKind outcome, ReportIsRepeat repeat, int64_t sequence_number,
                                                std::string_view orig_cl_ord_id) {
    if (!test_events_.has_value() || !config_.test_events.reports_orders_of(session.comp_id_view())) {
        return;
    }
    pubsub_itc_fw_app::OrderOutcome event{};
    event.comp_id = session.comp_id_view();
    event.cl_ord_id = cl_ord_id;
    event.orig_cl_ord_id = orig_cl_ord_id;
    event.outcome = outcome;
    event.during_catch_up = repeat == ReportIsRepeat::yes;
    event.seq_no = sequence_number;
    test_events_->send_event(pubsub_itc_fw_app::OrderOutcome::message_pdu_id, event);
}

void MatchingEngineThread::EngineLeaseLinks::send_refusal(const pubsub_itc_fw::ConnectionID& connection_id, const pubsub_itc_fw::LeaseRefusal& refusal) {
    owner_.send_pdu(connection_id, pubsub_itc_fw::LeaseRefusal::message_pdu_id, 0, refusal);
}

void MatchingEngineThread::handle_lease_request(const pubsub_itc_fw::ConnectionID& connection_id, const pubsub_itc_fw::EventMessage& message) {
    auto& arena_buffer = decode_arena_buffer();
    pubsub_itc_fw::BumpAllocator arena(arena_buffer.data(), arena_buffer.size());
    arena.reset();
    size_t arena_bytes_needed = 0;
    size_t bytes_consumed = 0;
    pubsub_itc_fw::LeaseRequestView request{};
    if (!pubsub_itc_fw::decode(request, message.payload(), static_cast<size_t>(message.payload_size()), bytes_consumed, arena, arena_bytes_needed)) {
        PUBSUB_LOG_STR(get_logger(), pubsub_itc_fw::FwLogLevel::Error, "MatchingEngineThread: failed to decode LeaseRequest -- dropping");
        return;
    }
    if (fix_common::group_of(request.pair_id) != pubsub_itc_fw_app::ComponentGroup::matching_engine || !lease_agent_.has_value()) {
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Warning, "MatchingEngineThread: LeaseRequest for group={} -- dropping",
                   pubsub_itc_fw_app::to_string(fix_common::group_of(request.pair_id)));
        return;
    }
    act_on(lease_agent_->on_request(
        connection_id, request.candidate_instance_id, request.epoch, request.request_id,
        pubsub_itc_fw::LeaderStatement{request.statement_leader_id, request.statement_epoch, request.statement_number, request.peer_may_lead},
        std::chrono::steady_clock::now()));
}

void MatchingEngineThread::handle_lease_grant(const pubsub_itc_fw::EventMessage& message) {
    auto& arena_buffer = decode_arena_buffer();
    pubsub_itc_fw::BumpAllocator arena(arena_buffer.data(), arena_buffer.size());
    arena.reset();
    size_t arena_bytes_needed = 0;
    size_t bytes_consumed = 0;
    pubsub_itc_fw::LeaseGrantView grant{};
    if (!pubsub_itc_fw::decode(grant, message.payload(), static_cast<size_t>(message.payload_size()), bytes_consumed, arena, arena_bytes_needed)) {
        PUBSUB_LOG_STR(get_logger(), pubsub_itc_fw::FwLogLevel::Error, "MatchingEngineThread: failed to decode LeaseGrant -- dropping");
        return;
    }
    if (fix_common::group_of(grant.pair_id) != pubsub_itc_fw_app::ComponentGroup::matching_engine || !lease_agent_.has_value()) {
        return;
    }
    act_on(lease_agent_->on_grant(grant.voter_instance_id, grant.epoch, grant.request_id, grant.echoed_statement_number, std::chrono::steady_clock::now()));
}

void MatchingEngineThread::handle_statement_held(const pubsub_itc_fw::EventMessage& message) {
    auto& arena_buffer = decode_arena_buffer();
    pubsub_itc_fw::BumpAllocator arena(arena_buffer.data(), arena_buffer.size());
    arena.reset();
    size_t arena_bytes_needed = 0;
    size_t bytes_consumed = 0;
    pubsub_itc_fw::StatementHeldView held{};
    if (!pubsub_itc_fw::decode(held, message.payload(), static_cast<size_t>(message.payload_size()), bytes_consumed, arena, arena_bytes_needed)) {
        PUBSUB_LOG_STR(get_logger(), pubsub_itc_fw::FwLogLevel::Error, "MatchingEngineThread: failed to decode StatementHeld -- dropping");
        return;
    }
    if (fix_common::group_of(held.pair_id) != pubsub_itc_fw_app::ComponentGroup::matching_engine || !lease_agent_.has_value()) {
        return;
    }
    // Only the instance and epoch identify the statement; whether it lets the peer lead is the leader's own record of it.
    const pubsub_itc_fw::LeaderStatement statement{held.statement_leader_id, held.statement_epoch, held.statement_number, false};
    lease_agent_->on_statement_held(held.arbiter_instance_id, statement, held.alone);
}

void MatchingEngineThread::handle_lease_refusal(const pubsub_itc_fw::EventMessage& message) {
    auto& arena_buffer = decode_arena_buffer();
    pubsub_itc_fw::BumpAllocator arena(arena_buffer.data(), arena_buffer.size());
    arena.reset();
    size_t arena_bytes_needed = 0;
    size_t bytes_consumed = 0;
    pubsub_itc_fw::LeaseRefusalView refusal{};
    if (!pubsub_itc_fw::decode(refusal, message.payload(), static_cast<size_t>(message.payload_size()), bytes_consumed, arena, arena_bytes_needed)) {
        PUBSUB_LOG_STR(get_logger(), pubsub_itc_fw::FwLogLevel::Error, "MatchingEngineThread: failed to decode LeaseRefusal -- dropping");
        return;
    }
    if (fix_common::group_of(refusal.pair_id) != pubsub_itc_fw_app::ComponentGroup::matching_engine || !lease_agent_.has_value()) {
        return;
    }
    act_on(lease_agent_->on_refusal(refusal.voter_instance_id, refusal.highest_epoch, refusal.request_id, refusal.reason, std::chrono::steady_clock::now()));
}

void MatchingEngineThread::enter_follower_state() {
    const MeRole previous = role_.role();
    role_.became_follower();
    keep_looking_for_work_while_leading();
    // Logged here rather than at each caller, so no path into this state is silent. Support
    // reading a log after an incident wants every role CHANGE in it -- but a secondary that
    // starts as a follower and is then confirmed as one has not changed anything, and
    // "role now FOLLOWER (was FOLLOWER)" is noise dressed as an event.
    if (previous != MeRole::Follower) {
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info, "MatchingEngineThread: role now FOLLOWER (was {}, epoch={}) -- passive, not accepting orders",
                   me_role_name(previous), epoch_);
        report_role_change(previous, MeRole::Follower);
    }
    // Anything held back from a catch-up is not this instance's to send: it serves nobody, and
    // the leader answered those members from its own catch-up.
    report_sending_.discard("this instance is a follower and serves nobody");

    announce_role();

    // A follower follows the WAL: it applies every command and keeps the reports, so that it can take the lead promptly.
    // It follows only once it has asked to, in a catch-up request that asked to follow rather than to lead, so an
    // instance that becomes a follower without such a request asks now. There are three ways to arrive here like that:
    //
    // - it was leading, and was sent its commands by order routing;
    // - it was catching up in order to lead, and its lease ran out first, so its latest request asked to lead;
    // - it had only just started, and agreed that its peer leads before any sequencer had connected to it, so it had
    //   made no request at all. This is how an engine restarted beside a leading peer comes back.
    //
    // An instance whose latest request already asked to follow, such as one that caught up at start-up and is current,
    // follows the WAL already and asks for nothing. With no sequencer connected yet, the request is sent when the first
    // one connects.
    if (role_.follows_without_following_the_wal()) {
        const char* why = "it agreed that its peer leads before it had asked to follow the WAL";
        if (previous == MeRole::Leader) {
            why = "it stopped leading";
        } else if (previous == MeRole::Reconciling) {
            why = "its lease ran out while it was catching up in order to lead";
        }
        follow_the_wal_again(why);
    }
}

bool MatchingEngineThread::keeps_its_reports() const {
    return role_.keeps_its_reports();
}

void MatchingEngineThread::keep_report(const pubsub_itc_fw_app::ExecutionReport& report, int64_t produced_by, int64_t answers,
                                       const fix_common::SessionIdentity& session) {
    size_t bytes_written = 0;
    size_t bytes_needed = 0;
    static_cast<void>(pubsub_itc_fw_app::encode(report, nullptr, 0, bytes_written, bytes_needed));
    // Encoded straight into the store of kept reports, so that keeping it calls no allocator.
    report_comparison_.keep(produced_by, answers, session, bytes_needed, [this, &report](uint8_t* destination, size_t room) -> size_t {
        size_t written = 0;
        size_t needed = 0;
        if (!pubsub_itc_fw_app::encode(report, destination, room, written, needed)) {
            PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Error, "MatchingEngineThread: failed to encode a report to keep ({} bytes needed)", needed);
            return 0;
        }
        return written;
    });
}

void MatchingEngineThread::open_recent_reports(bool region_existed) {
    const std::string path = config_.order_book_region_path + ".reports";
    const auto capacity = static_cast<size_t>(config_.order_book_reports_kept_bytes);
    region_current_to_at_start_ = region_existed ? order_book_.published() : 0;
    // A ring is only of use beside the region it was written with. With a new region, every report the engine is to send
    // again comes from its catch-up, so the ring starts empty, holding every report from the first command.
    if (!region_existed) {
        static_cast<void>(std::remove(path.c_str()));
        static_cast<void>(recent_reports_.open(path, capacity, recent_report_record_format));
        recent_reports_.set_owner_value(recent_reports_trading_day_value, config_.trading_day);
        recent_reports_.set_owner_value(recent_reports_complete_from_value, 0);
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info, "MatchingEngineThread: recent reports are kept at {}, {} MB, new with the region", path,
                   capacity / pubsub_itc_fw::bytes_in_a_megabyte);
        return;
    }
    // The region was there, so the ring beside it holds the reports the process before this one sent. One that cannot be
    // used, or belongs to another day, is replaced by a new one, which holds no report of any command the region has
    // already applied: if one of those never reached the WAL, it cannot be sent again, and the catch-up says so.
    std::string replaced_because;
    try {
        if (!recent_reports_.open(path, capacity, recent_report_record_format)) {
            replaced_because = "there was none";
        } else if (recent_reports_.owner_value(recent_reports_trading_day_value) != config_.trading_day) {
            replaced_because = "it belongs to trading day " + std::to_string(recent_reports_.owner_value(recent_reports_trading_day_value));
        }
    } catch (const pubsub_itc_fw::FileInUseException&) {
        throw; // Another matching engine is using it, so it must not be replaced.
    } catch (const pubsub_itc_fw::PubSubItcException& error) {
        replaced_because = error.what();
    }
    if (replaced_because.empty()) {
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info, "MatchingEngineThread: recent reports are kept at {}, {} MB, as the process before left them",
                   path, capacity / pubsub_itc_fw::bytes_in_a_megabyte);
        return;
    }
    recent_reports_.close();
    static_cast<void>(std::remove(path.c_str()));
    static_cast<void>(recent_reports_.open(path, capacity, recent_report_record_format));
    recent_reports_.set_owner_value(recent_reports_trading_day_value, config_.trading_day);
    recent_reports_.set_owner_value(recent_reports_complete_from_value, region_current_to_at_start_ + 1);
    PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Warning,
               "MatchingEngineThread: the recent reports beside the region at {} could not be used ({}); a new ring is started, and a report of a command "
               "up to {} that the WAL lacks cannot be sent again",
               path, replaced_because, region_current_to_at_start_);
}

void MatchingEngineThread::keep_recent_report(const EngineReportSending::Report& report) {
    RecentReportHeader header{};
    header.answers = report.seq_no;
    header.session = *report.session;
    header.poss_resend = report.poss_resend;
    if (!recent_reports_.append(report.produced_by_seq_no, reinterpret_cast<const uint8_t*>(&header), sizeof(header), report.bytes, report.size)) {
        // Cannot happen with a ring of the size the configuration allows, a quarter of which holds the largest report.
        ++recent_reports_too_large_;
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Error,
                   "MatchingEngineThread: a report of command {}, {} bytes, is larger than a quarter of the recent reports kept, {} bytes, and is not kept "
                   "({} so far)",
                   report.produced_by_seq_no, report.size, recent_reports_.capacity_bytes(), recent_reports_too_large_);
    }
}

void MatchingEngineThread::send_recent_reports_the_wal_lacks(int64_t reports_in_wal_through) {
    recent_reports_sent_ = true;
    const std::vector<pubsub_itc_fw::MappedRecordRing::HeldRecord> held = recent_reports_.held_records();
    // The ring holds every report of the commands from complete_from on. Once it has written over a report, that is the
    // command after the oldest it still holds a report of, whose earlier reports may be among those written over.
    int64_t complete_from = recent_reports_.owner_value(recent_reports_complete_from_value);
    if (recent_reports_.has_written_over()) {
        complete_from = std::max(complete_from, held.empty() ? region_current_to_at_start_ + 1 : held.front().key + 1);
    }
    int64_t sent = 0;
    for (const pubsub_itc_fw::MappedRecordRing::HeldRecord& record : held) {
        if (record.key <= reports_in_wal_through || record.key > region_current_to_at_start_ || record.size < sizeof(RecentReportHeader)) {
            continue;
        }
        RecentReportHeader header{};
        std::memcpy(&header, record.bytes, sizeof(header));
        HeldEngineReport report;
        report.bytes = record.bytes + sizeof(header);
        report.size = record.size - sizeof(header);
        report.seq_no = header.answers;
        report.produced_by_seq_no = record.key;
        report.session = header.session;
        report.poss_resend = true;
        report_sending_.hold(report);
        ++sent;
    }
    if (!stopped_sending_reports_by_test_) {
        report_sending_.send_held(epoch_);
    }
    // A command after the last the WAL holds every report of, and before the first the ring holds whole, may have had a
    // report the WAL never received and that cannot be sent again.
    const bool some_may_be_lost = reports_in_wal_through < region_current_to_at_start_ && reports_in_wal_through + 1 < complete_from;
    if (some_may_be_lost) {
        // TEST CONTRACT -- the scenario of BUG-0378 reads the test event below, not this line.
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Critical,
                   "MatchingEngineThread: a report of a command from {} to {} may never reach its member: the WAL holds every report only up to command {}, "
                   "this engine had applied up to command {}, and the recent reports kept beside the region hold every report only from command {}. "
                   "Make [order_book] reports_kept_bytes larger",
                   reports_in_wal_through + 1, std::min(complete_from - 1, region_current_to_at_start_), reports_in_wal_through, region_current_to_at_start_,
                   complete_from);
    }
    PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info,
               "MatchingEngineThread: sent {} report(s) of the commands after {}, the last the WAL holds every report of, up to {}, from the recent reports "
               "kept beside the region",
               sent, reports_in_wal_through, region_current_to_at_start_);
    if (test_events_.has_value()) {
        test_events_->send_event(
            pubsub_itc_fw_app::RecentReportsSent::message_pdu_id,
            pubsub_itc_fw_app::RecentReportsSent{sent, reports_in_wal_through, region_current_to_at_start_, complete_from, some_may_be_lost});
    }
}

void MatchingEngineThread::send_kept_reports_after(int64_t reported_through) {
    static_cast<void>(report_comparison_.take_reports_after(reported_through, [this](const HeldEngineReport& kept) { report_sending_.hold(kept); }));
    if (!stopped_sending_reports_by_test_) {
        report_sending_.send_held(epoch_);
    }
}

void MatchingEngineThread::ReportComparisonLinks::stop_leading_for_good(int64_t command, pubsub_itc_fw_app::FollowerCannotLeadReason reason) {
    if (owner_.lease_agent_.has_value()) {
        owner_.lease_agent_->stop_asking_to_lead();
    }
    owner_.order_book_.mark_unusable();
    if (owner_.test_events_.has_value()) {
        owner_.test_events_->send_event(pubsub_itc_fw_app::FollowerCannotLead::message_pdu_id, pubsub_itc_fw_app::FollowerCannotLead{command, reason});
    }
}

void MatchingEngineThread::ReportComparisonLinks::difference_found() {
    owner_.follower_report_differences_counter_.increment();
}

void MatchingEngineThread::ReportComparisonLinks::kept_reports_sent(int64_t sent, int64_t reported_through) {
    if (owner_.test_events_.has_value()) {
        owner_.test_events_->send_event(pubsub_itc_fw_app::KeptReportsSent::message_pdu_id, pubsub_itc_fw_app::KeptReportsSent{sent, reported_through});
    }
}

bool MatchingEngineThread::following_the_wal() const {
    return role_.following_the_wal();
}

bool MatchingEngineThread::next_followed_record(int64_t seq_no) {
    if (catch_up_.next_followed_record(seq_no)) {
        return true;
    }
    PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Error,
               "MatchingEngineThread: following the WAL, record {} arrived where record {} was due -- a record was missed or sent again. Applying "
               "nothing more from this answer, and asking to be caught up again from the last command applied, {}",
               seq_no, catch_up_.next_followed(), state_machine_.highest_applied());
    follow_the_wal_again("a record arrived out of turn");
    return false;
}

void MatchingEngineThread::follow_the_wal_again(const char* why) {
    PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info,
               "MatchingEngineThread: following the WAL -- {}, so asking to be caught up again from the last command applied, {}, and to go on following", why,
               state_machine_.highest_applied());
    role_.start_catching_up_to_follow_again();
    keep_looking_for_work_while_leading();
    catch_up_.stop_following();
    begin_reconciliation();
}

bool MatchingEngineThread::follow_peer_claiming_leadership(int64_t instance_id, int32_t announced_epoch) {
    if (announced_epoch < epoch_) {
        // A leader from a generation older than one this node has already seen. It
        // led once and has not learned that it stopped. Following it would put the
        // venue back into a generation it has left, so wait for the arbiter.
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Warning,
                   "MatchingEngineThread: peer (instance_id={}) claims leader at epoch {} but this node has seen epoch {} -- not following a stale leader",
                   instance_id, announced_epoch, epoch_);
        return false;
    }

    PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info,
               "MatchingEngineThread: peer (instance_id={}) leads at epoch {} -- this instance granted it a lease, and follows it", instance_id,
               announced_epoch);

    // Take the peer's generation rather than inventing one: this is deference, and
    // the generation being deferred to is the peer's.
    set_epoch(announced_epoch);
    enter_follower_state();
    return true;
}

void MatchingEngineThread::act_on_peer_leader_heard_while_reconciling() {
    // Consumed whether or not it is followed, so a claim heard once cannot be applied twice and cannot outlive the
    // catch-up it arrived during.
    const std::optional<EngineRole::PeerLeader> noted = role_.take_peer_leader_note();
    if (!noted.has_value()) {
        return;
    }
    // Checked against the epoch as it stands now, not as it stood when the announcement arrived: reconciliation can have
    // advanced this instance's own generation in between.
    static_cast<void>(follow_peer_claiming_leadership(noted->instance_id, noted->epoch));
}

void MatchingEngineThread::announce_role() {
    // Reconciling counts as follower to the outside world: this instance has been told it
    // will lead but cannot serve until its book is caught up, and orders sent meanwhile
    // would be dropped. It announces LEADER from adopt_leader_role, once it can.
    if (role_.role() != MeRole::Leader && role_.role() != MeRole::Follower) {
        return;
    }
    pubsub_itc_fw_app::RoleAnnouncement announcement{};
    announcement.instance_id = static_cast<int64_t>(config_.instance_id);
    announcement.group = pubsub_itc_fw_app::ComponentGroup::matching_engine;
    announcement.current_role = role_.role() == MeRole::Leader ? pubsub_itc_fw_app::Role::leader : pubsub_itc_fw_app::Role::follower;
    announcement.epoch = epoch_;

    // For the sequencers, which route orders by it. The peer is not sent it: which instance leads is decided by leases.
    for (const pubsub_itc_fw::ConnectionID& connection_id :
         {report_sending_.connection(EngineReportSending::Sequencer::primary), report_sending_.connection(EngineReportSending::Sequencer::secondary)}) {
        if (connection_id.is_valid()) {
            send_pdu(connection_id, pubsub_itc_fw_app::RoleAnnouncement::message_pdu_id, 0, announcement);
        }
    }
    PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info, "MatchingEngineThread: announced role {} at epoch {} to the sequencers",
               pubsub_itc_fw_app::to_string(announcement.current_role), epoch_);
}

void MatchingEngineThread::hold_memory_from_the_start() {
    const size_t map_bytes = order_book_.map_bytes_to_hold();
    const size_t region_bytes = order_book_.region_bytes_to_hold();
    const size_t kept_report_bytes = report_comparison_.bytes_to_hold_in_memory() + recent_reports_.mapped_bytes();
    const size_t wanted = map_bytes + region_bytes + kept_report_bytes;
    using pubsub_itc_fw::bytes_in_a_megabyte;
    const pubsub_itc_fw::LockedMemoryLimit limit = pubsub_itc_fw::LockedMemoryLimit::current();
    const std::string limit_text = limit.text();
    PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info,
               "MatchingEngineThread: locking its memory -- {} MB for the order book's map, {} MB for its region and {} MB for the reports kept while "
               "following and the recent reports kept beside the region, {} MB in all, against a limit on locked memory of {}",
               map_bytes / bytes_in_a_megabyte, region_bytes / bytes_in_a_megabyte, kept_report_bytes / bytes_in_a_megabyte, wanted / bytes_in_a_megabyte,
               limit_text);

    // The remedy, in every refusal below.
    const std::string remedy = pubsub_itc_fw::locked_memory_remedy;
    if (!limit.allows(wanted)) {
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Critical,
                   "MatchingEngineThread: refusing to start -- it needs {} MB of locked memory, and this process's limit on locked memory "
                   "(RLIMIT_MEMLOCK) is {}. {}",
                   wanted / bytes_in_a_megabyte, limit_text, remedy);
        throw pubsub_itc_fw::PubSubItcException("the matching engine needs " + std::to_string(wanted / bytes_in_a_megabyte) +
                                                " MB of locked memory, and the limit on locked memory is " + limit_text);
    }

    const auto start = std::chrono::steady_clock::now();
    const auto refuse = [&](const char* part, int error) {
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Critical,
                   "MatchingEngineThread: refusing to start -- {} could not be locked into memory: {}. It needs {} MB of locked memory in all, against a "
                   "limit of {}. {}",
                   part, pubsub_itc_fw::why_locking_failed(error), wanted / bytes_in_a_megabyte, limit_text, remedy);
        throw pubsub_itc_fw::PubSubItcException(std::string(part) + " could not be locked into memory: " + pubsub_itc_fw::why_locking_failed(error));
    };
    const int map_error = order_book_.hold_map_in_memory();
    if (map_error != 0) {
        refuse("the order book's map", map_error);
    }
    const int region_error = order_book_.hold_region_in_memory();
    if (region_error != 0) {
        refuse("the order book's region", region_error);
    }
    const int kept_reports_error = report_comparison_.hold_in_memory();
    if (kept_reports_error != 0) {
        refuse("the store of reports kept while following", kept_reports_error);
    }
    const int recent_reports_error = recent_reports_.lock_in_memory();
    if (recent_reports_error != 0) {
        refuse("the recent reports kept beside the region", recent_reports_error);
    }
    recent_reports_.warm();
    const int64_t elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start).count();
    PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info, "MatchingEngineThread: its memory is locked, {} MB, in {} ms", wanted / bytes_in_a_megabyte,
               elapsed_ms);
}

// WAL reconciliation (Slice D)

void MatchingEngineThread::recover_open_orders(bool region_existed) {
    if (catch_up_.region_was_unusable()) {
        // The region this process inherited could not be used, so this one is new, but the engine is not: it held orders,
        // and the venue must say what became of them. It asks for every record from the first, so that the catch-up
        // rebuilds the book from the WAL (R-0123); account_for_unusable_region decides what follows.
        order_book_.warm();
        PUBSUB_LOG_STR(get_logger(), pubsub_itc_fw::FwLogLevel::Error,
                       "MatchingEngineThread: the region it inherited could not be used -- asking for every record of the WAL from the first, to rebuild the "
                       "book from it (R-0123)");
        return;
    }
    if (!region_existed) {
        // Nothing was left behind, so there is nothing to read and every page of the region is
        // a hole. Touching them now costs about half a millisecond and means no order pays a
        // fault later, which is R-0121.
        order_book_.warm();
        // And no position either, which is a different thing from a position of zero. Zero
        // would mean "I have applied nothing of a log I am part of", and the venue would send
        // this instance the whole of its retained record -- every order of the day rather than
        // the few taken while nothing was running. This instance is not behind; it is new, and
        // it says so and is placed at the venue's current position instead.
        catch_up_.no_region_found();
        PUBSUB_LOG_STR(get_logger(), pubsub_itc_fw::FwLogLevel::Info,
                       "MatchingEngineThread: no order book region was left behind -- starting with an empty book and no position of its own");
        return;
    }
    const auto start = std::chrono::steady_clock::now();
    const OrderBook::Recovery found = order_book_.recover();
    const int64_t elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start).count();

    // The scan above read every page, so there is nothing left for warm() to do.

    // Where the tail starts. The region is current to what it published and no further, so
    // everything the sequencer holds after that has still to be applied -- which is the
    // existing reconciliation path, asked to start here instead of at zero.
    catch_up_.region_found_current_to(found.published);
    // Everything at or below it has been applied, so that a void this engine is told of before its catch-up is judged
    // against the commands it applied before it stopped (MatchingEngineStateMachine::learn_void).
    state_machine_.note_caught_up_to(found.published);

    PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info,
               "MatchingEngineThread: recovered {} open order(s) from the region at seq_no={} in {} ms ({} unfinished record(s) discarded)", found.orders,
               found.published, elapsed_ms, found.discarded);

    // A command recorded as being applied, above the published position, is one the process before this one died
    // applying. One at or below it was applied and published, and the process died before recording that it had finished:
    // it is not applied again, so there is nothing to ask.
    const int64_t applying = order_book_.applying_when_opened();
    if (applying > found.published) {
        died_applying_check_.died_applying(applying);
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Error,
                   "MatchingEngineThread: the process before this one died applying command seq={} -- asking whether the peer engine applied it, and if "
                   "not, for it to be voided, before catching up (docs/availability/voided_commands.md, section 4)",
                   applying);
    } else if (applying != 0) {
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Warning,
                   "MatchingEngineThread: the process before this one died after applying command seq={} and publishing it, before recording that it had "
                   "finished -- the command is not applied again, so nothing is asked",
                   applying);
    }

    if (order_book_.halted()) {
        // Set by a command the engine applied before it stopped, and kept in the region with the orders.
        PUBSUB_LOG_STR(get_logger(), pubsub_itc_fw::FwLogLevel::Error,
                       "MatchingEngineThread: the region records that trading is halted -- the venue refuses every new order until a person lifts the halt "
                       "(R-0023)");
    }
}

void MatchingEngineThread::become_leader_when_current() {
    if (role_.role() == MeRole::Leader) {
        // Already serving: it has applied every order as it arrived, and catching up now would
        // make the live orders arriving meanwhile read as replay.
        return;
    }
    // Every other instance catches up first, whatever it has done before. One that caught up when
    // the first sequencer connected, and has waited since to learn its role, was current only at
    // that moment: a sequencer sends orders only to the engine that leads, so every order accepted
    // while it waited reached it only through the WAL. Leading without catching up would lose
    // each of them, and tell no member (BUG-0198). A catch-up to follow again that is under way is replaced: its answer is
    // not waited for (BUG-0218).
    role_.start_catching_up_to_lead();
    begin_reconciliation();
}

void MatchingEngineThread::begin_reconciliation() {
    PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info, "MatchingEngineThread: entering RECONCILING (last_replicated_seq_no={}, book_size={})",
               catch_up_.position(), order_book_.size());
    report_catch_up(pubsub_itc_fw_app::CatchUpStage::Started, catch_up_.position(), 0);
    if (catch_up_.begin(catch_up_context())) {
        role_.request_sent(role_.catching_up_to_lead() || !ha_enabled_);
    }
}

EngineCatchUp::RequestContext MatchingEngineThread::catch_up_context() const {
    EngineCatchUp::RequestContext context{};
    context.may_ask = !died_applying_check_.open();
    context.died_applying = died_applying_check_.command();
    context.to_lead = role_.catching_up_to_lead();
    context.highest_applied = state_machine_.highest_applied();
    return context;
}

void MatchingEngineThread::send_follow_request() {
    if (catch_up_.send_request(catch_up_context())) {
        // Whether the latest request asked to follow: with high availability on, every request not to lead does.
        role_.request_sent(role_.catching_up_to_lead() || !ha_enabled_);
    }
}

void MatchingEngineThread::ask_on_new_sequencer_connection(const pubsub_itc_fw::ConnectionID& id) {
    if (!catch_up_.request_sent()) {
        begin_reconciliation();
        return;
    }
    if (following_the_wal()) {
        // A new connection to a sequencer while following: if it is the leading sequencer's, the connection that carried
        // the records is gone, and what it was sending with it.
        follow_the_wal_again("a sequencer connected");
        return;
    }
    catch_up_.send_request_on(id, catch_up_context());
}

void MatchingEngineThread::handle_follow_declined(const pubsub_itc_fw::EventMessage& message) {
    PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info,
               "MatchingEngineThread: the sequencer on connection {} does not lead and declined to catch this instance up -- it says when it leads",
               message.connection_id().get_value());
}

void MatchingEngineThread::handle_leader_changed(const pubsub_itc_fw::EventMessage& message) {
    if (following_the_wal()) {
        follow_the_wal_again("another sequencer leads");
        return;
    }
    if (role_.role() != MeRole::Reconciling) {
        return; // caught up already: nothing to ask for
    }
    PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info, "MatchingEngineThread: the sequencer on connection {} now leads -- asking again to be caught up",
               message.connection_id().get_value());
    send_follow_request();
}

void MatchingEngineThread::send_engine_settings(const pubsub_itc_fw::ConnectionID& to_peer) {
    pubsub_itc_fw_app::EngineSettings settings{};
    settings.instance_id = static_cast<int64_t>(config_.instance_id);
    settings.order_book_region_capacity = static_cast<int64_t>(order_book_.region_capacity());
    settings.identifier_secret_fingerprint = report_identifiers_.secret_fingerprint();
    send_pdu(to_peer, pubsub_itc_fw_app::EngineSettings::message_pdu_id, 0, settings);
}

void MatchingEngineThread::handle_engine_settings(const pubsub_itc_fw::EventMessage& message) {
    auto& arena_buffer = decode_arena_buffer();
    pubsub_itc_fw::BumpAllocator arena(arena_buffer.data(), arena_buffer.size());
    arena.reset();
    size_t arena_bytes_needed = 0;
    size_t bytes_consumed = 0;
    pubsub_itc_fw_app::EngineSettingsView settings{};
    if (!pubsub_itc_fw_app::decode(settings, message.payload(), static_cast<size_t>(message.payload_size()), bytes_consumed, arena, arena_bytes_needed)) {
        PUBSUB_LOG_STR(get_logger(), pubsub_itc_fw::FwLogLevel::Error, "MatchingEngineThread: failed to decode EngineSettings -- dropping");
        return;
    }
    if (peer_settings_check_.has_value()) {
        peer_settings_check_->peer_settings_arrived(settings.instance_id, settings.order_book_region_capacity, settings.identifier_secret_fingerprint);
    }
}

void MatchingEngineThread::handle_engine_position_query(const pubsub_itc_fw::EventMessage& message) {
    auto& arena_buffer = decode_arena_buffer();
    pubsub_itc_fw::BumpAllocator arena(arena_buffer.data(), arena_buffer.size());
    arena.reset();
    size_t arena_bytes_needed = 0;
    size_t bytes_consumed = 0;
    pubsub_itc_fw_app::EnginePositionQueryView query{};
    if (!pubsub_itc_fw_app::decode(query, message.payload(), static_cast<size_t>(message.payload_size()), bytes_consumed, arena, arena_bytes_needed)) {
        PUBSUB_LOG_STR(get_logger(), pubsub_itc_fw::FwLogLevel::Error, "MatchingEngineThread: failed to decode EnginePositionQuery -- dropping");
        return;
    }

    // Answered only by an engine that acts on the orders it is sent, the same test the order path
    // applies. An engine that is still catching up as part of a promotion catches up from the
    // sequencer that asks, so its answer would be out of date by the time it finished; the
    // sequencer asks again until it gets one.
    const bool acting_on_orders = !ha_enabled_ || role_.role() == MeRole::Leader;
    // A query that asks for it is answered while following too: the leading sequencer asks an engine it has barred from
    // leading whether it applies commands again (docs/availability/a_matching_engine_that_stops_working.md, section 5).
    if (!acting_on_orders && !query.answer_while_following) {
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info,
                   "MatchingEngineThread: EnginePositionQuery {} on connection {} -- not acting on orders (state={}), not answering", query.request_id,
                   message.connection_id().get_value(), static_cast<int>(role_.role()));
        return;
    }

    pubsub_itc_fw_app::EnginePosition answer{};
    answer.request_id = query.request_id;
    answer.highest_applied = state_machine_.highest_applied();
    // Every report of the commands acted on has been sent by now, or is held: the reports of a command are handed to the
    // sender as the command is applied. They go on the connections for reports, not this one, so the answer says how far
    // they have been sent and how many are held, for the sequencer to tell whether its WAL holds them all.
    answer.reports_sent_epoch = report_sending_.last_numbered_epoch();
    answer.reports_sent_through = report_sending_.last_numbered();
    answer.reports_held = static_cast<int64_t>(report_sending_.held());
    answer.leads = acting_on_orders;
    answer.engine_epoch = epoch_;
    answer.reports_held_for_leading_sequencer = reports_held_for_leading_sequencer();
    answer.process_started_ns = process_started_ns_;
    send_pdu(message.connection_id(), pubsub_itc_fw_app::EnginePosition::message_pdu_id, 0, answer);
    // Debug: the leading sequencer asks once a second, to judge whether this engine works
    // (docs/availability/a_matching_engine_that_stops_working.md).
    PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Debug,
               "MatchingEngineThread: EnginePositionQuery {} on connection {} -- the highest command acted on is seq_no={}; reports sent through number {} "
               "under epoch {}, {} held",
               query.request_id, message.connection_id().get_value(), state_machine_.highest_applied(), answer.reports_sent_through, answer.reports_sent_epoch,
               answer.reports_held);
}

bool MatchingEngineThread::from_an_earlier_answer(const pubsub_itc_fw::ConnectionID& connection) const {
    // While catching up, only the answer to the latest request is applied. A record that arrives on another connection,
    // or before that answer has started, answers an earlier request: the leading sequencer stops answering an earlier
    // request on a connection before it answers a later one, but what it had already sent still arrives. Every record
    // it holds is in the latest answer, which starts from the last command this instance applied (BUG-0212).
    return role_.role() == MeRole::Reconciling && catch_up_.from_an_earlier_answer(connection);
}

void MatchingEngineThread::handle_follow_started(const pubsub_itc_fw::EventMessage& message) {
    auto& arena_buffer = decode_arena_buffer();
    pubsub_itc_fw::BumpAllocator arena(arena_buffer.data(), arena_buffer.size());
    arena.reset();
    size_t arena_bytes_needed = 0;
    size_t bytes_consumed = 0;
    pubsub_itc_fw::WalFollowStartedView started{};
    if (!pubsub_itc_fw::decode(started, message.payload(), static_cast<size_t>(message.payload_size()), bytes_consumed, arena, arena_bytes_needed)) {
        PUBSUB_LOG_STR(get_logger(), pubsub_itc_fw::FwLogLevel::Error, "MatchingEngineThread: failed to decode WalFollowStarted -- dropping");
        return;
    }
    if (!catch_up_.started(message.connection_id(), started, role_.role() == MeRole::Reconciling)) {
        return;
    }
    if (role_.latest_request_asked_to_follow()) {
        report_comparison_.start_keeping_after(started.after_seq_no);
    }
    // The reports on their way to the WAL when the process before this one died are sent by the engine that is to send
    // reports: one catching up to lead, or, with high availability off, the one instance. They come before the reports
    // kept while following, which are of later commands.
    if (!recent_reports_sent_ && (role_.catching_up_to_lead() || !ha_enabled_)) {
        send_recent_reports_the_wal_lacks(catch_up_.reports_in_wal_through());
    }
    if (role_.catching_up_to_lead()) {
        send_kept_reports_after(catch_up_.reports_in_wal_through());
    }
}

void MatchingEngineThread::handle_caught_up(const pubsub_itc_fw::EventMessage& message) {
    auto& arena_buffer = decode_arena_buffer();
    pubsub_itc_fw::BumpAllocator arena(arena_buffer.data(), arena_buffer.size());
    arena.reset();
    size_t arena_bytes_needed = 0;
    size_t bytes_consumed = 0;
    pubsub_itc_fw::WalFollowCaughtUpView ack{};

    if (!pubsub_itc_fw::decode(ack, message.payload(), static_cast<size_t>(message.payload_size()), bytes_consumed, arena, arena_bytes_needed)) {
        PUBSUB_LOG_STR(get_logger(), pubsub_itc_fw::FwLogLevel::Error, "MatchingEngineThread: failed to decode WalFollowCaughtUp -- dropping");
        return;
    }

    // Reconcile on the first ack only. We fan the request out to every
    // sequencer order connection, so a straggler ack (e.g. from a sequencer that
    // just won an election) can still arrive after we have promoted; ignore it
    // rather than re-running cancel-on-failover.
    if (role_.role() != MeRole::Reconciling) {
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info, "MatchingEngineThread: already promoted (state={}) -- ignoring a duplicate caught-up message",
                   static_cast<int>(role_.role()));
        return;
    }
    switch (catch_up_.caught_up(message.connection_id(), ack, order_book_.size())) {
        case EngineCatchUp::Answer::other_request:
            return;
        case EngineCatchUp::Answer::incomplete:
            report_catch_up(pubsub_itc_fw_app::CatchUpStage::Incomplete, ack.last_seq_no, ack.records_sent);
            return;
        case EngineCatchUp::Answer::records_missing:
            order_book_.mark_unusable();
            report_catch_up(pubsub_itc_fw_app::CatchUpStage::RecordMissing, ack.last_seq_no, ack.records_sent);
            get_reactor().shutdown_for_a_failure("a record the sequencer sent this matching engine never arrived, so its book lacks a command");
            return;
        case EngineCatchUp::Answer::complete:
            break;
    }
    state_machine_.note_caught_up_to(ack.last_seq_no);
    report_catch_up(pubsub_itc_fw_app::CatchUpStage::Completed, ack.last_seq_no, ack.records_sent);
    const EngineReportPacing::Summary pacing = report_pacing_.take_summary();
    PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info,
               "MatchingEngineThread: during the catch-up at most {} report(s) waited on one connection for reports, against the {} that pause the commands, "
               "which were paused {} time(s){}",
               pacing.most_not_known_written, EngineReportPacing::pause_at_reports, pacing.pauses,
               config_.test_events.pace_reports ? "" : " -- pacing is turned off by a test setting");

    if (role_.situation() == EngineRole::Situation::catching_up_to_follow_again) {
        static_cast<void>(role_.catch_up_completed_now());
        catch_up_.follow_from(ack.last_seq_no + 1);
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info,
                   "MatchingEngineThread: caught up again at seq_no={} with {} order(s) on the book -- following the WAL from record {}, as {}",
                   ack.last_seq_no, order_book_.size(), catch_up_.next_followed(), me_role_name(role_.role()));
        if (end_of_day_met_while_catching_up_) {
            stop_for_end_of_day_at(ack.last_seq_no);
        }
        return;
    }

    // The book is now assembled: what the region vouched for, plus every record the sequencer held after it. Every order
    // on it is kept, whether this instance is starting or taking the lead: an engine that followed the WAL applied every
    // command the leader applied, so its book is the one the members were told of (R-0018, R-0073;
    // docs/availability/both_engines_apply_the_wal.md, section 5).
    //
    // Where the region could not be used, R-0123 decides first: the book the catch-up rebuilt is kept, because the WAL
    // reaches the first command of the day. A WAL that does not means the sequencer lost records of the day, and this
    // instance stops with a failure status rather than trade on, or lead with, a book that is not the venue's.
    if (!book_can_be_vouched_for() && catch_up_.account_for_unusable_region(ack, order_book_.size()) == EngineCatchUp::RebuiltBook::start_of_the_day_missing) {
        get_reactor().shutdown_for_a_failure("the order book region could not be used, and the WAL does not reach the first command of the trading day");
        return;
    }
    PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info, "MatchingEngineThread: caught up -- keeping the {} open order(s) on the book (R-0018)",
               order_book_.size());
    // The end of the day was among the records caught up on: the book is accounted for, so the instance stops for the end
    // of day now, once caught up, and not part of the way through (docs/venue/start_and_end_of_day.md, section 4.2,
    // decision 8).
    if (end_of_day_met_while_catching_up_) {
        stop_for_end_of_day_at(ack.last_seq_no);
        return;
    }

    // Current, as the role reports it, until a catch-up to lead adopts the leader role below.
    const EngineRole::Completed completed = role_.catch_up_completed_now();

    if (completed != EngineRole::Completed::to_lead) {
        if (role_.latest_request_asked_to_follow()) {
            catch_up_.follow_from(ack.last_seq_no + 1);
        }
        // Current, and that is all. This catch-up was done at startup so that nothing is
        // served on a stale book; whether this instance may act is a separate question, and is
        // answered by whether a majority grants it a lease. Leading here would have every
        // instance that manages to catch up decide for itself that it leads, which is the two
        // leaders the lease rules exist to prevent.
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info,
                   "MatchingEngineThread: caught up at seq_no={} with {} order(s) on the book -- current, and waiting to be told what it may do",
                   ack.last_seq_no, order_book_.size());
        report_catch_up(pubsub_itc_fw_app::CatchUpStage::CurrentAndWaiting, ack.last_seq_no, ack.records_sent);
        // A leader that announced itself while this catch-up was running said so on the only
        // occasion it had. Acting on it here is what keeps the startup arbitration deadline from
        // degrading this instance into a second leader while the first is alive and well.
        // Skipped where trading is halted: that decision is not this announcement's to reopen.
        if (!state_machine_.halted()) {
            act_on_peer_leader_heard_while_reconciling();
        }
        return;
    }

    // Transition to LEADER -- normal processing begins.
    PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info,
               "MatchingEngineThread: reconciliation complete at seq_no={} with {} order(s) on the book -- resuming as leader", ack.last_seq_no,
               order_book_.size());
    resumed_through_ = ack.last_seq_no;
    report_resumed_as_leader();
    adopt_leader_role();
}

bool MatchingEngineThread::book_can_be_vouched_for() const {
    // The region is what vouches for the book: it holds the orders themselves, and what it
    // published says how far they can be trusted. Where the one this process inherited could
    // not be read, the engine holds only what the sequencer's record supplied, which is a
    // different thing and must not be traded on as though it were the same.
    return order_book_.is_open() && !catch_up_.region_was_unusable();
}

void MatchingEngineThread::CatchUpLinks::send_follow_request(const pubsub_itc_fw::ConnectionID& connection, const pubsub_itc_fw::WalFollowRequest& request) {
    owner_.send_pdu(connection, pubsub_itc_fw::WalFollowRequest::message_pdu_id, 0, request);
}

void MatchingEngineThread::CatchUpLinks::start_retry_timer() {
    owner_.start_timer(owner_.reconciliation_timer_id_, std::chrono::seconds(owner_.config_.catch_up_retry_seconds));
}

void MatchingEngineThread::CatchUpLinks::stop_retry_timer() {
    owner_.stop_timer(owner_.reconciliation_timer_id_);
}

void MatchingEngineThread::CatchUpLinks::region_rebuilt(int64_t through) {
    if (owner_.test_events_.has_value()) {
        owner_.test_events_->send_event(pubsub_itc_fw_app::RegionRebuilt::message_pdu_id,
                                        pubsub_itc_fw_app::RegionRebuilt{through, static_cast<int64_t>(owner_.order_book_.size())});
    }
}

void MatchingEngineThread::apply_cancel_book_command(const pubsub_itc_fw_app::CancelBookView& command, int64_t sequence_number, int64_t transact_time,
                                                     int32_t trading_date, CommandSource source) {
    const int64_t orders_placed_through = command.orders_placed_through;
    const MatchingEngineStateMachine::BookCancelledByCommand result =
        state_machine_.apply_cancel_book(orders_placed_through, sequence_number, transact_time, trading_date, source);
    if (!result.applied) {
        return;
    }
    if (!result.finished) {
        cancel_book_under_way_ = sequence_number; // said once its last piece is done
        return;
    }
    report_cancel_book(sequence_number, result);
}

void MatchingEngineThread::report_session_orders_cancelled(const fix_common::SessionIdentity& session, int64_t sequence_number,
                                                           const MatchingEngineStateMachine::SessionOrdersCancelled& result) {
    // Said once for the session, by the command that found no more orders to cancel.
    if (result.none_left && test_events_.has_value()) {
        test_events_->send_event(pubsub_itc_fw_app::SessionOrdersCancelled::message_pdu_id,
                                 pubsub_itc_fw_app::SessionOrdersCancelled{session.comp_id_view(), session.protocol, sequence_number, result.cancelled_in_all});
    }
}

void MatchingEngineThread::report_cancel_book(int64_t sequence_number, const MatchingEngineStateMachine::BookCancelledByCommand& result) {
    if (test_events_.has_value()) {
        test_events_->send_event(pubsub_itc_fw_app::BookCancelled::message_pdu_id,
                                 pubsub_itc_fw_app::BookCancelled{result.open_orders, result.reports_sent, true, result.orders_kept});
    }
    // The orders are not stale because they are old. They are stale because the members that placed them were locked out
    // of them while the market moved: no engine could trade, so they could not cancel.
    PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Error,
               "MatchingEngineThread: the leading sequencer wrote at seq={} that no matching engine could be trading within the longest recovery the "
               "venue does by itself -- {} order(s) cancelled and their members told (R-0117)",
               sequence_number, result.reports_sent);
}

void MatchingEngineThread::apply_technical_event_command(const pubsub_itc_fw_app::TechnicalEventView& event, int64_t sequence_number, int64_t transact_time,
                                                         int32_t trading_date, CommandSource source) {
    const MatchingEngineStateMachine::TechnicalEventApplied result =
        state_machine_.apply_technical_event(event, sequence_number, transact_time, trading_date, source);
    if (result.applied) {
        if (event.phase == pubsub_itc_fw_app::TradingPhase::EndOfDayEnd) {
            // The other components stop from now on; their leaving is expected (docs/venue/start_and_end_of_day.md,
            // section 4.4, item 5).
            note_the_day_has_ended();
        }
        last_state_.record(event.phase);
        if (event.phase == pubsub_itc_fw_app::TradingPhase::EndOfDayEnd) {
            if (role_.catching_up()) {
                end_of_day_met_while_catching_up_ = true;
                PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info,
                           "MatchingEngineThread: the end-of-day end applied at seq={} while catching up -- stopping for the end of day once caught up",
                           sequence_number);
            } else {
                stop_for_end_of_day_at(sequence_number);
            }
        }
    }
    if (!result.applied || !result.halt_changed) {
        return;
    }
    if (event.halted) {
        std::optional<pubsub_itc_fw_app::HaltReason> reason;
        switch (event.reason) {
            case pubsub_itc_fw_app::TechnicalEventReason::RecoveryTooLong:
                reason = pubsub_itc_fw_app::HaltReason::RecoveryTooLong;
                break;
            case pubsub_itc_fw_app::TechnicalEventReason::DeclaredByOperator:
                reason = pubsub_itc_fw_app::HaltReason::DeclaredByOperator;
                break;
            case pubsub_itc_fw_app::TechnicalEventReason::CommandRecordNearlyFull:
                reason = pubsub_itc_fw_app::HaltReason::CommandRecordNearlyFull;
                break;
            default:
                break;
        }
        if (reason.has_value()) {
            halt_reason_ = reason;
            if (test_events_.has_value()) {
                test_events_->send_event(pubsub_itc_fw_app::Halted::message_pdu_id, pubsub_itc_fw_app::Halted{*halt_reason_});
            }
        }
        PUBSUB_LOG_STR(get_logger(), pubsub_itc_fw::FwLogLevel::Error,
                       "MatchingEngineThread: trading is halted -- the venue is not accepting orders and a person must lift this (R-0023)");
    } else {
        halt_reason_.reset();
        if (test_events_.has_value()) {
            test_events_->send_event(pubsub_itc_fw_app::HaltLifted::message_pdu_id, pubsub_itc_fw_app::HaltLifted{sequence_number});
        }
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Warning, "MatchingEngineThread: the halt is lifted at seq={} ({}) -- new orders are acted on again",
                   sequence_number, pubsub_itc_fw_app::to_string(event.reason));
    }
}

void MatchingEngineThread::stop_for_end_of_day_at(int64_t sequence_number) {
    // Every copy of the WAL is complete and trading is over, so nothing more is needed from this instance: it stops in an
    // orderly way, closing its region and its files, and its launcher archives them (docs/venue/start_and_end_of_day.md,
    // section 4.1).
    PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info,
               "MatchingEngineThread: the end-of-day end of trading day {} at seq={} -- stopping for the end of day", config_.trading_day, sequence_number);
    // The next start must find the end on the disk, or the component would take itself to have the day still to do.
    last_state_.wait_until_written();
    ApplicationThread::stop_for_end_of_day(fmt::format("the end-of-day end of trading day {}, at seq={}", config_.trading_day, sequence_number));
}

void MatchingEngineThread::handle_voided_commands(const pubsub_itc_fw::EventMessage& message) {
    auto& arena_buffer = decode_arena_buffer();
    pubsub_itc_fw::BumpAllocator arena(arena_buffer.data(), arena_buffer.size());
    size_t arena_bytes_needed = 0;
    size_t bytes_consumed = 0;
    pubsub_itc_fw_app::VoidedCommandsView view{};
    if (!pubsub_itc_fw_app::decode(view, message.payload(), static_cast<size_t>(message.payload_size()), bytes_consumed, arena, arena_bytes_needed)) {
        PUBSUB_LOG_STR(get_logger(), pubsub_itc_fw::FwLogLevel::Error, "MatchingEngineThread: failed to decode VoidedCommands -- dropping");
        return;
    }
    for (const pubsub_itc_fw_app::VoidedCommandView& voided : view.voids) {
        const MatchingEngineStateMachine::VoidLearned learned = state_machine_.learn_void(
            fix_common::VoidedRange{voided.void_seq_no, voided.first_seq_no, voided.last_seq_no, voided.new_orders_only, voided.reason});
        if (learned == MatchingEngineStateMachine::VoidLearned::after_applying_some) {
            report_comparison_.refuse_to_lead(voided.void_seq_no, pubsub_itc_fw_app::FollowerCannotLeadReason::AppliedVoidedCommand,
                                              "it applied a command before it was told that a later command in the WAL voided it");
        }
    }
    died_applying_check_.voids_learned(died_applying_check_.command() != 0 &&
                                       state_machine_.voids().voiding(died_applying_check_.command(), fix_common::VoidedKind::cancel) != nullptr);
}

void MatchingEngineThread::apply_void_commands_command(const pubsub_itc_fw_app::VoidCommandsView& command, int64_t sequence_number, CommandSource source) {
    const MatchingEngineStateMachine::VoidCommandsApplied result = state_machine_.apply_void_commands(command, sequence_number, source);
    if (result.learned_too_late) {
        report_comparison_.refuse_to_lead(sequence_number, pubsub_itc_fw_app::FollowerCannotLeadReason::AppliedVoidedCommand,
                                          "it reached a void without having been told of it, after applying the commands it names");
    }
}

void MatchingEngineThread::handle_applied_through_query(const pubsub_itc_fw::EventMessage& message) {
    auto& arena_buffer = decode_arena_buffer();
    pubsub_itc_fw::BumpAllocator arena(arena_buffer.data(), arena_buffer.size());
    size_t arena_bytes_needed = 0;
    size_t bytes_consumed = 0;
    pubsub_itc_fw_app::AppliedThroughQueryView query{};
    if (!pubsub_itc_fw_app::decode(query, message.payload(), static_cast<size_t>(message.payload_size()), bytes_consumed, arena, arena_bytes_needed)) {
        PUBSUB_LOG_STR(get_logger(), pubsub_itc_fw::FwLogLevel::Error, "MatchingEngineThread: failed to decode AppliedThroughQuery -- dropping");
        return;
    }
    const pubsub_itc_fw_app::AppliedThrough answer{static_cast<int64_t>(config_.instance_id), state_machine_.highest_applied()};
    send_pdu(message.connection_id(), pubsub_itc_fw_app::AppliedThrough::message_pdu_id, 0, answer);
    PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info,
               "MatchingEngineThread: the peer engine, instance {}, asked which commands this one has applied -- told it through seq={}", query.instance_id,
               answer.highest_applied);
}

void MatchingEngineThread::handle_applied_through(const pubsub_itc_fw::EventMessage& message) {
    auto& arena_buffer = decode_arena_buffer();
    pubsub_itc_fw::BumpAllocator arena(arena_buffer.data(), arena_buffer.size());
    size_t arena_bytes_needed = 0;
    size_t bytes_consumed = 0;
    pubsub_itc_fw_app::AppliedThroughView answer{};
    if (!pubsub_itc_fw_app::decode(answer, message.payload(), static_cast<size_t>(message.payload_size()), bytes_consumed, arena, arena_bytes_needed)) {
        PUBSUB_LOG_STR(get_logger(), pubsub_itc_fw::FwLogLevel::Error, "MatchingEngineThread: failed to decode AppliedThrough -- dropping");
        return;
    }
    died_applying_check_.peer_answered(answer.highest_applied);
}

void MatchingEngineThread::handle_void_declined(const pubsub_itc_fw::EventMessage& message) {
    auto& arena_buffer = decode_arena_buffer();
    pubsub_itc_fw::BumpAllocator arena(arena_buffer.data(), arena_buffer.size());
    size_t arena_bytes_needed = 0;
    size_t bytes_consumed = 0;
    pubsub_itc_fw_app::VoidDeclinedView declined{};
    if (!pubsub_itc_fw_app::decode(declined, message.payload(), static_cast<size_t>(message.payload_size()), bytes_consumed, arena, arena_bytes_needed)) {
        PUBSUB_LOG_STR(get_logger(), pubsub_itc_fw::FwLogLevel::Error, "MatchingEngineThread: failed to decode VoidDeclined -- dropping");
        return;
    }
    died_applying_check_.declined(declined.seq_no, declined.reason);
}

pubsub_itc_fw::ConnectionID MatchingEngineThread::DiedApplyingLinks::ask_peer_which_commands_it_applied() {
    const pubsub_itc_fw::ConnectionID peer =
        owner_.outbound_peer_connection_id_.is_valid() ? owner_.outbound_peer_connection_id_ : owner_.inbound_peer_connection_id_;
    if (peer.is_valid()) {
        owner_.send_pdu(peer, pubsub_itc_fw_app::AppliedThroughQuery::message_pdu_id, 0,
                        pubsub_itc_fw_app::AppliedThroughQuery{static_cast<int64_t>(owner_.config_.instance_id)});
    }
    return peer;
}

void MatchingEngineThread::DiedApplyingLinks::start_peer_answer_timer() {
    owner_.start_timer(owner_.peer_answer_timer_id_, owner_.config_.lease.period);
}

void MatchingEngineThread::DiedApplyingLinks::stop_peer_answer_timer() {
    owner_.stop_timer(owner_.peer_answer_timer_id_);
}

void MatchingEngineThread::DiedApplyingLinks::send_void_request(int64_t command) {
    pubsub_itc_fw_app::VoidRequest request{};
    request.instance_id = static_cast<int64_t>(owner_.config_.instance_id);
    request.epoch = owner_.epoch_;
    request.seq_no = command;
    // To every sequencer order connection, as a halt request is: only the leading sequencer acts on it.
    for (const auto& connection_id : owner_.sequencer_order_connection_ids_) {
        owner_.send_pdu(connection_id, pubsub_itc_fw_app::VoidRequest::message_pdu_id, 0, request);
    }
}

void MatchingEngineThread::DiedApplyingLinks::start_void_request_timer() {
    owner_.start_timer(owner_.void_request_timer_id_, void_request_interval);
}

void MatchingEngineThread::DiedApplyingLinks::stop_void_request_timer() {
    owner_.stop_timer(owner_.void_request_timer_id_);
}

void MatchingEngineThread::DiedApplyingLinks::settled(int64_t command, pubsub_itc_fw_app::DiedApplyingOutcome outcome) {
    if (owner_.test_events_.has_value()) {
        owner_.test_events_->send_event(pubsub_itc_fw_app::DiedApplying::message_pdu_id, pubsub_itc_fw_app::DiedApplying{command, outcome});
    }
    // A catch-up begun while the question was open asked for nothing; it is asked for now.
    if (owner_.role_.role() == MeRole::Reconciling && !owner_.catch_up_.request_sent() && !owner_.sequencer_order_connection_ids_.empty()) {
        owner_.send_follow_request();
    }
}

bool MatchingEngineThread::SettingsLinks::leading() const {
    return owner_.lease_agent_.has_value() && owner_.lease_agent_->leading();
}

bool MatchingEngineThread::SettingsLinks::says_peer_may_lead() const {
    return owner_.lease_agent_.has_value() && owner_.lease_agent_->says_peer_may_lead();
}

void MatchingEngineThread::SettingsLinks::say_peer_may_not_lead() {
    pubsub_itc_fw::required_value(owner_.lease_agent_, "MatchingEngineThread: the lease agent").say_peer_may_not_lead(std::chrono::steady_clock::now());
}

void MatchingEngineThread::SettingsLinks::say_peer_may_lead() {
    pubsub_itc_fw::required_value(owner_.lease_agent_, "MatchingEngineThread: the lease agent").say_peer_may_lead(std::chrono::steady_clock::now());
}

void MatchingEngineThread::SettingsLinks::settings_differ(int64_t own_capacity, int64_t peer_capacity, bool barred_peer, bool secrets_differ) {
    if (owner_.test_events_.has_value()) {
        owner_.test_events_->send_event(
            pubsub_itc_fw_app::SettingsDifferFromPeer::message_pdu_id,
            pubsub_itc_fw_app::SettingsDifferFromPeer{owner_.peer_instance_id(), own_capacity, peer_capacity, barred_peer, secrets_differ});
    }
}

void MatchingEngineThread::report_resumed_as_leader() {
    if (test_events_.has_value()) {
        test_events_->send_event(pubsub_itc_fw_app::ResumedAsLeader::message_pdu_id,
                                 pubsub_itc_fw_app::ResumedAsLeader{resumed_through_, static_cast<int64_t>(order_book_.size())});
    }
}

} // namespaces

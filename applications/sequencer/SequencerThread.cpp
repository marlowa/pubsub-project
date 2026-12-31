// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include "SequencerThread.hpp"

#include "BarredEngineRule.hpp"
#include "EngineRecordFromWal.hpp"
#include "MembersSentFromTheWal.hpp"
#include "OrderRelease.hpp"
#include "RecoveryLimitRule.hpp"
#include "ReportAnsweringCommand.hpp"
#include "SequencerCommandIdentity.hpp"
#include "SequencerConfiguration.hpp"
#include "StalledEngineRule.hpp"
#include "TradingScheduleState.hpp"
#include "VenueStateFromTheWal.hpp"
#include "VoidFromWal.hpp"
#include "WalDiskRoom.hpp"
#include "WhereReportsStart.hpp"

#include <cerrno>
#include <sys/statvfs.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

#include <fmt/format.h>

#include <GatewayIds.hpp>
#include <LeasePairNumbers.hpp>
#include <OrderPathMetrics.hpp>
#include <SeqNumRangeWire.hpp>
#include <SeqNumRanges.hpp>
#include <SessionIdentity.hpp>
#include <TradingSession.hpp>
#include <VoidedCommandList.hpp>
#include <fix_orders.hpp>
#include <lease_messages.hpp>
#include <replication_messages.hpp>
#include <sequencer_test_events.hpp>
#include <venue_messages.hpp>

#include <pubsub_itc_fw/AllocatorConfiguration.hpp>
#include <pubsub_itc_fw/ApplicationThread.hpp>
#include <pubsub_itc_fw/ApplicationThreadConfiguration.hpp>
#include <pubsub_itc_fw/BumpAllocator.hpp>
#include <pubsub_itc_fw/CommandIdentityInterface.hpp>
#include <pubsub_itc_fw/ConfigurationException.hpp>
#include <pubsub_itc_fw/CpuLayout.hpp>
#include <pubsub_itc_fw/EventMessage.hpp>
#include <pubsub_itc_fw/FileSystemUtils.hpp>
#include <pubsub_itc_fw/FwLogLevel.hpp>
#include <pubsub_itc_fw/LeasePromiseStore.hpp>
#include <pubsub_itc_fw/LockedMemory.hpp>
#include <pubsub_itc_fw/LoggedCommandIdentifiers.hpp>
#include <pubsub_itc_fw/LoggingMacros.hpp>
#include <pubsub_itc_fw/PduHeader.hpp>
#include <pubsub_itc_fw/PreconditionAssertion.hpp>
#include <pubsub_itc_fw/PubSubItcException.hpp>
#include <pubsub_itc_fw/QueueConfiguration.hpp>
#include <pubsub_itc_fw/QuillLogger.hpp>
#include <pubsub_itc_fw/Reactor.hpp>
#include <pubsub_itc_fw/RecentAnswers.hpp>
#include <pubsub_itc_fw/ReplicatedWal.hpp>
#include <pubsub_itc_fw/RequiredValue.hpp>
#include <pubsub_itc_fw/SlabHandle.hpp>
#include <pubsub_itc_fw/TestEventChannel.hpp>
#include <pubsub_itc_fw/ThreadID.hpp>
#include <pubsub_itc_fw/TimerType.hpp>
#include <pubsub_itc_fw/TradingDayOfFile.hpp>
#include <pubsub_itc_fw/WalCursor.hpp>
#include <pubsub_itc_fw/WalEntryContents.hpp>
#include <pubsub_itc_fw/WalFollowerService.hpp>
#include <pubsub_itc_fw/WalFollowing.hpp>
#include <pubsub_itc_fw/WalHandedOverFollowers.hpp>
#include <pubsub_itc_fw/WalPosition.hpp>
#include <pubsub_itc_fw/WalReadingThread.hpp>

namespace sequencer {

namespace {

// The entries of a schedule as a request carries them, copied out of the request's bytes.
std::vector<ScheduledPhase> scheduled_phases(const pubsub_itc_fw_app::ListView<pubsub_itc_fw_app::TradingScheduleEntryView>& entries) {
    std::vector<ScheduledPhase> phases;
    phases.reserve(entries.length());
    for (const pubsub_itc_fw_app::TradingScheduleEntryView& entry : entries) {
        phases.push_back(ScheduledPhase{entry.phase, entry.earliest_utc_ns});
    }
    return phases;
}

// What VenueStateFromTheWal reads from a record's envelope, as decoded (WalRecordView) or about to be written (WalRecord).
template <typename Envelope> VenueStateFromTheWal::Record record_of(const Envelope& envelope) {
    VenueStateFromTheWal::Record record{};
    record.pdu_id = envelope.pdu_id;
    record.payload = envelope.payload.data;
    record.size = envelope.payload.size;
    record.has_answers_seq_no = envelope.has_answers_seq_no;
    record.answers_seq_no = envelope.answers_seq_no;
    record.produced_by_seq_no = envelope.produced_by_seq_no;
    record.has_trading_date = envelope.has_trading_date;
    record.trading_date = envelope.trading_date;
    record.wall_time_ns = envelope.wall_time_ns;
    record.has_report_position = envelope.has_report_engine_epoch && envelope.has_report_number;
    record.report_position = EngineReportPosition{envelope.report_engine_epoch, envelope.report_number};
    if (envelope.has_sender_comp_id) {
        record.sender_comp_id = envelope.sender_comp_id;
    }
    record.order_takes_another_cancel = envelope.order_takes_another_cancel;
    return record;
}

// Whether select_session_report keeps, before a report's payload, what its gateway is told beside it: one byte saying
// whether it was marked as a possible repeat, one byte with the length of the ClOrdID of the command it answers, and that
// ClOrdID. From the ClOrdID the gateway knows that the command has been answered.
enum class KeepForGateway : int8_t { No, Yes };

// Whether @p entry, a record of the WAL, is an execution report for the session @p identity; if it is, keeps its payload
// in @p kept, after what the gateway is told beside it when @p for_gateway says to. Runs on the
// reading thread, for an answer to a member's request, so it reads only the record and its own working memory.
bool select_session_report(const pubsub_itc_fw::WalEntryContents& entry, const fix_common::SessionIdentity& identity, std::vector<uint8_t>& kept,
                           KeepForGateway for_gateway) {
    if (entry.size == 0) {
        return false;
    }
    // One buffer for the reading thread's whole life, reused for every record it looks at: making and zeroing a fresh
    // one for each would cost more than reading the record, when an answer reads far back.
    thread_local std::vector<uint8_t> arena_buffer(64 * 1024);
    pubsub_itc_fw::BumpAllocator arena(arena_buffer.data(), arena_buffer.size());
    size_t consumed = 0;
    size_t needed = 0;
    pubsub_itc_fw_app::WalRecordView stored{};
    if (!pubsub_itc_fw_app::decode(stored, entry.bytes, entry.size, consumed, arena, needed)) {
        return false;
    }
    // Orders are not sent back to a member: it already knows what it sent.
    if (stored.pdu_id != static_cast<int16_t>(pubsub_itc_fw_app::PduId::PduIdTag::ExecutionReport) || !stored.has_sender_comp_id ||
        fix_common::SessionIdentity::make(stored.sender_comp_id, stored.has_origin_gateway_id ? stored.origin_gateway_id : gateway_ids::default_when_absent) !=
            identity) {
        return false;
    }
    kept.clear();
    if (for_gateway == KeepForGateway::Yes) {
        const bool has_id = stored.has_cl_ord_id && stored.cl_ord_id.size() <= std::numeric_limits<uint8_t>::max();
        const std::string_view cl_ord_id = has_id ? std::string_view{stored.cl_ord_id} : std::string_view{};
        kept.push_back(stored.poss_resend ? 1 : 0);
        kept.push_back(static_cast<uint8_t>(cl_ord_id.size()));
        kept.insert(kept.end(), cl_ord_id.begin(), cl_ord_id.end());
    }
    kept.insert(kept.end(), stored.payload.data, stored.payload.data + stored.payload.size);
    return true;
}

// Encodes @p message into @p out, for the reading thread to send; leaves @p out empty if it cannot be encoded.
template <typename Message> void encode_for_answer(const Message& message, std::vector<uint8_t>& out) {
    size_t written = 0;
    size_t needed = 0;
    static_cast<void>(pubsub_itc_fw_app::encode(message, nullptr, 0, written, needed));
    out.resize(needed);
    if (!pubsub_itc_fw_app::encode(message, out.data(), out.size(), written, needed)) {
        out.clear();
        return;
    }
    out.resize(written);
}
} // un-named namespace

namespace {

// The arbiter pool's identity as a voter in deciding which sequencer leads. The sequencers are 1 and 2.
constexpr int64_t arbiter_pool_voter_id = 3;
constexpr char promise_recorder_thread_name[] = "seqPromiseRec";

pubsub_itc_fw::QueueConfiguration make_queue_config() {
    pubsub_itc_fw::QueueConfiguration queue_configuration{};
    queue_configuration.low_watermark = 1;
    queue_configuration.high_watermark = 64;
    return queue_configuration;
}

pubsub_itc_fw::AllocatorConfiguration make_allocator_config(const SequencerConfiguration& config, pubsub_itc_fw::QuillLogger& logger) {
    pubsub_itc_fw::AllocatorConfiguration allocator_configuration{};
    allocator_configuration.pool_name = "SequencerPool";
    allocator_configuration.objects_per_pool = config.event_queue_pool_objects_per_slab;
    allocator_configuration.initial_pools = config.event_queue_pool_initial_slabs;
    allocator_configuration.handler_for_pool_exhausted = [&logger](void* /*context*/, int objects_per_pool) {
        PUBSUB_LOG(logger, pubsub_itc_fw::FwLogLevel::Error, "SequencerPool exhausted: chaining new pool slab ({} objects)", objects_per_pool);
    };
    return allocator_configuration;
}

// A named helper rather than a designated initialiser at the call site: this project builds
// as C++17, where designated initialisers are a C++20 feature and -Werror rejects them.
//
// Naming the scope is what opts this thread into the framework's per-thread metrics, and it
// matters more here than anywhere else on the order path. The sequencer sits between the two
// ends of the round trip -- every order reaches the matching engine through it and every
// report comes back through it -- so a round trip that is slow for want of this thread being
// scheduled is indistinguishable, from outside, from one that is slow anywhere else.
pubsub_itc_fw::ApplicationThreadConfiguration make_thread_config() {
    pubsub_itc_fw::ApplicationThreadConfiguration configuration;
    configuration.metrics_scope = "sequencer_thread";
    return configuration;
}

} // namespaces

// PDU IDs for the leader-follower and external WAL subscriber protocols.

SequencerThread::SequencerThread(pubsub_itc_fw::ApplicationThread::ConstructorToken token, pubsub_itc_fw::QuillLogger& logger, pubsub_itc_fw::Reactor& reactor,
                                 const SequencerConfiguration& config, pubsub_itc_fw::WalFollowingPositions& wal_positions)
    : ApplicationThread(token, logger, reactor, "SequencerThread", pubsub_itc_fw::ThreadID{1}, make_queue_config(), make_allocator_config(config, logger),
                        make_thread_config())
    , config_(config)
    , order_inbound_service_("inbound:" + std::to_string(config.listen_port))
    , execution_report_inbound_service_("inbound:" + std::to_string(config.execution_report_listen_port))
    , wal_subscriber_inbound_service_("inbound:" + std::to_string(config.wal_subscriber_listen_port))
    , peer_connection_id_{}
    , peer_inbound_connection_id_{}
    , arbiter_primary_connection_id_{}
    , arbiter_secondary_connection_id_{}
    , wal_positions_(wal_positions) {
    // The record of command identifiers is locked into memory as it is reserved, on a helper thread after this instance is
    // ready (docs/venue/the_sequencer_holds_its_memory_from_the_start.md). The limit on locked memory, the usual reason
    // locking fails, is checked here, before the reactor runs, so that a limit too low is a refusal to start: the
    // exception leaves the sequencer's main, which returns 1, as the matching engine's refusal does.
    check_limit_on_locked_memory();
    load_firm_shares();
    if (config_.ha_enabled) {
        lease_promise_store_.emplace(config_.wal_directory + "/lease_promise.state", pubsub_itc_fw::LeasePromiseStore::current_boot_id(), config_.trading_day);
        background_promise_recorder_.emplace(*lease_promise_store_, promise_recorder_thread_name);
        register_extra_thread(background_promise_recorder_->writer_pthread_id(), promise_recorder_thread_name);
    }
    register_extra_thread(last_state_.writer_pthread_id(), last_state_thread_name);
}

void SequencerThread::on_initial_event() {
    // The log starts a helper thread to prepare its next segment, and a new thread inherits the
    // processor mask of whichever thread created it. This one is created from here, on the
    // application thread, by then pinned to a processor reserved for the order path -- so
    // without being told otherwise the helper does its file opening and memory mapping on the
    // processor this thread sequences every order on. Told before the log is opened, because
    // opening it is what starts the helper. See BUG-0093.
    pubsub_itc_fw::CpuLayout helper_layout;
    const auto [helper_layout_loaded, helper_layout_error] = helper_layout.load(config_.cpu_layout_file, config_.cpu_layout_component);
    if (!helper_layout_loaded) {
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Warning,
                   "SequencerThread: could not read the CPU layout, so the log's helper thread stays where it lands: {}", helper_layout_error);
    }

    // Registered before the replicated WAL is made, because it is given the handles. Each is a no-op
    // when metrics are disabled, and the application and component tokens come from configuration.
    if (!config_.wal_append_buckets.empty()) {
        wal_append_histogram_ = get_reactor().metrics().register_histogram(
            "sequencer_thread", "wal_append_nanoseconds", "Nanoseconds spent committing one record to the write-ahead log", config_.wal_append_buckets);
    }
    running_alone_gauge_ = get_reactor().metrics().register_gauge(
        "sequencer_thread", "sequencer_running_alone",
        "1 while this sequencer leads and commits orders without waiting for its follower: no follower is connected, the follower is being brought "
        "up to date, or it is too far behind. A loss of resilience. Expected to be 0, apart from a few seconds after a start or a change of leader");
    following_engine_without_progress_gauge_ = get_reactor().metrics().register_gauge(
        "sequencer_thread", "sequencer_following_engine_without_progress_seconds",
        "How long the matching engine that follows has gone without applying a command while the leading engine moved on. Above the stall limit "
        "the venue has no working standby engine: a loss of resilience, not of service");
    gateway_outages_gauge_ = get_reactor().metrics().register_gauge(
        "sequencer_thread", "sequencer_gateway_protocols_down",
        "How many protocols, FIX and binary, have had no gateway instance up for longer than the alarm's wait, as the leading sequencer sees it. "
        "Members who use such a protocol cannot trade. Expected to be 0");
    engine_longest_without_progress_gauge_ = get_reactor().metrics().register_gauge(
        "sequencer_thread", "sequencer_engine_longest_without_progress_seconds",
        "The longest this sequencer, leading, has seen the matching engine orders are routed to go without applying a command it had, or without "
        "sending a report it held. A healthy engine stays well below the stall limit; at the limit the engine is judged to have stopped working");
    // How changes of leader go when the disk is slow (BUG-0228). Each is recorded on this thread, its one writer.
    const std::vector<double> lease_milliseconds_buckets{1, 2, 5, 10, 20, 50, 100, 200, 500, 1000, 2000, 5000};
    epoch_record_histogram_ = get_reactor().metrics().register_histogram(
        "sequencer_thread", "sequencer_epoch_record_milliseconds",
        "Milliseconds taken to record a new epoch on disk, on this thread, before the new generation is acted on", lease_milliseconds_buckets);
    lease_left_when_leading_histogram_ = get_reactor().metrics().register_histogram(
        "sequencer_thread", "sequencer_lease_left_when_leading_milliseconds",
        "Milliseconds of the lease left when this instance acted on taking the lead, after recording its epoch; 0 if none was left",
        lease_milliseconds_buckets);
    promise_record_histogram_ =
        get_reactor().metrics().register_histogram("sequencer_thread", "sequencer_promise_record_milliseconds",
                                                   "Milliseconds each background write of the lease promise record took", lease_milliseconds_buckets);
    disk_check_gauge_ = get_reactor().metrics().register_gauge(
        "sequencer_thread", "sequencer_disk_check_worst_milliseconds",
        "The longest of the trial records of the epoch made at start-up, in milliseconds: how fast the WAL's disk syncs. Expected to be well under a "
        "quarter of the lease");
    wal_bytes_gauge_ = get_reactor().metrics().register_gauge("sequencer_thread", "sequencer_wal_bytes",
                                                              "The size of this instance's write-ahead log, which is never trimmed during the day");
    wal_disk_free_bytes_gauge_ = get_reactor().metrics().register_gauge("sequencer_thread", "sequencer_wal_disk_free_bytes",
                                                                        "The bytes free on the disk that holds the write-ahead log");
    wal_disk_needed_bytes_gauge_ = get_reactor().metrics().register_gauge(
        "sequencer_thread", "sequencer_wal_disk_needed_bytes",
        "About how many more bytes the write-ahead log needs for the rest of the trading day, if as many orders arrive as the venue is configured to take. "
        "Expected to be less than sequencer_wal_disk_free_bytes");
    leases_run_out_counter_ = get_reactor().metrics().register_counter("sequencer_thread", "sequencer_leases_run_out_total",
                                                                       "Times this instance stopped leading because its lease ran out. Expected to be 0");
    wal_syncs_without_follower_counter_ = get_reactor().metrics().register_counter(
        "sequencer_thread", "sequencer_wal_syncs_without_follower_total",
        "Syncs of the WAL to disk made while this instance led and committed orders without waiting for its follower, once every "
        "wal.sync_interval_while_without_follower_milliseconds. Rises only while sequencer_running_alone is 1");

    // The WAL, kept on both instances of the pair, and the deciding of which instance leads. Opening it
    // reads every record, discards any after a gap, and recovers the epoch; with HA off, this instance
    // leads before open() returns. The routing map is intentionally not rebuilt from the WAL: by the
    // time the sequencer restarts, the ME has almost certainly already sent ERs for any in-flight orders
    // from the previous run, and those ERs will not be re-sent. ERs for unroutable seq_nos are handled
    // by the "not in routing map" fallback in on_framework_pdu_message().
    pubsub_itc_fw::ReplicatedWalConfiguration wal_configuration;
    wal_configuration.owner_name = "SequencerThread";
    wal_configuration.wal_directory = config_.wal_directory;
    wal_configuration.trading_day = config_.trading_day;
    wal_configuration.wal_segment_size = config_.wal_segment_size;
    wal_configuration.segments_kept_ready = config_.wal_segments_kept_ready;
    if (helper_layout_loaded) {
        wal_configuration.helper_cores = helper_layout.background_cores();
        background_cores_ = helper_layout.background_cores();
    }
    wal_configuration.ha_enabled = config_.ha_enabled;
    wal_configuration.pair_id = fix_common::pair_id_of(pubsub_itc_fw_app::ComponentGroup::sequencer);
    wal_configuration.instance_id = static_cast<int64_t>(config_.instance_id);
    wal_configuration.third_voter_id = arbiter_pool_voter_id;
    wal_configuration.third_voter_name = "the arbiter";
    wal_configuration.lease = config_.lease;
    wal_configuration.wal_append_histogram = wal_append_histogram_;
    wal_configuration.running_alone_gauge = running_alone_gauge_;
    wal_configuration.sync_interval_without_follower = config_.wal_sync_interval_without_follower;
    wal_configuration.wal_syncs_without_follower = wal_syncs_without_follower_counter_;
    wal_configuration.epoch_record_milliseconds = epoch_record_histogram_;
    wal_configuration.lease_left_when_leading_milliseconds = lease_left_when_leading_histogram_;
    wal_configuration.lease_metrics.promise_record_milliseconds = promise_record_histogram_;
    wal_configuration.lease_metrics.leases_run_out = leases_run_out_counter_;
    wal_configuration.disk_check_worst_milliseconds = disk_check_gauge_;
    // The WAL keeps a record of the commands it holds, with high availability on or off, so that the leader writes a
    // command into the WAL at most once, and refuses a member that uses an identifier again
    // (docs/availability/one_check_against_sequencing_twice.md).
    wal_configuration.command_identity = &command_identity_;
    wal_configuration.identifiers_reserved = config_.record_entries();
    // Locked into memory as it is reserved, so that a lookup on this thread never waits for a page to be read back from
    // disk; the limit on locked memory has been checked in the constructor.
    wal_configuration.hold_identifiers_in_memory = true;
    std::optional<pubsub_itc_fw::PromisesKeptElsewhere> promises_elsewhere;
    if (background_promise_recorder_.has_value()) {
        const pubsub_itc_fw::LeasePromiseStore& promise_store = pubsub_itc_fw::required_value(lease_promise_store_, "SequencerThread: the lease promise store");
        promises_elsewhere.emplace(pubsub_itc_fw::PromisesKeptElsewhere{&*background_promise_recorder_, promise_store.load(), promise_store.load_statement()});
    }
    replicated_wal_.emplace(std::move(wal_configuration), get_logger(), replication_links_, lease_links_, replicated_wal_events_, promises_elsewhere);
    // Only when a test started this instance (docs/availability/test_events.md).
    if (config_.test_events.enabled) {
        test_events_.emplace(test_event_links_, config_.test_events.component, static_cast<int64_t>(config_.instance_id), "SequencerThread");
        replicated_wal_->report_test_events_to(*test_events_);
    }
    // The reading thread reads only before the position published here, and sends a follower nothing
    // above the limit published here (docs/availability/following_the_wal.md, section 3.2).
    replicated_wal_->publish_positions_to(wal_positions_);
    serving_.start(replicated_wal_->wal(), config_.wal_directory, wal_positions_, publisher_links_,
                   pubsub_itc_fw::WalKeptRecordsCapacity{config_.records_kept_for_publishers, config_.bytes_kept_for_publishers});
    if (config_.ha_enabled) {
        replicated_wal_->use_peer_catch_up(serving_);
    }
    const int64_t recovered_seq = replicated_wal_->open(std::chrono::steady_clock::now());
    // The WAL is the record of one trading day, and its first record, the start of day, says which (R-0164). A WAL from
    // another day, or one holding records but no start of day, is never taken for a restart of this one (BUG-0137); it is
    // left exactly as it was.
    // TEST CONTRACT -- ha_test.py matches "refusing to start" and "trading day" in this Error.
    {
        std::string problem;
        if (venue_state_.trading_day_started() && venue_state_.trading_day() != config_.trading_day) {
            problem = pubsub_itc_fw::another_days_file(config_.wal_directory, venue_state_.trading_day(), config_.trading_day);
        } else if (!venue_state_.trading_day_started() && replicated_wal_->last_seq_no() > 0) {
            problem = fmt::format("the WAL in {} holds records through seq={} but no start of day, so it belongs to no trading day this sequencer can name",
                                  config_.wal_directory, replicated_wal_->last_seq_no());
        }
        if (!problem.empty()) {
            PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Error,
                       "SequencerThread: refusing to start for trading day {} -- {}. The WAL is left as it was: {}", config_.trading_day, problem,
                       pubsub_itc_fw::another_days_files_remedy);
            throw pubsub_itc_fw::ConfigurationException(problem);
        }
    }
    replicated_wal_->start_building_record_of_commands();
    if (recovered_seq > 0) {
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info,
                   "SequencerThread: WAL open complete: recovered seq_no={}, record_count={}, next_sequence_number={}", recovered_seq,
                   replicated_wal_->wal().record_count(), replicated_wal_->next_seq_no());
    } else {
        PUBSUB_LOG_STR(get_logger(), pubsub_itc_fw::FwLogLevel::Info, "SequencerThread: WAL is fresh (no prior records), starting from seq_no=1");
    }
    check_wal_disk_room_at_start_up(replicated_wal_->wal());

    // The last time this process knew of a matching engine it routed orders to, which measures how long the venue was
    // without one when the whole venue was down; no earlier than the first record, before which there was nothing to
    // recover (EngineAbsenceRule).
    presence_.started(config_.wal_directory, config_.trading_day, replicated_wal_->wal().first_wall_time_ns().value_or(0), config_.wall_clock->now_ns());
    engine_absence_timer_id_ = create_timer(pubsub_itc_fw::TimerType(pubsub_itc_fw::TimerType::Recurring));
    start_timer(engine_absence_timer_id_, engine_absence_check_interval);
    // Checked between messages, as the lease tick is, so that a backlog in this thread's queue does not hold up the rounds
    // in which the engine is judged: a round that waited behind the backlog would make the engine look still for as long
    // as this thread took to reach it (docs/availability/a_matching_engine_that_stops_working.md, section 3.1).
    engine_judgement_timer_id_ = create_recurring_timer_checked_between_messages();
    start_timer(engine_judgement_timer_id_, StalledEngineRule::query_interval);

    wal_check_timer_id_ = create_timer(pubsub_itc_fw::TimerType(pubsub_itc_fw::TimerType::Recurring));
    start_timer(wal_check_timer_id_, std::chrono::seconds(config_.check_interval_seconds));
    PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info, "SequencerThread: WAL check timer started (interval={}s)", config_.check_interval_seconds);

    if (!config_.ha_enabled) {
        // TEST CONTRACT -- ha_test.py matches this text (scenario 47), because what it checks is that an operator is told why both instances lead.
        PUBSUB_LOG_STR(get_logger(), pubsub_itc_fw::FwLogLevel::Info, "SequencerThread: ha_enabled=false -- starting as leader immediately");
    } else {
        // Checked by the clock before each message, so that a lease that has run out is noticed within one message rather
        // than after every message queued ahead of the timer's event (docs/bug_list.md, BUG-0262). A test can make it an
        // ordinary timer, to show what happens without the check.
        lease_tick_timer_id_ = config_.test_events.lease_tick_not_checked_between_messages
                                   ? create_timer(pubsub_itc_fw::TimerType(pubsub_itc_fw::TimerType::Recurring))
                                   : create_recurring_timer_checked_between_messages();
        start_timer(lease_tick_timer_id_, pubsub_itc_fw::LeaseTiming::tick_interval);
        acknowledgement_watch_timer_id_ = create_timer(pubsub_itc_fw::TimerType(pubsub_itc_fw::TimerType::Recurring));
        start_timer(acknowledgement_watch_timer_id_, pubsub_itc_fw::ReplicatedWal::acknowledgement_watch_interval);
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info,
                   "SequencerThread: ha_enabled=true -- leading only while the peer or the arbiter grants a lease (period={} ms); nothing is asked for "
                   "during the first period",
                   config_.lease.period.count());
    }

    // One family, four children, told apart by scope. Registered together so that a
    // deployment cannot end up with some checkpoints of the path and not others, which would
    // read as a stage taking no time rather than as a stage not being measured.
    if (!config_.order_path_elapsed_buckets.empty()) {
        order_in_elapsed_histogram_ =
            get_reactor().metrics().register_histogram(order_path_metrics::order_in_scope, order_path_metrics::order_path_elapsed_metric_name,
                                                       order_path_metrics::order_path_elapsed_help, config_.order_path_elapsed_buckets);
        order_out_elapsed_histogram_ =
            get_reactor().metrics().register_histogram(order_path_metrics::order_out_scope, order_path_metrics::order_path_elapsed_metric_name,
                                                       order_path_metrics::order_path_elapsed_help, config_.order_path_elapsed_buckets);
        execution_report_in_elapsed_histogram_ =
            get_reactor().metrics().register_histogram(order_path_metrics::execution_report_in_scope, order_path_metrics::order_path_elapsed_metric_name,
                                                       order_path_metrics::order_path_elapsed_help, config_.order_path_elapsed_buckets);
        execution_report_out_elapsed_histogram_ =
            get_reactor().metrics().register_histogram(order_path_metrics::execution_report_out_scope, order_path_metrics::order_path_elapsed_metric_name,
                                                       order_path_metrics::order_path_elapsed_help, config_.order_path_elapsed_buckets);
    }

    // A mount option decides whether this component meets its latency requirement, and nothing
    // in the configuration reveals it, so it is checked and said out loud at startup.
    //
    // Every writeback of a dirty mapped page also dirties the inode's timestamps, and an inode
    // change is journalled metadata -- so each flush drags the log into an ext4 journal
    // transaction, and waiting for one to commit is uninterruptible. `lazytime` keeps timestamp
    // updates in memory instead. Measured on 2026-08-31 over 9.3 million records, same load and
    // same hardware, with only this option changed:
    //
    //     relatime   5 appends over 100 ms, 1 over 500 ms, worst reactor stall 845 ms
    //     lazytime   0 appends over  10 ms,                worst reactor stall   0 ms
    //
    // A machine rebuilt without it will look as though the venue has regressed for no reason,
    // which is why this warns rather than staying silent. It is a warning and not a refusal:
    // the venue works correctly without it, only slower in the tail.
    const std::string wal_mount_options = pubsub_itc_fw::FileSystemUtils::mount_options(config_.wal_directory);
    if (wal_mount_options.empty()) {
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Warning,
                   "SequencerThread: cannot tell how the filesystem holding the log at {} is mounted, so cannot confirm it uses lazytime. See "
                   "docs/operations/filesystem_requirements.md",
                   config_.wal_directory);
    } else if (wal_mount_options.find("lazytime") == std::string::npos) {
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Warning,
                   "SequencerThread: the filesystem holding the log at {} is mounted [{}] and does NOT use lazytime. Commit latency will show "
                   "occasional stalls of hundreds of milliseconds. Remount with lazytime. See docs/operations/filesystem_requirements.md",
                   config_.wal_directory, wal_mount_options);
    } else {
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info, "SequencerThread: the log at {} is on a filesystem mounted [{}]", config_.wal_directory,
                   wal_mount_options);
    }

    // Whether the log's segments are being created ahead of the writer, or the writer is having
    // to do it. The append histogram says what a commit cost; this says why. Without it a tail
    // that fails to improve cannot be told apart from a helper that never kept up.
    wal_segments_filled_inline_gauge_ = get_reactor().metrics().register_gauge(
        "sequencer_thread", "wal_segments_filled_inline",
        "Log segments the writer created itself instead of adopting one prepared ahead of it. Expected to be 1, for the first segment");
    command_record_entries_gauge_ = get_reactor().metrics().register_gauge(
        "sequencer_thread", "sequencer_command_record_entries",
        "The entries the record of command identifiers holds: one for each new order and each order's first cancel today. When the room left "
        "falls to the matching engine's open-order capacity, trading halts for the rest of the day");
    command_record_capacity_gauge_ = get_reactor().metrics().register_gauge(
        "sequencer_thread", "sequencer_command_record_capacity",
        "The most entries the record of command identifiers can hold: twice the most new orders the venue takes in a day. Shown beside "
        "sequencer_command_record_entries");
    // Known from the configuration, so set at once rather than left at zero until the first check of the WAL.
    command_record_capacity_gauge_.set(static_cast<double>(config_.record_entries()));
    damaged_record_gauge_ = get_reactor().metrics().register_gauge(
        "sequencer_thread", "sequencer_wal_damaged_record",
        "The number of a record in the write-ahead log that could not be read when a follower was being caught up, so that the follower "
        "was not caught up past it and does not act; 0 when there is none. Expected to be 0");
    kept_reports_lost_gauge_ = get_reactor().metrics().register_gauge(
        "sequencer_thread", "sequencer_kept_reports_lost",
        "Reports from the matching engine, kept in case this instance takes the lead, that were overwritten while still needed because the store "
        "was full. Expected to be 0");
    reports_dropped_unbound_gauge_ = get_reactor().metrics().register_gauge(
        "sequencer_thread", "sequencer_reports_dropped_unbound",
        "Execution reports dropped because the member's session was connected to no gateway. A member that is away has its reports dropped "
        "and sent when it logs on again, so this is not always 0; a report dropped for a member that is connected means the member was "
        "never told");
    held_reports_dropped_gauge_ = get_reactor().metrics().register_gauge(
        "sequencer_thread", "sequencer_held_reports_dropped_full",
        "Execution reports held until the gateways announced their sessions that were dropped because the room for them was full. "
        "Expected to be 0");
}

void SequencerThread::on_app_ready_event() {
    if (test_events_.has_value()) {
        connect_to_service(std::string(pubsub_itc_fw::TestEventChannel::service_name));
    }
    for (const auto& endpoint : config_.gateway_endpoints) {
        connect_to_service(endpoint.service_name());
    }
    connect_to_service("matching_engine");
    if (config_.ha_enabled) {
        connect_to_service("matching_engine_secondary");
        connect_to_service("arbiter_primary");
        connect_to_service("arbiter_secondary");
        connect_to_service("peer");
    }
}

void SequencerThread::on_connection_established(pubsub_itc_fw::ConnectionID id) {
    if (test_events_.has_value() && test_events_->on_connection_established(id)) {
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info, "SequencerThread: connection {} to the test's event listener established", id.get_value());
        // A change of role made before the connection was is reported now, so that the test learns the role whenever
        // it connects.
        replicated_wal().report_role_to_test_events();
        return;
    }
    const std::string_view service = id.service_name();
    const std::string peer_inbound_service = "inbound:" + std::to_string(config_.peer_listen_port);

    const auto endpoint = std::find_if(config_.gateway_endpoints.begin(), config_.gateway_endpoints.end(),
                                       [&service](const auto& candidate) { return candidate.service_name() == service; });
    if (endpoint != config_.gateway_endpoints.end()) {
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info, "SequencerThread: gateway protocol={} instance={} connection {} established",
                   endpoint->protocol, endpoint->instance, id.get_value());
        reports_.gateway_connected(endpoint->protocol, endpoint->instance, id);
        gateway_outage_.connected(endpoint->protocol, endpoint->instance, std::chrono::steady_clock::now());
        start_requests_kept_for(endpoint->protocol, endpoint->instance);
        // Tell it the acceptance state straight away. A transition-only design gets exactly
        // this case wrong: a gateway starting during an outage would otherwise assume the
        // venue was fine, which is the default that caused BUG-0009 in the first place.
        // EnginePresence::refresh_order_acceptance tells every gateway when it changes anything, and this connection
        // is already known by then, so sending again here would duplicate it.
        if (!presence_.refresh_order_acceptance(std::chrono::steady_clock::now())) {
            send_order_acceptance(id);
        }
    } else if (service == "matching_engine") {
        // Claim the order connection only if nothing else currently holds it. An engine that
        // connects here is the one configured as primary, which is not the same thing as the
        // one that leads: after a failover the promoted secondary holds leadership, and a
        // restarting primary that took this slot would be sent orders it discards as a
        // follower. Its RoleAnnouncement decides, not the fact that it dialled in.
        engine_routing_.connected(me_primary_instance_id, id, ClaimIfNothingRoutedFlag{ClaimIfNothingRoutedFlag::ClaimIfNothingRouted});
        if (engine_routing_.active() == id) {
            PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info, "SequencerThread: order connection {} to matching engine instance {} carries orders{}",
                       id.get_value(), me_primary_instance_id,
                       engine_routing_.announced_leader() == me_primary_instance_id ? ", because it had already announced that it leads" : "");
        } else {
            PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info,
                       "SequencerThread: matching engine connection {} established while connection {} is already active -- held as standby pending its role",
                       id.get_value(), engine_routing_.active().get_value());
        }
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info, "SequencerThread: matching engine order connection {} established", id.get_value());
    } else if (service == "matching_engine_secondary") {
        engine_routing_.connected(me_secondary_instance_id, id, ClaimIfNothingRoutedFlag{ClaimIfNothingRoutedFlag::DoNotClaimIfNothingRouted});
        if (engine_routing_.active() == id) {
            PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info,
                       "SequencerThread: order connection {} to matching engine instance {}, which had already announced leadership -- routing there",
                       id.get_value(), me_secondary_instance_id);
        }
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info, "SequencerThread: ME-secondary standby connection {} established (pre-warmed for failover)",
                   id.get_value());
    } else if (service == "arbiter_primary") {
        arbiter_primary_connection_id_ = id;
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info, "SequencerThread: arbiter-primary connection {} established", id.get_value());
    } else if (service == "arbiter_secondary") {
        arbiter_secondary_connection_id_ = id;
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info, "SequencerThread: arbiter-secondary connection {} established", id.get_value());
    } else if (service == "peer") {
        peer_connection_id_ = id;
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info, "SequencerThread: outbound peer connection {} established", id.get_value());
        if (replicated_wal_.has_value()) {
            replicated_wal_->on_peer_connection_established(std::chrono::steady_clock::now());
        }
    } else if (service == peer_inbound_service) {
        peer_inbound_connection_id_ = id;
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info, "SequencerThread: inbound peer connection {} established", id.get_value());
        if (replicated_wal_.has_value()) {
            replicated_wal_->on_peer_connection_established(std::chrono::steady_clock::now());
        }
    } else if (service == "inbound:" + std::to_string(config_.listen_port)) {
        // A gateway's connection for orders. While reading from the gateways is paused, a gateway that
        // connects is paused too.
        orders_.order_connection_established(id);
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info, "SequencerThread: gateway order connection {} established{}", id.get_value(),
                   orders_.reading() != OrderRelease::Reading::reading ? " -- reading from it is paused while orders wait" : "");
    } else if (service == wal_subscriber_inbound_service_) {
        publisher_connections_.push_back(id);
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info, "SequencerThread: publisher connection {} established -- awaiting WalFollowRequest",
                   id.get_value());
    } else if (service == "inbound:" + std::to_string(config_.execution_report_listen_port)) {
        report_connections_.push_back(id);
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info, "SequencerThread: connection {} from a matching engine for reports established",
                   id.get_value());
        // At most this many of its reports wait in this thread's queue, so that a pause in reading them, for want of room
        // for waiting reports, leaves a place for every report already read (update_report_reading). A test setting
        // limits it further, so that the reports this instance cannot keep up with stay in the engine's socket.
        limit_messages_waiting(id, config_.test_events.read_reports_slowly_us > 0 ? 64 : report_messages_waiting_limit);
        if (report_reading_paused_) {
            pause_reading(id);
        }
        announce_role_to_engine(id);
        // An engine opens its connection for reports only once it is listening for orders, so this is the moment a
        // connection to it for orders would succeed. A restarted engine would otherwise wait for this sequencer's next
        // attempt, up to the reactor's retry interval of 2 seconds later, which is most of the time its restart costs
        // members. Which engine this is is not known until it announces its role, so the attempt to connect to each is
        // made now: an engine already connected has no attempt waiting and is left alone (BUG-0237).
        connect_now("matching_engine");
        if (config_.ha_enabled) {
            connect_now("matching_engine_secondary");
        }
    } else {
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info, "SequencerThread: inbound connection {} established ({})", id.get_value(), service);
    }

    // An engine connection that opens may be to an engine that already announced that it leads.
    if (engine_routing_.is_engine_connection(id)) {
        engine_routing_changed();
    }
}

void SequencerThread::announce_role_to_engine(const pubsub_itc_fw::ConnectionID& connection) {
    pubsub_itc_fw_app::RoleAnnouncement announcement{};
    announcement.instance_id = static_cast<int64_t>(config_.instance_id);
    announcement.group = pubsub_itc_fw_app::ComponentGroup::sequencer;
    announcement.current_role = role_;
    announcement.epoch = role_epoch_;
    send_pdu(connection, pubsub_itc_fw_app::RoleAnnouncement::message_pdu_id, 0, announcement);
}

void SequencerThread::engine_routing_changed() {
    // Said when an engine takes orders again, not when the next order happens to arrive, so that a
    // venue that recovers while nothing is trading says so; and the orders held meanwhile go to it.
    if (role_ != pubsub_itc_fw_app::Role::leader || !replicated_wal_.has_value()) {
        return;
    }
    note_whether_an_engine_takes_orders();
    release_orders_that_waited_for_the_engine();
}

void SequencerThread::on_connection_lost(const pubsub_itc_fw::ConnectionID& id, const std::string& reason) {
    if (test_events_.has_value() && test_events_->on_connection_lost(id, reason)) {
        PUBSUB_LOG(get_logger(), departure_level(), "SequencerThread: the connection to the test's event listener is lost ({}) -- no more test events are sent",
                   reason);
        return;
    }
    report_connections_.erase(std::remove(report_connections_.begin(), report_connections_.end(), id), report_connections_.end());
    stop_answering_on(id);
    if (const std::optional<int64_t> instance = presence_.connection_lost(id); instance.has_value()) {
        // The engine that said it leads has gone, or at least the connection it said so on has: it is no longer taken to
        // lead when a void is asked for, and is sent no orders until it is caught up to lead or says so again, so that a
        // restarted process is not sent orders on its predecessor's word (docs/availability/voided_commands.md, 5.1).
        engine_routing_.leader_announcement_lost(*instance);
        note_whether_an_engine_takes_orders();
    }
    const std::optional<ReportForwarding::GatewayKey> lost_gateway = reports_.connection_lost(id);
    if (lost_gateway.has_value()) {
        PUBSUB_LOG(get_logger(), departure_level(), "SequencerThread: gateway id {} connection {} lost: {}", *lost_gateway, id.get_value(), reason);
        // Every session the gateway held has ended without a clean Logout: the gateway can carry out nothing for them now
        // (docs/availability/cancel_on_disconnect_where_the_orders_are.md, section 3.1). Collected first, since ending one
        // writes into the WAL.
        const auto protocol = static_cast<int16_t>(*lost_gateway >> 16);
        const auto instance = static_cast<int16_t>(static_cast<uint16_t>(*lost_gateway & 0xFFFF));
        std::vector<fix_common::SessionIdentity> ended;
        sessions_.for_each_bound_to(protocol, instance, [&ended](const fix_common::SessionIdentity& identity) { ended.push_back(identity); });
        for (const fix_common::SessionIdentity& identity : ended) {
            session_ended(identity, LoggedOutFlag{LoggedOutFlag::ConnectionLost});
        }
        gateway_outage_.lost(protocol, instance, static_cast<int64_t>(ended.size()), std::chrono::steady_clock::now());
    } else if (engine_routing_.is_engine_connection(id)) {
        serving_.engine_connection_lost(id);
        presence_.catch_up_ended(id);
        const bool carried_orders = engine_routing_.active() == id;
        engine_routing_.lost(id);
        note_whether_an_engine_takes_orders();
        if (carried_orders) {
            PUBSUB_LOG(get_logger(), departure_level(),
                       "SequencerThread: matching engine order connection {} lost: {} -- the other engine may promote and reconnect", id.get_value(), reason);
            if (orders_.awaiting_engine_position()) {
                // The engine that was asked is gone. Whichever engine acts next catches up from this
                // log before it acts, which sends it everything the asked one lacked, so nothing more
                // is waited for.
                orders_.stop_awaiting_engine_position("the matching engine it asked has disconnected; whichever engine acts next catches up from this log");
            }
        } else {
            PUBSUB_LOG(get_logger(), departure_level(), "SequencerThread: standby matching engine connection {} lost: {}", id.get_value(), reason);
        }
    } else if (id == arbiter_primary_connection_id_) {
        arbiter_primary_connection_id_ = pubsub_itc_fw::ConnectionID{};
        PUBSUB_LOG(get_logger(), departure_level(), "SequencerThread: arbiter-primary connection {} lost: {}", id.get_value(), reason);
    } else if (id == arbiter_secondary_connection_id_) {
        arbiter_secondary_connection_id_ = pubsub_itc_fw::ConnectionID{};
        PUBSUB_LOG(get_logger(), departure_level(), "SequencerThread: arbiter-secondary connection {} lost: {}", id.get_value(), reason);
    } else if (id == peer_connection_id_) {
        peer_connection_id_ = pubsub_itc_fw::ConnectionID{};
        PUBSUB_LOG(get_logger(), departure_level(), "SequencerThread: outbound peer connection {} lost: {}", id.get_value(), reason);
        if (replicated_wal_.has_value()) {
            replicated_wal_->on_peer_connection_lost(std::chrono::steady_clock::now());
        }
    } else if (id == peer_inbound_connection_id_) {
        peer_inbound_connection_id_ = pubsub_itc_fw::ConnectionID{};
        PUBSUB_LOG(get_logger(), departure_level(), "SequencerThread: inbound peer connection {} lost: {}", id.get_value(), reason);
        if (replicated_wal_.has_value()) {
            replicated_wal_->on_peer_connection_lost(std::chrono::steady_clock::now());
        }
    } else if (orders_.order_connection_lost(id)) {
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info, "SequencerThread: gateway order connection {} lost: {}", id.get_value(), reason);
    } else if (is_publisher_connection(id)) {
        serving_.publisher_connection_lost(id);
        publisher_connections_.erase(std::remove(publisher_connections_.begin(), publisher_connections_.end(), id), publisher_connections_.end());
        phase_requests_.publisher_gone(id);
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info, "SequencerThread: publisher connection {} lost: {}", id.get_value(), reason);
    } else {
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info, "SequencerThread: inbound connection {} lost: {}", id.get_value(), reason);
    }
}

void SequencerThread::on_framework_pdu_message(const pubsub_itc_fw::EventMessage& message) {
    const pubsub_itc_fw::ConnectionID& connection_id = message.connection_id();
    const std::string_view service = connection_id.service_name();

    PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Debug, "TRACE on_framework_pdu_message: message.connection_id value={} service_name=[{}]",
               connection_id.get_value(), service);

    if (test_events_.has_value() && test_events_->on_framework_pdu_message(message)) {
        release_pdu_payload(message);
        return;
    }

    // Peer PDUs arrive on the outbound peer connection or from the inbound peer listener.

    if (connection_id == peer_connection_id_ || connection_id == peer_inbound_connection_id_) {
        handle_peer_pdu(connection_id, message);
        release_pdu_payload(message);
        return;
    }

    // Arbiter PDUs: the active arbiter's answers to this sequencer's lease requests, and either arbiter's confirmation that it
    // holds this sequencer's statement about its peer.
    if (connection_id == arbiter_primary_connection_id_ || connection_id == arbiter_secondary_connection_id_) {
        const auto pdu_id = message.pdu_id();
        const bool lease_answer = pdu_id == pubsub_itc_fw::LeaseGrant::message_pdu_id || pdu_id == pubsub_itc_fw::LeaseRefusal::message_pdu_id ||
                                  pdu_id == pubsub_itc_fw::StatementHeld::message_pdu_id;
        if (lease_answer && replicated_wal_.has_value()) {
            static_cast<void>(replicated_wal_->handle_message(connection_id, pdu_id, message.payload(), static_cast<size_t>(message.payload_size()),
                                                              std::chrono::steady_clock::now()));
        } else {
            PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Warning, "SequencerThread: unexpected PDU {} from an arbiter -- dropping", message.pdu_id());
        }
        release_pdu_payload(message);
        return;
    }

    // A matching engine asking to be brought up to date before it acts. Accepted on this
    // sequencer's order connection to either engine, whichever carries orders at the moment: an
    // engine that is about to lead may be on either, and a request dropped because routing pointed
    // elsewhere left the venue with no engine while one was leading and asking (BUG-0108).
    if (message.pdu_id() == pubsub_itc_fw::WalFollowRequest::message_pdu_id && engine_routing_.is_engine_connection(connection_id)) {
        handle_wal_follow_request(connection_id, message);
        release_pdu_payload(message);
        return;
    }

    // The leading matching engine's answer to the question a new leader asks on taking the lead.
    if (message.pdu_id() == pubsub_itc_fw_app::EnginePosition::message_pdu_id && engine_routing_.is_engine_connection(connection_id)) {
        handle_engine_position(connection_id, message);
        release_pdu_payload(message);
        return;
    }

    if (message.pdu_id() == pubsub_itc_fw_app::VoidRequest::message_pdu_id && engine_routing_.is_engine_connection(connection_id)) {
        handle_void_request(connection_id, message);
        release_pdu_payload(message);
        return;
    }

    // A matching engine stating which role it holds. Accepted on either ME connection,
    // because which of them the leader is sitting on is exactly what this establishes.
    if (message.pdu_id() == pubsub_itc_fw_app::RoleAnnouncement::message_pdu_id) {
        handle_role_announcement(connection_id, message);
        release_pdu_payload(message);
        return;
    }

    // The first message on an engine's connection for reports, asking which report arrived last.
    if (message.pdu_id() == pubsub_itc_fw_app::ReportsReceivedQuery::message_pdu_id) {
        handle_reports_received_query(connection_id, message);
        release_pdu_payload(message);
        return;
    }

    // The matching engine publishers' requests to follow the WAL.
    if (service == wal_subscriber_inbound_service_) {
        if (message.pdu_id() == pubsub_itc_fw::WalFollowRequest::message_pdu_id) {
            handle_publisher_follow_request(connection_id, message);
        } else if (message.pdu_id() == pubsub_itc_fw::WalHeldReply::message_pdu_id) {
            handle_publisher_held_reply(connection_id, message);
        } else {
            PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Warning, "SequencerThread: unexpected PDU {} on publisher connection {} -- dropping",
                       message.pdu_id(), connection_id.get_value());
        }
        release_pdu_payload(message);
        return;
    }

    // Session bindings from the gateways: which instance and connection a session identity
    // is reachable at right now. They arrive on the order connection because that is the
    // one a gateway already holds, and they are handled before the order/ER split because
    // they are neither.
    if (message.pdu_id() == pubsub_itc_fw_app::SessionBound::message_pdu_id) {
        handle_session_bound(connection_id, message);
        release_pdu_payload(message);
        return;
    }
    if (message.pdu_id() == pubsub_itc_fw_app::SessionsAnnounced::message_pdu_id) {
        handle_sessions_announced(connection_id, message);
        release_pdu_payload(message);
        return;
    }
    if (message.pdu_id() == pubsub_itc_fw_app::SessionUnbound::message_pdu_id) {
        handle_session_unbound(message);
        release_pdu_payload(message);
        return;
    }
    if (message.pdu_id() == pubsub_itc_fw_app::SessionSequenceUpdate::message_pdu_id) {
        handle_session_sequence_update(message);
        release_pdu_payload(message);
        return;
    }
    if (message.pdu_id() == pubsub_itc_fw_app::UndeliveredReportsRequest::message_pdu_id) {
        handle_undelivered_reports_request(message);
        release_pdu_payload(message);
        return;
    }
    if (message.pdu_id() == pubsub_itc_fw_app::MemberBatchTaken::message_pdu_id) {
        handle_member_batch_taken(message);
        release_pdu_payload(message);
        return;
    }
    if (message.pdu_id() == pubsub_itc_fw_app::SessionReplayRequest::message_pdu_id) {
        handle_session_replay_request(connection_id, message);
        release_pdu_payload(message);
        return;
    }

    const bool is_order_pdu = (service == order_inbound_service_);
    const bool is_er_pdu = (service == execution_report_inbound_service_);

    if (is_order_pdu) {
        // Order arrives from the gateway wrapped in a WalRecord envelope: the routing
        // metadata (gateway_session_connection_id, sender_comp_id) rides on the envelope so
        // the DD-derived FIX PDU stays pure. The FIX payload is opaque here -- no field
        // hand-copy. Decode only the envelope, stamp seq_no + wall_time_ns, then
        // persist / replicate / stream / forward the SAME stamped envelope.
        //
        // seq_no is carried in the PDU transport header (third arg to send_pdu); the ME
        // reads it via message.seq_no() and echoes it on the ER reply.
        auto& arena_buffer = decode_arena_buffer();
        pubsub_itc_fw::BumpAllocator arena(arena_buffer.data(), arena_buffer.size());
        arena.reset();
        size_t arena_bytes_needed = 0;
        size_t bytes_consumed = 0;
        pubsub_itc_fw_app::WalRecordView inbound{};
        if (!pubsub_itc_fw_app::decode(inbound, message.payload(), static_cast<size_t>(message.payload_size()), bytes_consumed, arena, arena_bytes_needed)) {
            PUBSUB_LOG_STR(get_logger(), pubsub_itc_fw::FwLogLevel::Error, "SequencerThread: failed to decode order envelope -- dropping");
            release_pdu_payload(message);
            return;
        }

        const int16_t inner_pdu_id = inbound.pdu_id;
        if (inner_pdu_id != static_cast<int16_t>(pubsub_itc_fw_app::PduId::PduIdTag::NewOrderSingle) &&
            inner_pdu_id != static_cast<int16_t>(pubsub_itc_fw_app::PduId::PduIdTag::OrderCancelRequest)) {
            PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Warning, "SequencerThread: unknown order envelope pdu_id {} -- dropping", inner_pdu_id);
            release_pdu_payload(message);
            return;
        }

        // A follower writes its log only from its leader's records, so that the two logs stay
        // identical, and numbers nothing itself. So does an instance that has not yet learnt its role:
        // it may already be receiving its leader's records, and a record it numbered itself would
        // take a place in its log that the leader's record of that number needs (BUG-0147). If it
        // turns out to lead, the gateways send again every command still unanswered when it announces
        // its epoch. It discards the gateway's copy here, before a
        // number is taken: counting these copies in the numbering is what left a newly
        // promoted follower numbering below records its log already held (BUG-0105).
        if (role_ != pubsub_itc_fw_app::Role::leader) {
            PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Debug,
                       "SequencerThread: order envelope on connection {} inner_pdu_id={} -- {}, discarding the gateway's copy; the log is "
                       "written from the leader's records",
                       message.connection_id().get_value(), inner_pdu_id, pubsub_itc_fw_app::to_string(role_));
            release_pdu_payload(message);
            return;
        }

        // Every command is checked against the WAL before it is given a number, whatever path it came by, so that
        // the WAL holds each command at most once (docs/availability/one_check_against_sequencing_twice.md, 3.1). One
        // the WAL already holds is answered from the WAL if it was sent again, and refused if it was not
        // (CommandChecks).
        // The venue accepts members' orders and cancels in pre-open and open only (docs/venue/trading_day_plan.md, section
        // 2). Until the WAL holds a start of day nothing is accepted: the start of day is the first record of the trading
        // day's WAL, and fixes the trading date of every command after it. From the close on, nothing is accepted either,
        // whatever the gateway believed when it passed the command on.
        if (const std::optional<pubsub_itc_fw_app::CommandRefusedReason> refusal = refusal_by_phase(); refusal.has_value()) {
            refuse_by_phase(message.connection_id(), inbound, *refusal);
            release_pdu_payload(message);
            return;
        }

        if (command_checks_.check(message.connection_id(), inbound, std::chrono::steady_clock::now()) == CommandChecks::Outcome::not_sequenced) {
            release_pdu_payload(message);
            return;
        }

        // A new order from a firm that has placed its share today is refused, while every other firm trades on; its cancels
        // are not (docs/availability/the_record_of_commands_never_stops_trading.md, section 5). Checked after the command is
        // checked against the WAL, so that an order sent again is answered rather than refused. Logged at Debug: the firm
        // reaching its share was said at Critical, and a flood of refusals must not flood the log.
        if (inner_pdu_id == static_cast<int16_t>(pubsub_itc_fw_app::PduId::PduIdTag::NewOrderSingle) && firm_shares_.has_value() &&
            inbound.has_sender_comp_id && firm_shares_->at_share(inbound.sender_comp_id)) {
            PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Debug,
                       "SequencerThread: comp_id='{}' ClOrdID={} refused -- its firm has placed its share today", inbound.sender_comp_id, inbound.cl_ord_id);
            report(pubsub_itc_fw_app::FirmShareRefused{inbound.sender_comp_id, inbound.cl_ord_id});
            send_command_refused(message.connection_id(), inbound, pubsub_itc_fw_app::CommandRefusedReason::FirmShareReached, 0);
            release_pdu_payload(message);
            return;
        }

        // Once the record of command identifiers has room left only for a cancel of every order that can be resting, no new
        // order is written, whatever the gateway believed when it passed it on: trading is halted for the rest of the day,
        // and the room is the cancels' (docs/availability/the_record_of_commands_never_stops_trading.md, section 6).
        if (inner_pdu_id == static_cast<int16_t>(pubsub_itc_fw_app::PduId::PduIdTag::NewOrderSingle) && command_record_nearly_full()) {
            PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Debug,
                       "SequencerThread: comp_id='{}' ClOrdID={} refused -- the record of command identifiers is nearly full", inbound.sender_comp_id,
                       inbound.cl_ord_id);
            send_command_refused(message.connection_id(), inbound, pubsub_itc_fw_app::CommandRefusedReason::CommandRecordFull, 0);
            release_pdu_payload(message);
            return;
        }

        const int64_t seq = replicated_wal_->next_seq_no();
        const int64_t wall_time_ns = config_.wall_clock->now_ns();

        // The first checkpoint this process contributes, reusing the sequencing stamp rather
        // than reading the clock again: they describe the same instant, and two readings would
        // differ by the cost of taking them.
        //
        // NewOrderSingle only, which is the population the round-trip histogram measures. A
        // cancel travels the same path and would otherwise be mixed into the same series,
        // leaving a profile whose stages cannot be added up against a round trip drawn from
        // orders alone.
        if (inner_pdu_id == static_cast<int16_t>(pubsub_itc_fw_app::PduId::PduIdTag::NewOrderSingle)) {
            order_path_metrics::observe_checkpoint(order_in_elapsed_histogram_, inbound.has_gateway_ingress_ns, inbound.gateway_ingress_ns, wall_time_ns);
        }

        // Stamp the envelope with the assigned seq_no and sequencing wall time. The
        // inner FIX payload (a BytesView into the inbound slab) stays valid until
        // release_pdu_payload(message) below, after every send has copied it.
        pubsub_itc_fw_app::WalRecord envelope{};
        envelope.seq_no = seq;
        envelope.pdu_id = inner_pdu_id;
        envelope.payload = inbound.payload;
        envelope.wall_time_ns = wall_time_ns;
        envelope.has_leader_epoch = true;
        envelope.leader_epoch = current_epoch();
        envelope.has_gateway_session_connection_id = inbound.has_gateway_session_connection_id;
        envelope.gateway_session_connection_id = inbound.gateway_session_connection_id;
        envelope.has_sender_comp_id = inbound.has_sender_comp_id;
        envelope.sender_comp_id = inbound.sender_comp_id;
        // The session is its comp id AND its gateway protocol, so the protocol and the instance are
        // logged with the order and travel on to the matching engine. Without them the engine files a
        // binary gateway member's order under the default protocol, and its reports name the wrong
        // session -- which matters wherever a report is routed by the identity it carries, such as the
        // reports a new leader forwards after a change of leader.
        envelope.has_origin_gateway_id = inbound.has_origin_gateway_id;
        envelope.origin_gateway_id = inbound.origin_gateway_id;
        envelope.has_gateway_instance_id = inbound.has_gateway_instance_id;
        envelope.gateway_instance_id = inbound.gateway_instance_id;
        // Logged so that the record of identifiers can be rebuilt from the log, and kept up to date by
        // a follower, without decoding the command itself.
        envelope.has_cl_ord_id = inbound.has_cl_ord_id;
        envelope.cl_ord_id = inbound.cl_ord_id;
        // On a cancel, the order it cancels, so that the record can be rebuilt with the same entries the leader gave it:
        // a cancel has an entry only if its order has one and no cancel yet
        // (docs/availability/the_record_of_commands_never_stops_trading.md, section 3.2).
        envelope.has_orig_cl_ord_id = inbound.has_orig_cl_ord_id;
        envelope.orig_cl_ord_id = inbound.orig_cl_ord_id;
        envelope.has_trading_date = true;
        envelope.trading_date = trading_date_to_write();
        stamp_reports_forwarded_through(envelope);

        // The time the gateway read this order off the client connection travels on to the
        // matching engine as well as being remembered above. The sequencer does not need it
        // there -- it keeps its own copy for the report coming back -- but the matching
        // engine cannot time its own part of the journey without it, because every timing on
        // the path is counted from this one moment. See OrderPathMetrics.hpp.
        envelope.has_gateway_ingress_ns = inbound.has_gateway_ingress_ns;
        envelope.gateway_ingress_ns = inbound.gateway_ingress_ns;

        // WAL commit: the leader appends from the direct gateway PDU. Every other instance has
        // already returned above.
        append_envelope_to_wal(envelope);
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Debug,
                   "SequencerThread: order envelope on connection {} inner_pdu_id={} seq={} -- WAL append ok (wal_size={}) role={}",
                   message.connection_id().get_value(), inner_pdu_id, seq, replicated_wal_->wal().record_count(), pubsub_itc_fw_app::to_string(role_));

        // The session that placed this command travels with it to the matching engine, which names that session on
        // every report it sends of the command, so the report can be routed home without anything being kept here.
        // What travels is the session's identity, not the connection it arrived on: by the time a report is ready
        // the session may be on a different socket or a different gateway instance; see
        // docs/availability/gateway_ha.md.
        if (!inbound.has_sender_comp_id || inbound.sender_comp_id.empty()) {
            if (inbound.has_gateway_session_connection_id) {
                // An order with a connection but no comp id cannot be routed home: the address
                // it arrived on is not an identity, and there is nothing else to file it under.
                // Warned rather than passed over, because it means a gateway stopped stamping
                // the comp id and every report for that order will be dropped later, far from
                // the cause.
                PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Warning,
                           "SequencerThread: order seq={} arrived with a session connection but no sender_comp_id -- "
                           "its execution reports cannot be routed to any session",
                           seq);
            }
        }

        // The order goes to the matching engine once its record is committed: once the follower has
        // acknowledged it, with a follower connected and keeping up, so that the engine never acts on an
        // order the follower does not hold (docs/availability/change_of_sequencer_leader.md, part 4.2); or,
        // with no follower keeping up, once a voter has confirmed that the follower may not lead (rule 11,
        // docs/availability/a_follower_behind_does_not_lead.md); or at once with HA off. It goes only to an
        // engine that leads, and while none does it stays held, so that no engine applies it before the
        // engine that leads is sent it (docs/availability/voided_commands.md, section 5.1). It never goes
        // ahead of an order already waiting. Until then it waits, in the storage for held orders, or in
        // the log once that is full; if the storage is full of orders the follower has not acknowledged,
        // the follower is too far behind and the leader runs as if alone.
        if (orders_.held_orders_wait_on_the_follower()) {
            replicated_wal_->follower_too_far_behind("its storage for orders waiting on the follower is full", std::chrono::steady_clock::now());
        }

        orders_.hold(envelope, message.slab_id(), message.payload());
        release_held_orders_through(replicated_wal_->committed_through());
        note_whether_an_engine_takes_orders();
        presence_.order_held();
        // The halt for a record nearly full, when this command made it due: written only now that the command is held for
        // the matching engine, so that the engine is sent the command before the halt that follows it in the WAL.
        if (command_record_halt_due_) {
            write_command_record_halt();
        }
        return; // The payload is released when the held order is sent on, or at once if it waits in the log.
    }
    if (is_er_pdu) {
        if (!replicated_wal_.has_value()) {
            // Replay mode: the matching engine's reports to the replayed orders are not recorded, because
            // replay writes nothing to the WAL it reads.
            release_pdu_payload(message);
            return;
        }
        if (!reports_from_engines_.taken_from(connection_id)) {
            // On a connection the engine has replaced: it sends the report again on the new one.
            release_pdu_payload(message);
            return;
        }
        if (role_ != pubsub_itc_fw_app::Role::leader) {
            // Kept in case this instance takes the lead before the leader has forwarded it.
            keep_report_from_engine(message);
            release_pdu_payload(message);
            return;
        }
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Debug, "SequencerThread: ER PDU on connection {} pdu_id={} seq={} -- forwarding to gateway",
                   message.connection_id().get_value(), message.pdu_id(), message.seq_no());
        if (config_.test_events.read_reports_slowly_us > 0) {
            // A test setting that makes this instance read reports more slowly than an engine catching up sends them.
            const auto until = std::chrono::steady_clock::now() + std::chrono::microseconds{config_.test_events.read_reports_slowly_us};
            while (std::chrono::steady_clock::now() < until) {}
        }
        // Kept in its slab chunk if it must wait for a record to be committed, and then released once it is sent.
        if (!forward_report_from_engine(message.payload(), static_cast<size_t>(message.payload_size()), message.seq_no(), ReportSource::matching_engine,
                                        ReportChunk{message.slab_id(), message.payload()})) {
            release_pdu_payload(message);
        }
        write_next_session_cancels();
    } else {
        // Unknown source -- log and discard.
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Warning, "SequencerThread: PDU on unexpected connection {} ({}) -- dropping",
                   message.connection_id().get_value(), service);
        release_pdu_payload(message);
    }
}

bool SequencerThread::forward_report_from_engine(const uint8_t* bytes, size_t size, int64_t execution_report_seq_no, ReportSource source,
                                                 std::optional<ReportChunk> chunk) {

    // Which gateway this ER belongs to is not known until the envelope has been
    // decoded and the routing map consulted, so the "is that gateway connected?"
    // check happens at the point of sending rather than here.

    auto& arena_buffer = decode_arena_buffer();
    pubsub_itc_fw::BumpAllocator arena(arena_buffer.data(), arena_buffer.size());
    arena.reset();
    size_t arena_bytes_needed = 0;
    size_t bytes_consumed = 0;
    // The ER arrives wrapped in a WalRecord envelope from the ME. Unwrap it; the
    // inner ER is decoded only to read ord_status (for routing-map eviction) -- its
    // payload is forwarded opaque.
    pubsub_itc_fw_app::WalRecordView inbound{};
    if (!pubsub_itc_fw_app::decode(inbound, bytes, size, bytes_consumed, arena, arena_bytes_needed)) {
        PUBSUB_LOG_STR(get_logger(), pubsub_itc_fw::FwLogLevel::Error, "SequencerThread: failed to decode ER envelope -- dropping");
        return false;
    }
    if (inbound.pdu_id != static_cast<int16_t>(pubsub_itc_fw_app::PduId::PduIdTag::ExecutionReport)) {
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Warning, "SequencerThread: ER envelope carries unexpected pdu_id {} -- dropping", inbound.pdu_id);
        return false;
    }
    pubsub_itc_fw_app::ExecutionReportView view{};
    if (!pubsub_itc_fw_app::decode(view, inbound.payload.data, inbound.payload.size, bytes_consumed, arena, arena_bytes_needed)) {
        PUBSUB_LOG_STR(get_logger(), pubsub_itc_fw::FwLogLevel::Error, "SequencerThread: failed to decode ExecutionReport -- dropping");
        return false;
    }

    // The report that acknowledges a new order is the only one the order-path checkpoints
    // record, matching the population the gateway's round-trip histogram measures. Every
    // report for an order carries the same ingress stamp, so a Canceled report would be
    // recorded as though the path had taken as long as the order rested on the book --
    // which would swamp the distribution rather than merely widen it.
    //
    // ord_status is already decoded here for the routing map, so the restriction costs
    // nothing beyond the comparison.
    //
    // A kept report is not measured at all: it waited in the store for a change of leader, which
    // has nothing to do with how long the path takes.
    const bool is_new_order_ack = (source == ReportSource::matching_engine) && (view.ord_status == pubsub_itc_fw_app::OrdStatus::New);

    // Where the report stands in the engine's reports, when the engine says.
    std::optional<EngineReportPosition> position;
    if (inbound.has_report_engine_epoch && inbound.has_report_number) {
        position = EngineReportPosition{inbound.report_engine_epoch, inbound.report_number};
    }
    if (source == ReportSource::matching_engine) {
        reports_from_engines_.received(position);
    }

    // Whether the member may already hold this report. The matching engine says so of a report it
    // repeats. A kept report may have been forwarded by the leader before it died, and nothing here
    // can tell whether it was, so it is always marked. See R-0122.
    const bool possible_repeat = inbound.poss_resend || (source == ReportSource::kept_while_not_leading);

    // The report has arrived from the matching engine. Against the matching engine's own
    // er_out this gives the hop between the two processes; against er_out below it gives
    // what this component costs the report, which includes sequencing it into the log and
    // any wait for the follower to acknowledge it.
    if (is_new_order_ack) {
        order_path_metrics::observe_checkpoint(execution_report_in_elapsed_histogram_, inbound.has_gateway_ingress_ns, inbound.gateway_ingress_ns,
                                               config_.wall_clock->now_ns());
    }

    // The session this report belongs to, and then -- separately -- where that session can be reached. Every report
    // the matching engine sends names the session whose command it answers, which the engine took from the command
    // itself, and carries the time that session's gateway read the command, so that the gateway can measure its round
    // trip. Nothing about the order is kept here: an identity outlives connections, and the address is resolved at the
    // last possible moment, so a member that reconnected while the report was in flight still receives it. A report
    // that may repeat one already sent carries no read time on to the gateway: it may be sent long after the command
    // was read, after a change of leader, and its round trip would measure that rather than the venue.
    fix_common::SessionIdentity routing_identity{};
    bool has_routing_connection = false;
    int32_t routing_connection_id = 0;
    int16_t routing_gateway_id = gateway_ids::default_when_absent;
    int16_t routing_gateway_instance = gateway_ids::first_instance;
    const bool has_routing_ingress_ns = inbound.has_gateway_ingress_ns && !possible_repeat;
    const int64_t routing_ingress_ns = has_routing_ingress_ns ? inbound.gateway_ingress_ns : 0;
    {
        if (inbound.has_sender_comp_id && !inbound.sender_comp_id.empty()) {
            routing_identity = fix_common::SessionIdentity::make(inbound.sender_comp_id,
                                                                 inbound.has_origin_gateway_id ? inbound.origin_gateway_id : gateway_ids::default_when_absent);
        } else {
            PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info,
                       "SequencerThread: ER seq_no={} carries no comp id on its envelope -- forwarding unaddressed", execution_report_seq_no);
        }

        // Now the address, resolved from the identity rather than remembered with it.
        if (!routing_identity.empty()) {
            const fix_common::SessionDestination* destination = sessions_.destination(routing_identity);
            if (destination != nullptr) {
                has_routing_connection = true;
                routing_connection_id = destination->connection_id;
                routing_gateway_id = routing_identity.protocol;
                routing_gateway_instance = destination->instance;
            } else {
                // The session is not connected anywhere, so the report has nowhere to go. It is
                // counted as dropped where it would have been sent, below, or when ReportForwarding
                // sends it after its record is committed; by then the session may be connected again.
            }
        }
    }

    // Sequence the ER into the WAL and deliver it the same three ways an order is
    // (append, replicate to the peer follower, stream to external subscribers) so
    // the MEP -- an external WAL subscriber -- publishes it on the execution_reports
    // topic. Each ER gets its OWN seq_no (an order can emit several ERs -- New, Fill,
    // Canceled -- so they cannot share the order's seq). The stored/replicated/streamed
    // record is the WalRecord-wrapped ER; the routing connection_id id rides on the envelope
    // (the MEP unwraps and publishes only the inner DD-derived ER). NOTE: an ER driven by a
    // sequenced order is forwarded to the gateway gated on the *order's* WalAck, not on
    // this ER record's own -- so at a failover instant a just-forwarded ER may be
    // missing from the new leader's WAL (an execution_reports-topic gap at the seam).
    // Full two-tier commit of ordinary ERs is still a follow-up; ERs with no
    // originating order sequence already gate on their own record, see below.
    const int64_t execution_report_wal_seq = replicated_wal().next_seq_no();
    const int64_t execution_report_wall_time_ns = config_.wall_clock->now_ns();

    pubsub_itc_fw_app::WalRecord envelope{};
    envelope.seq_no = execution_report_wal_seq;
    envelope.pdu_id = inbound.pdu_id;
    envelope.payload = inbound.payload;
    envelope.wall_time_ns = execution_report_wall_time_ns;
    envelope.has_leader_epoch = true;
    envelope.leader_epoch = current_epoch();
    envelope.has_gateway_session_connection_id = has_routing_connection;
    envelope.gateway_session_connection_id = routing_connection_id;
    // The member's protocol is part of whose report it is, with the comp id below, so it is written whenever the member
    // is known, connected or not. A WAL reader looking for a session's reports matches both; written only while the
    // session was connected, the reports produced while a binary member was away would be read back as a FIX member's,
    // and never sent to it when it logs on again (BUG-0391).
    envelope.has_origin_gateway_id = !routing_identity.empty();
    envelope.origin_gateway_id = routing_identity.empty() ? routing_gateway_id : routing_identity.protocol;
    envelope.has_gateway_instance_id = has_routing_connection;
    envelope.gateway_instance_id = routing_gateway_instance;
    envelope.has_gateway_ingress_ns = has_routing_ingress_ns;
    envelope.gateway_ingress_ns = routing_ingress_ns;
    // The identity travels with the report as well as the address, and outlasts it: the
    // address is only true while the session stays where it is, whereas this says whose
    // report it was. That is what a WAL reader, a topic subscriber, or a replay after a
    // reconnect has to key on -- the connection ids in an old record name sockets that
    // are long gone. The string_view points into routing_identity, which outlives every
    // use of this envelope below.
    envelope.has_sender_comp_id = !routing_identity.empty();
    envelope.sender_comp_id = routing_identity.comp_id_view();
    // The ClOrdID of the command the report answers, so that a gateway can tell which command it
    // holds unanswered is now answered without decoding the report itself, which the binary gateway
    // relays as it arrives (docs/availability/commands_during_a_change_of_leader.md, section 3.1).
    envelope.has_cl_ord_id = view.has_cl_ord_id;
    envelope.cl_ord_id = view.cl_ord_id;
    // Whether the member may already hold the report, worked out above. The gateway writes it
    // as PossResend. See R-0122.
    envelope.poss_resend = possible_repeat;
    envelope.has_report_engine_epoch = position.has_value();
    envelope.report_engine_epoch = position.has_value() ? position->epoch : 0;
    envelope.has_report_number = position.has_value();
    envelope.report_number = position.has_value() ? position->number : 0;
    // The command the report answers, which its transport header carried; zero for a report that answers no member's
    // command.
    envelope.has_answers_seq_no = execution_report_seq_no > 0;
    envelope.answers_seq_no = execution_report_seq_no;
    // The command the engine was applying when it produced the report, which every report has. A matching engine
    // following the WAL compares its reports with these under it (docs/bug_list.md, BUG-0263).
    envelope.produced_by_seq_no = inbound.produced_by_seq_no;
    if (order_takes_another_cancel_after(view, execution_report_seq_no, routing_identity)) {
        envelope.order_takes_another_cancel = true;
        envelope.has_session_protocol = true;
        envelope.session_protocol = routing_identity.protocol;
        envelope.has_orig_cl_ord_id = true;
        envelope.orig_cl_ord_id = view.orig_cl_ord_id;
    }
    stamp_reports_forwarded_through(envelope);

    append_envelope_to_wal(envelope);

    // Which record must be committed before this report goes to the gateway.
    //
    // Ordinarily it is the order's record: a member is not told its order executed until the follower holds the order.
    //
    // Two kinds of report cannot wait for the record of the order they answer.
    //
    // The first kind answers no member's order. A CancelBook command is written into the WAL by the sequencer itself,
    // not placed by a member. When the matching engine applies it, it cancels every order on the book and sends a
    // report of each cancel. Those reports carry seq_no 0, because the command that caused them was not a member's
    // order, so there is no order's record for them to wait for.
    //
    // The second kind repeats a report that may already have been sent, as every report produced during a catch-up
    // does. Such a report names an order whose record was committed long ago, so waiting for that record would not
    // make it wait at all.
    //
    // Both kinds wait instead for the report's own record in the WAL, which belongs to that report alone. The member
    // is therefore told of the report only once the follower holds the record of the report itself.
    const bool gate_on_own_record = (execution_report_seq_no == 0) || possible_repeat;
    const int64_t gate_seq_no = gate_on_own_record ? execution_report_wal_seq : execution_report_seq_no;

    // The report as it would wait, for the follower or for its session to be announced. Kept in the chunk it arrived in
    // when @p keep_chunk and the caller named the chunk; a copy otherwise.
    auto as_pending = [&](bool keep_chunk) {
        ReportForwarding::Pending pending{};
        pending.pdu_id = inbound.pdu_id;
        pending.seq_no = execution_report_seq_no;
        if (keep_chunk && chunk.has_value()) {
            pending.keep_in_chunk(chunk->slab, chunk->base, inbound.payload.data, inbound.payload.size);
        } else {
            pending.own_copy_of(inbound.payload.data, inbound.payload.size);
        }
        if (view.has_cl_ord_id) {
            pending.set_cl_ord_id(view.cl_ord_id);
        }
        pending.identity = routing_identity;
        pending.has_gateway_ingress_ns = has_routing_ingress_ns;
        pending.gateway_ingress_ns = routing_ingress_ns;
        pending.poss_resend = possible_repeat;
        pending.is_new_order_ack = is_new_order_ack;
        pending.position = position;
        pending.log_seq_no = execution_report_wal_seq;
        return pending;
    };
    // Sent now, unless its session is connected nowhere: then it is held until the session is announced, or else sent to
    // no gateway. It is in the WAL, from which a member that logs on again is sent it. No gateway needs it to count the
    // member's command answered: a gateway forgets a member's unanswered commands itself when the session ends for good,
    // and a command sent again to a new leader is not sequenced twice (principle V7). The same is done when the report
    // waited for its record to be committed (ReportForwarding::deliver), so both paths, and both gateways, are alike
    // (docs/bug_list.md, BUG-0288).
    auto send_now = [&]() {
        reports_.note_sending(execution_report_wal_seq);
        if (!has_routing_connection && !routing_identity.empty()) {
            if (reports_.hold_for_unannounced_session(as_pending(false))) {
                return;
            }
            sessions_.report_dropped_unbound(routing_identity, execution_report_seq_no);
            return;
        }
        // A member that is behind is sent its reports from the WAL and nothing live. Asked first without making the copy a
        // held report needs, which allocates: this runs for every report.
        if (reports_.sent_from_the_wal(routing_identity)) {
            reports_.pass_over_or_hold(as_pending(false));
            return;
        }
        reports_.send_to_gateway(routing_gateway_id, routing_gateway_instance, execution_report_seq_no, envelope, is_new_order_ack, position);
        sessions_.report_forwarded(routing_identity);
    };

    // A member is sent its reports in the order the WAL holds them, across its orders as well as within each
    // (docs/bug_list.md, BUG-0292). With no follower keeping up, nothing is held back (BUG-0285; V11 of
    // docs/design_principles.md): whatever still waits from before goes first, in order, and this report at once after
    // it. Otherwise a report goes at once only when its record is committed and no earlier report still waits for its
    // own; else it waits behind them.
    if (!replicated_wal().waits_for_follower()) {
        reports_.deliver_committed_through(std::numeric_limits<int64_t>::max());
        send_now();
    } else if (gate_seq_no <= replicated_wal().committed_through() && reports_.waiting() == 0) {
        send_now();
    } else {
        // WalAck not yet received; buffer the inner (unwrapped) ER until it arrives.
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Debug, "SequencerThread: ER seq={} buffered -- awaiting WalAck seq={} from follower",
                   execution_report_seq_no, gate_seq_no);
        reports_.wait_for_commit(gate_seq_no, as_pending(true));
        reports_.report_seen(position);
        update_report_reading();
        return chunk.has_value();
    }

    // Handled, whether forwarded, waiting, or dropped: reports_forwarded_through() accounts for the
    // ones still waiting.
    reports_.report_seen(position);
    return false;
}

void SequencerThread::update_report_reading() {
    const size_t reserve = static_cast<size_t>(report_messages_waiting_limit) * report_connections_.size();
    const bool pause = role_ == pubsub_itc_fw_app::Role::leader && reports_.waiting_places_left() <= reserve;
    if (pause == report_reading_paused_) {
        return;
    }
    report_reading_paused_ = pause;
    for (const pubsub_itc_fw::ConnectionID& connection : report_connections_) {
        if (pause) {
            pause_reading(connection);
        } else {
            resume_reading(connection);
        }
    }
    PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Warning,
               "SequencerThread: {} reading the matching engines' reports -- {} report(s) wait for their record to be committed, with {} place(s) left",
               pause ? "pausing" : "resuming", reports_.waiting(), reports_.waiting_places_left());
}

void SequencerThread::keep_report_from_engine(const pubsub_itc_fw::EventMessage& message) {
    // Where the report stands in the engine's reports, so that it can be discarded once the leader has said it forwarded
    // it.
    std::optional<EngineReportPosition> position;
    auto& arena_buffer = decode_arena_buffer();
    pubsub_itc_fw::BumpAllocator arena(arena_buffer.data(), arena_buffer.size());
    size_t arena_bytes_needed = 0;
    size_t bytes_consumed = 0;
    pubsub_itc_fw_app::WalRecordView view{};
    if (pubsub_itc_fw_app::decode(view, message.payload(), static_cast<size_t>(message.payload_size()), bytes_consumed, arena, arena_bytes_needed) &&
        view.has_report_engine_epoch && view.has_report_number) {
        position = EngineReportPosition{view.report_engine_epoch, view.report_number};
    }
    reports_from_engines_.received(position);
    kept_reports_.keep(message.seq_no(), message.payload(), static_cast<size_t>(message.payload_size()), position, std::chrono::steady_clock::now());
}

void SequencerThread::KeptReportLinks::forward_kept_report(int64_t execution_report_seq_no, const uint8_t* bytes, size_t size) {
    // Kept in the kept-report store, not in a slab chunk, so a report that must wait is copied.
    static_cast<void>(owner_.forward_report_from_engine(bytes, size, execution_report_seq_no, ReportSource::kept_while_not_leading));
}

void SequencerThread::KeptReportLinks::kept_reports_lost(int64_t total) {
    owner_.kept_reports_lost_gauge_.set(static_cast<double>(total));
}

void SequencerThread::KeptReportLinks::kept_reports_forwarded(int64_t discarded_as_forwarded, int64_t count, int64_t bytes) {
    owner_.report(pubsub_itc_fw_app::KeptReportsForwarded{discarded_as_forwarded, count, bytes});
}

void SequencerThread::check_wal_disk_room(const pubsub_itc_fw::Wal& wal) {
    // The WAL is never trimmed, so its disk must hold the whole day's (docs/bug_list.md, BUG-0048). Each instance judges
    // its own disk: the follower keeps a copy of every record as the leader does.
    const pubsub_itc_fw::LoggedCommandIdentifiers* record =
        pubsub_itc_fw::required_value(replicated_wal_, "SequencerThread::check_wal_disk_room: the replicated WAL").record_of_commands();
    if (record == nullptr) {
        return; // not built yet, so there is no count of commands to judge by
    }
    struct statvfs disk {};
    if (::statvfs(wal.directory().c_str(), &disk) != 0) {
        return; // the directory is the WAL's own, which is open; a disk that cannot be asked is judged at the next check
    }
    const pubsub_itc_fw::WalPosition reached = wal.write_position();
    const auto wal_bytes = static_cast<int64_t>(reached.segment * config_.wal_segment_size + reached.offset);
    const auto free_bytes = static_cast<int64_t>(disk.f_bavail * disk.f_frsize);
    WalDiskRoom::DayFigures figures;
    figures.free_bytes = free_bytes;
    figures.wal_bytes = wal_bytes;
    figures.commands_recorded = static_cast<int64_t>(record->size());
    figures.command_capacity = static_cast<int64_t>(record->capacity());
    const WalDiskRoom::Judgement judgement = WalDiskRoom::judge(figures);
    wal_bytes_gauge_.set(static_cast<double>(wal_bytes));
    wal_disk_free_bytes_gauge_.set(static_cast<double>(free_bytes));
    if (judgement.room != WalDiskRoom::Room::not_judged) {
        // Until enough commands are recorded to judge by, the figure worked out at start-up stands.
        wal_disk_needed_bytes_gauge_.set(static_cast<double>(judgement.bytes_needed));
    }
    if (!wal_disk_room_.changed_to(judgement.room)) {
        return;
    }
    constexpr double bytes_in_a_megabyte = 1024.0 * 1024.0;
    if (judgement.room == WalDiskRoom::Room::short_of_room) {
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Warning,
                   "SequencerThread: the disk holding the WAL at {} has {:.0f} MB free, and the rest of the trading day needs about {:.0f} MB: the "
                   "record of command identifiers can take {} more command(s) today, and each command so far has added about {} bytes to the WAL. "
                   "The WAL is never trimmed, so the disk will fill before the day ends unless room is made",
                   wal.directory(), static_cast<double>(free_bytes) / bytes_in_a_megabyte, static_cast<double>(judgement.bytes_needed) / bytes_in_a_megabyte,
                   record->capacity() - record->size(), judgement.bytes_for_each_command);
        return;
    }
    PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info,
               "SequencerThread: the disk holding the WAL at {} again has room for the rest of the trading day: {:.0f} MB free, about {:.0f} MB needed",
               wal.directory(), static_cast<double>(free_bytes) / bytes_in_a_megabyte, static_cast<double>(judgement.bytes_needed) / bytes_in_a_megabyte);
}

void SequencerThread::check_wal_disk_room_at_start_up(const pubsub_itc_fw::Wal& wal) {
    struct statvfs disk {};
    if (::statvfs(wal.directory().c_str(), &disk) != 0) {
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Warning,
                   "SequencerThread: could not ask how much space is free on the disk holding the WAL at {}, so whether it has room for the trading day "
                   "is not known: {}",
                   wal.directory(), std::error_code(errno, std::generic_category()).message());
        return;
    }
    const pubsub_itc_fw::WalPosition reached = wal.write_position();
    const auto wal_bytes = static_cast<int64_t>(reached.segment * config_.wal_segment_size + reached.offset);
    const auto free_bytes = static_cast<int64_t>(disk.f_bavail * disk.f_frsize);
    WalDiskRoom::StartUpFigures figures;
    figures.free_bytes = free_bytes;
    figures.wal_bytes = wal_bytes;
    figures.command_capacity = static_cast<int64_t>(config_.record_entries());
    figures.bytes_for_each_command = config_.wal_bytes_for_each_command;
    const WalDiskRoom::Judgement judgement = WalDiskRoom::judge_at_start_up(figures);
    wal_bytes_gauge_.set(static_cast<double>(wal_bytes));
    wal_disk_free_bytes_gauge_.set(static_cast<double>(free_bytes));
    wal_disk_needed_bytes_gauge_.set(static_cast<double>(judgement.bytes_needed));
    constexpr double bytes_in_a_megabyte = 1024.0 * 1024.0;
    if (judgement.room == WalDiskRoom::Room::short_of_room) {
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Warning,
                   "SequencerThread: the disk holding the WAL at {} has {:.0f} MB free, and the busiest trading day configured needs about {:.0f} MB more: "
                   "{} command(s), twice commands.most_new_orders_in_a_day, at wal.bytes_for_each_command, {} bytes, less the {:.0f} MB the WAL holds "
                   "already. Starting anyway; the WAL is never trimmed, so on a day that busy the disk fills before the day ends",
                   wal.directory(), static_cast<double>(free_bytes) / bytes_in_a_megabyte, static_cast<double>(judgement.bytes_needed) / bytes_in_a_megabyte,
                   figures.command_capacity, config_.wal_bytes_for_each_command, static_cast<double>(wal_bytes) / bytes_in_a_megabyte);
        return;
    }
    PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info,
               "SequencerThread: the disk holding the WAL at {} has room for the busiest trading day configured: {:.0f} MB free, about {:.0f} MB needed",
               wal.directory(), static_cast<double>(free_bytes) / bytes_in_a_megabyte, static_cast<double>(judgement.bytes_needed) / bytes_in_a_megabyte);
}

void SequencerThread::on_timer_event(pubsub_itc_fw::TimerID id) {
    if (id == wal_check_timer_id_) {
        // Published on a timer rather than per append: it changes at most once per segment, which is seconds apart, so
        // there is nothing to gain from the order path.
        if (!replicated_wal_.has_value()) {
            return;
        }
        const pubsub_itc_fw::Wal& wal = replicated_wal_->wal();
        wal_segments_filled_inline_gauge_.set(static_cast<double>(wal.segments_filled_inline()));
        if (const pubsub_itc_fw::LoggedCommandIdentifiers* record = replicated_wal_->record_of_commands(); record != nullptr) {
            command_record_entries_gauge_.set(static_cast<double>(record->size()));
        }
        // A halt made due by a record other than a member's command, such as the first this instance wrote on taking the
        // lead with the record already nearly full, is written here, between commands.
        if (command_record_halt_due_) {
            write_command_record_halt();
        }

        check_wal_disk_room(wal);
        return;
    }

    if (id == lease_tick_timer_id_) {
        replicated_wal().on_lease_tick(std::chrono::steady_clock::now());
        return;
    }

    if (id == engine_judgement_timer_id_) {
        send_statement_about_engine();
        ask_barred_engines();
        judge_leading_engine();
        judge_following_engine();
        return;
    }

    if (id == engine_absence_timer_id_) {
        check_engine_absence();
        carry_out_due_session_cancels();
        write_next_session_cancels(); // for a leader that took the lead when the last report of a command was already in its WAL
        carry_out_due_phase_change();
        report_gateway_outages();
        return;
    }

    if (id == acknowledgement_watch_timer_id_) {
        const auto now = std::chrono::steady_clock::now();
        replicated_wal().on_acknowledgement_watch(now);
        orders_.tick(now);
        if (role_ != pubsub_itc_fw_app::Role::leader) {
            kept_reports_.tick(now);
        }
        replicated_wal().take_record_of_commands_if_built();
        command_checks_.tick(now);
        return;
    }
}

void SequencerThread::on_itc_message(const pubsub_itc_fw::EventMessage& message) {
    // The only messages between threads this thread receives are the reading thread's reports. The last
    // order released is published first, so that a matching engine is handed over only if the position
    // the reading thread reached is the limit as it is now, never as it was.
    publish_released_position();
    if (serving_.on_inter_thread_message(message)) {
        return;
    }
    PUBSUB_LOG_STR(get_logger(), pubsub_itc_fw::FwLogLevel::Warning,
                   "SequencerThread: an inter-thread message that is not a report from the reading thread -- ignored");
}

// Following the WAL (docs/availability/following_the_wal.md)

void SequencerThread::ServingLinks::send_to_reading_thread(std::unique_ptr<pubsub_itc_fw::WalReadingCommand> command) {
    owner_.post_message(wal_reading_thread_id, pubsub_itc_fw::carry(owner_.get_thread_id(), std::move(command)));
}

void SequencerThread::ServingLinks::send_declined(const pubsub_itc_fw::ConnectionID& to, const pubsub_itc_fw::WalFollowDeclined& declined) {
    owner_.send_pdu(to, pubsub_itc_fw::WalFollowDeclined::message_pdu_id, 0, declined);
}

void SequencerThread::ServingLinks::send_caught_up(const pubsub_itc_fw::ConnectionID& to, const pubsub_itc_fw::WalFollowCaughtUp& caught_up) {
    owner_.send_pdu(to, pubsub_itc_fw::WalFollowCaughtUp::message_pdu_id, 0, caught_up);
}

void SequencerThread::ServingLinks::send_leader_changed(const pubsub_itc_fw::ConnectionID& to, const pubsub_itc_fw::WalLeaderChanged& changed) {
    owner_.send_pdu(to, pubsub_itc_fw::WalLeaderChanged::message_pdu_id, 0, changed);
}

pubsub_itc_fw::ConnectionID SequencerThread::ServingLinks::peer_connection() const {
    return owner_.peer_active_connection();
}

bool SequencerThread::ServingLinks::is_publisher_connection(const pubsub_itc_fw::ConnectionID& connection) const {
    return owner_.is_publisher_connection(connection);
}

int64_t SequencerThread::ServingLinks::first_seq_no_held() const {
    return owner_.replicated_wal().wal().first_seq_no();
}

void SequencerThread::ServingLinks::publish_released_position() {
    owner_.publish_released_position();
}

void SequencerThread::ServingLinks::pause_for_hand_over() {
    owner_.orders_.pause_for_hand_over();
}

void SequencerThread::ServingLinks::end_pause_for_hand_over() {
    owner_.orders_.end_pause_for_hand_over();
}

void SequencerThread::ServingLinks::peer_caught_up(int64_t through) {
    if (owner_.replicated_wal_.has_value()) {
        owner_.replicated_wal_->on_peer_caught_up(through, std::chrono::steady_clock::now());
    }
}

void SequencerThread::ServingLinks::peer_catch_up_stopped() {
    if (owner_.replicated_wal_.has_value()) {
        owner_.replicated_wal_->on_peer_catch_up_stopped(std::chrono::steady_clock::now());
    }
}

void SequencerThread::ServingLinks::engine_catch_up_progress(const pubsub_itc_fw::ConnectionID& connection, int64_t sent_through) {
    owner_.presence_.catch_up_progress(connection, RecoveryLimitRule::CatchUpProgress{sent_through, owner_.orders_.released_through()});
}

void SequencerThread::ServingLinks::engine_catch_up_ended(const pubsub_itc_fw::ConnectionID& connection) {
    owner_.presence_.catch_up_ended(connection);
}

void SequencerThread::ServingLinks::engine_handed_over(const pubsub_itc_fw::ConnectionID& connection, int64_t through, int64_t records_sent,
                                                       bool answers_catch_up_request) {
    owner_.report(pubsub_itc_fw_app::EngineHandedOver{connection.get_value(), through, records_sent, answers_catch_up_request});
}

void SequencerThread::ServingLinks::engine_caught_up_to_lead(const pubsub_itc_fw::ConnectionID& connection) {
    owner_.engine_routing_.caught_up_to_lead(connection);
    // The orders held while it was caught up go to it now, live (docs/availability/voided_commands.md, section 5.1).
    owner_.engine_routing_changed();
}

void SequencerThread::ServingLinks::set_damaged_record_gauge(int64_t seq_no) {
    owner_.damaged_record_gauge_.set(static_cast<double>(seq_no));
}

void SequencerThread::ServingLinks::record_cannot_be_served(int64_t seq_no, bool said_as_error) {
    if (owner_.test_events_.has_value()) {
        owner_.test_events_->send_event(pubsub_itc_fw_app::RecordCannotBeServed::message_pdu_id,
                                        pubsub_itc_fw_app::RecordCannotBeServed{seq_no, said_as_error});
    }
}

// Leader-follower state machine helpers

pubsub_itc_fw::ConnectionID SequencerThread::peer_active_connection() const {
    if (peer_connection_id_.is_valid()) {
        return peer_connection_id_;
    }
    return peer_inbound_connection_id_;
}

void SequencerThread::on_role_changed(pubsub_itc_fw_app::Role new_role, int32_t epoch) {
    if (new_role == role_) {
        return;
    }

    const auto transition_level = (role_ == pubsub_itc_fw_app::Role::unknown) ? pubsub_itc_fw::FwLogLevel::Info : pubsub_itc_fw::FwLogLevel::Warning;
    PUBSUB_LOG(get_logger(), transition_level, "SequencerThread: role transition {} -> {} (epoch={})", pubsub_itc_fw_app::to_string(role_),
               pubsub_itc_fw_app::to_string(new_role), epoch);

    const bool stops_leading = role_ == pubsub_itc_fw_app::Role::leader;
    role_ = new_role;
    role_epoch_ = epoch;
    for (const pubsub_itc_fw::ConnectionID& connection : report_connections_) {
        announce_role_to_engine(connection);
    }

    // Only the leader serves followers. Every one being served stops, with the reading thread's
    // confirmation, so that a WAL about to be cut back is not being read; each asks again of whichever
    // instance leads next.
    if (stops_leading) {
        serving_.stopped_leading();
        stop_answering_everyone();
    }
    // Reports held for sessions not yet announced are the new leader's to send: it forwards what it kept while following.
    if (stops_leading) {
        reports_.stopped_leading();
        gateway_outage_.stopped_leading();
    }
    if (new_role == pubsub_itc_fw_app::Role::leader) {
        gateway_outage_.started_leading(std::chrono::steady_clock::now());
    }
    // Reading the engines' reports is paused only while leading: a follower keeps every report it is sent.
    update_report_reading();

    if (new_role == pubsub_itc_fw_app::Role::leader) {
        // This instance's WAL is the venue's record from now on, and a leader never discards its own records, so the
        // gateways are told the venue state it holds; they are told below, with whether orders are accepted.
        venue_state_told_ = venue_state_in_the_wal();
        tell_venue_state_once_committed_through_.reset();

        // Every record this instance wrote while it followed was noted as it was written, so the record
        // of identifiers already holds every command in the log. What the old leader said it forwarded
        // is acted on now, so that the kept reports forwarded below are only those it may not have.
        kept_reports_.discard_those_the_leader_forwarded();

        // The previous leader may have died holding reports it had not forwarded. This instance
        // kept every report the engine sent it, so it forwards them all now
        // (docs/availability/change_of_sequencer_leader.md, section 4.4).
        kept_reports_.forward_all();

        // After the kept reports, and on the same connections, so that a gateway has the answers to
        // the commands it holds before it is told to send them again, and sends again only those still
        // unanswered (docs/availability/commands_during_a_change_of_leader.md, section 3.3). The
        // message carries this leadership's epoch, which is what tells a gateway that a new instance
        // leads.
        //
        // Tell the gateways where this venue now stands on accepting orders. They may be holding
        // what the previous leader last said, which was true of a process that is no longer
        // running. This instance has held nothing for want of an engine yet, so it accepts -- but that has to be said
        // rather than assumed, because silence here leaves a refusal in place that nothing will
        // ever lift.
        broadcast_order_acceptance();

        // This instance's log may hold orders the engine never received: the follower wrote and
        // acknowledged them, and the previous leader died before the acknowledgement reached it.
        // Ask the engine how far it has got, and send it the rest before anything new
        // (docs/availability/commands_during_a_change_of_leader.md, section 3.5).
        if (config_.ha_enabled && replicated_wal_.has_value()) {
            orders_.ask_engine_for_position();
        }

        // Every engine this instance declined while it followed is told it leads, and asks again at once
        // rather than when its own timer next fires.
        serving_.became_leader(epoch);

        // An absence longer than the venue allows, found at start-up or measured while following, is acted on before
        // anything new is sequenced.
        check_engine_absence();

        // A phase whose time in the schedule passed while no sequencer led is entered now, if its conditions hold, rather
        // than at the next check (docs/venue/trading_day_plan.md, section 3.5).
        carry_out_due_phase_change();
    } else if (new_role == pubsub_itc_fw_app::Role::follower) {
        command_checks_.stopped_leading();
        orders_.stopped_leading();
        phase_requests_.stopped_leading();
        // Another instance leads, so the venue was not down as a whole; and a follower holds nothing for a matching
        // engine, so the time without one is forgotten (EnginePresence::stopped_leading).
        presence_.stopped_leading(config_.wall_clock->now_ns());
    }
}

void SequencerThread::SequencerLeaseLinks::send_request_to_peer(const pubsub_itc_fw::LeaseRequest& request) {
    const pubsub_itc_fw::ConnectionID peer = owner_.peer_active_connection();
    if (peer.is_valid()) {
        owner_.send_pdu(peer, pubsub_itc_fw::LeaseRequest::message_pdu_id, 0, request);
    }
}

void SequencerThread::SequencerLeaseLinks::send_request_to_third_voter(const pubsub_itc_fw::LeaseRequest& request) {
    // Both arbiters: only the active one answers, and which one that is may have changed.
    for (const pubsub_itc_fw::ConnectionID& connection_id : {owner_.arbiter_primary_connection_id_, owner_.arbiter_secondary_connection_id_}) {
        if (connection_id.is_valid()) {
            owner_.send_pdu(connection_id, pubsub_itc_fw::LeaseRequest::message_pdu_id, 0, request);
        }
    }
}

void SequencerThread::SequencerLeaseLinks::send_grant(const pubsub_itc_fw::ConnectionID& connection_id, const pubsub_itc_fw::LeaseGrant& grant) {
    owner_.send_pdu(connection_id, pubsub_itc_fw::LeaseGrant::message_pdu_id, 0, grant);
}

void SequencerThread::SequencerLeaseLinks::send_refusal(const pubsub_itc_fw::ConnectionID& connection_id, const pubsub_itc_fw::LeaseRefusal& refusal) {
    owner_.send_pdu(connection_id, pubsub_itc_fw::LeaseRefusal::message_pdu_id, 0, refusal);
}

bool SequencerThread::SequencerReplicationLinks::peer_connected() const {
    return owner_.peer_active_connection().is_valid();
}

void SequencerThread::SequencerReplicationLinks::send_record_to_peer(const pubsub_itc_fw::ReplicatedRecord& record) {
    const pubsub_itc_fw::ConnectionID peer = owner_.peer_active_connection();
    if (peer.is_valid()) {
        owner_.send_pdu(peer, pubsub_itc_fw::ReplicatedRecord::message_pdu_id, record.seq_no, record);
    }
}

void SequencerThread::SequencerReplicationLinks::send_ack_to_peer(const pubsub_itc_fw::ConnectionID& on, const pubsub_itc_fw::WalAck& ack) {
    if (on.is_valid()) {
        owner_.send_pdu(on, pubsub_itc_fw::WalAck::message_pdu_id, 0, ack);
    }
}

void SequencerThread::SequencerReplicationLinks::send_position_request_to_peer(const pubsub_itc_fw::LogPositionRequest& request) {
    const pubsub_itc_fw::ConnectionID peer = owner_.peer_active_connection();
    if (peer.is_valid()) {
        owner_.send_pdu(peer, pubsub_itc_fw::LogPositionRequest::message_pdu_id, 0, request);
    }
}

void SequencerThread::SequencerReplicationLinks::send_position_reply_to_peer(const pubsub_itc_fw::LogPositionReply& reply) {
    const pubsub_itc_fw::ConnectionID peer = owner_.peer_active_connection();
    if (peer.is_valid()) {
        owner_.send_pdu(peer, pubsub_itc_fw::LogPositionReply::message_pdu_id, 0, reply);
    }
}

void SequencerThread::SequencerReplicatedWalEvents::role_changed(pubsub_itc_fw::ReplicaRole /*from*/, pubsub_itc_fw::ReplicaRole to, int32_t epoch) {
    switch (to) {
        case pubsub_itc_fw::ReplicaRole::leader:
            owner_.on_role_changed(pubsub_itc_fw_app::Role::leader, epoch);
            break;
        case pubsub_itc_fw::ReplicaRole::follower:
            owner_.on_role_changed(pubsub_itc_fw_app::Role::follower, epoch);
            break;
        case pubsub_itc_fw::ReplicaRole::unknown:
            owner_.on_role_changed(pubsub_itc_fw_app::Role::unknown, epoch);
            break;
    }
}

void SequencerThread::SequencerReplicatedWalEvents::committed_through(int64_t seq_no) {
    // First, before any command is released: a void whose record is now committed, so that every engine knows of it before
    // it is sent a command the void names.
    owner_.send_voids_committed_through(seq_no);
    // The orders and the reports waiting for these records may now go: the orders to the matching
    // engine, in order, and the reports to their gateways.
    owner_.orders_.release_to_leading_engine(seq_no);
    owner_.reports_.deliver_committed_through(seq_no);
    owner_.continue_rounds_waiting_for_the_follower();
    owner_.update_report_reading();
    // A change of phase or halt whose record is now committed is told to the gateways, after the reports committed with
    // it, which were produced before it.
    if (owner_.tell_venue_state_once_committed_through_.has_value() && seq_no >= *owner_.tell_venue_state_once_committed_through_) {
        owner_.tell_gateways_the_venue_state();
    }
    // Last, after the order path's own work: the matching engines that follow the WAL are sent the records released, and
    // the publishers the records just committed.
    owner_.serving_.send_released_to_follower_engines(owner_.orders_.released_through());
    owner_.serving_.send_committed_to_publishers(seq_no);
}

void SequencerThread::SequencerReplicatedWalEvents::written_as_follower(int64_t seq_no, const pubsub_itc_fw::WalEntryContents& entry) {
    // Noted as it is written, as the leader notes the records it writes: the command it holds, so that
    // a command sent again after a change of leader is checked against it, and the position up to which
    // the leader had forwarded the engine's reports, so that the kept copies of those reports can be
    // discarded.
    if (entry.pdu_id != pubsub_itc_fw_app::WalRecord::message_pdu_id) {
        return;
    }
    auto& arena_buffer = owner_.decode_arena_buffer();
    pubsub_itc_fw::BumpAllocator arena(arena_buffer.data(), arena_buffer.size());
    size_t arena_bytes_needed = 0;
    size_t bytes_consumed = 0;
    pubsub_itc_fw_app::WalRecordView view{};
    if (!pubsub_itc_fw_app::decode(view, entry.bytes, entry.size, bytes_consumed, arena, arena_bytes_needed)) {
        PUBSUB_LOG_STR(owner_.get_logger(), pubsub_itc_fw::FwLogLevel::Error, "SequencerThread: a replicated record did not decode as a WalRecord");
        return;
    }
    owner_.kept_reports_.leader_record_written(entry.wall_time_ns, view.has_reports_forwarded_through_epoch && view.has_reports_forwarded_through_number
                                                                       ? std::optional<EngineReportPosition>{EngineReportPosition{
                                                                             view.reports_forwarded_through_epoch, view.reports_forwarded_through_number}}
                                                                       : std::nullopt);
    // A follower tells the gateways nothing, so a change in whether trading is halted is only kept, for when this
    // instance leads.
    owner_.after_noting(owner_.venue_state_.note_record(seq_no, record_of(view), VenueStateFromTheWal::How::written_as_follower),
                        VenueStateFromTheWal::How::written_as_follower, seq_no);
}

void SequencerThread::SequencerReplicatedWalEvents::discarded_after(int64_t seq_no) {
    // Identifiers of the discarded records stay in the record of identifiers; a command that matches one
    // of them is checked against the log exactly, and not found, so it is sequenced as new.
    //
    // A void whose record is discarded is no longer in the WAL. Its record was never committed, so no engine was told
    // of it.
    static_cast<void>(owner_.venue_state_.discard_after(seq_no));
}

void SequencerThread::check_limit_on_locked_memory() {
    const size_t wanted = pubsub_itc_fw::LoggedCommandIdentifiers::table_bytes_for(config_.record_entries());
    const pubsub_itc_fw::LockedMemoryLimit limit = pubsub_itc_fw::LockedMemoryLimit::current();
    PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info,
               "SequencerThread: it will lock {} MB of memory, for the record of command identifiers, against a limit on locked memory of {}",
               wanted / pubsub_itc_fw::bytes_in_a_megabyte, limit.text());
    if (!limit.allows(wanted)) {
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Critical,
                   "SequencerThread: refusing to start -- it needs {} MB of locked memory, and this process's limit on locked memory "
                   "(RLIMIT_MEMLOCK) is {}. {}",
                   wanted / pubsub_itc_fw::bytes_in_a_megabyte, limit.text(), pubsub_itc_fw::locked_memory_remedy);
        throw pubsub_itc_fw::PubSubItcException("the sequencer needs " + std::to_string(wanted / pubsub_itc_fw::bytes_in_a_megabyte) +
                                                " MB of locked memory, and the limit on locked memory is " + limit.text());
    }
}

void SequencerThread::load_firm_shares() {
    if (config_.firm_shares_file.empty()) {
        return;
    }
    firm_shares_.emplace(config_.default_firm_new_orders_in_a_day, get_logger());
    const auto [ok, error] = firm_shares_->load(config_.firm_shares_file);
    if (!ok) {
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Critical, "SequencerThread: refusing to start -- the file of firms' shares could not be read: {}",
                   error);
        throw pubsub_itc_fw::PubSubItcException("the file of firms' shares could not be read: " + error);
    }
    // The shares may add up to no more than 90% of the new orders the record has room for once the room for one cancel of
    // each order that can be resting is kept, so that nothing members do can fill it and 10% is left for raising a share
    // during the day (docs/availability/the_record_of_commands_never_stops_trading.md, sections 5 and 6).
    const int64_t room_for_shares = room_for_firm_shares();
    const int64_t total = firm_shares_->total_of_shares();
    if (total > room_for_shares) {
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Critical,
                   "SequencerThread: refusing to start -- the {} firms' shares in {} add up to {} new orders a day, more than the {} the record of "
                   "command identifiers allows: 90% of most_new_orders_in_a_day, {}, less the matching engine's open-order capacity, {}. Lower the "
                   "shares in the database, or raise most_new_orders_in_a_day",
                   firm_shares_->firm_count(), config_.firm_shares_file, total, room_for_shares, config_.most_new_orders_in_a_day,
                   config_.open_orders_capacity);
        throw pubsub_itc_fw::PubSubItcException("the firms' shares add up to " + std::to_string(total) + " new orders a day, more than the " +
                                                std::to_string(room_for_shares) + " the record of command identifiers allows");
    }
    PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info,
               "SequencerThread: {} firms' shares read from {}, adding up to {} new orders a day of the {} the record of command identifiers allows",
               firm_shares_->firm_count(), config_.firm_shares_file, total, room_for_shares);
    venue_state_.count_new_orders_in(*firm_shares_);
}

int64_t SequencerThread::room_for_firm_shares() const {
    return (config_.most_new_orders_in_a_day - config_.open_orders_capacity) * 9 / 10;
}

void SequencerThread::report_firm_share(const FirmShares::Noted& firm) {
    // Warning at three quarters, so an operator has time to act; Critical, which reaches syslog, at nine tenths and at the
    // share itself, from which the firm's new orders are refused while every other firm trades on.
    if (firm.reached_three_quarters) {
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Warning,
                   "SequencerThread: firm {} has placed {} new orders today, three quarters of its share of {}", firm.firm_id, firm.placed, firm.share);
        report(pubsub_itc_fw_app::FirmShareReported{firm.firm_id, firm.placed, firm.share, 75});
    }
    if (firm.reached_nine_tenths) {
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Critical,
                   "SequencerThread: firm {} has placed {} new orders today, nine tenths of its share of {}; at its share its new orders are refused",
                   firm.firm_id, firm.placed, firm.share);
        report(pubsub_itc_fw_app::FirmShareReported{firm.firm_id, firm.placed, firm.share, 90});
    }
    if (firm.reached_share) {
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Critical,
                   "SequencerThread: firm {} has placed its share of {} new orders today -- its further new orders are refused until the next "
                   "trading day, and its cancels are still carried out; every other firm trades on",
                   firm.firm_id, firm.share);
        report(pubsub_itc_fw_app::FirmShareReported{firm.firm_id, firm.placed, firm.share, 100});
    }
}

void SequencerThread::SequencerReplicatedWalEvents::identifiers_not_held_in_memory(int error, size_t bytes) {
    // The WAL has logged why at Critical. This instance stops with status 1, as it would have refused to start; if it
    // leads, its peer takes over.
    owner_.get_reactor().shutdown_for_a_failure("the record of command identifiers, " + std::to_string(bytes / pubsub_itc_fw::bytes_in_a_megabyte) +
                                                " MB, could not be locked into memory: " + pubsub_itc_fw::why_locking_failed(error));
}

void SequencerThread::SequencerReplicatedWalEvents::checking_for_commands_already_held(int64_t last_seq_no) {
    PUBSUB_LOG_STR(owner_.get_logger(), pubsub_itc_fw::FwLogLevel::Info,
                   "SequencerThread: commands that may already be in the WAL are arriving -- the WAL proves each one exactly");
    owner_.report(pubsub_itc_fw_app::CheckingLogForRepeats{last_seq_no});
}

void SequencerThread::SequencerReplicatedWalEvents::read_at_open(int64_t seq_no, const pubsub_itc_fw::WalEntryContents& entry) {
    // The voids in the WAL, and the highest command a report answers, read here rather than by a read of the WAL of the
    // sequencer's own, so that both are complete before this instance serves any engine. The envelope is decoded once
    // for both, since this is done for every record the WAL holds.
    if (entry.pdu_id != pubsub_itc_fw_app::WalRecord::message_pdu_id) {
        return;
    }
    auto& arena_buffer = owner_.decode_arena_buffer();
    pubsub_itc_fw::BumpAllocator arena(arena_buffer.data(), arena_buffer.size());
    size_t arena_bytes_needed = 0;
    size_t bytes_consumed = 0;
    pubsub_itc_fw_app::WalRecordView view{};
    if (!pubsub_itc_fw_app::decode(view, entry.bytes, entry.size, bytes_consumed, arena, arena_bytes_needed)) {
        owner_.venue_state_.record_did_not_decode(seq_no, VenueStateFromTheWal::How::read_at_open);
        return;
    }
    owner_.after_noting(owner_.venue_state_.note_record(seq_no, record_of(view), VenueStateFromTheWal::How::read_at_open),
                        VenueStateFromTheWal::How::read_at_open, seq_no);
}

void SequencerThread::send_voided_commands(const pubsub_itc_fw::ConnectionID& engine) {
    if (venue_state_.voids().empty() || !engine.is_valid() || !replicated_wal_.has_value()) {
        return;
    }
    const int64_t committed = replicated_wal_->committed_through();
    // A day has few voids, and this is sent once for each catch-up, so the list is built here rather than kept.
    std::vector<pubsub_itc_fw_app::VoidedCommand> committed_voids;
    for (const fix_common::VoidedRange& voided : venue_state_.voids().voids()) {
        if (voided.void_seq_no <= committed) {
            committed_voids.push_back(
                pubsub_itc_fw_app::VoidedCommand{voided.void_seq_no, voided.first_seq_no, voided.last_seq_no, voided.new_orders_only, voided.reason});
        }
    }
    if (committed_voids.empty()) {
        return;
    }
    pubsub_itc_fw_app::VoidedCommands message{};
    message.voids = pubsub_itc_fw_app::ListView<pubsub_itc_fw_app::VoidedCommand>{committed_voids.data(), committed_voids.size()};
    send_pdu(engine, pubsub_itc_fw_app::VoidedCommands::message_pdu_id, 0, message);
    PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info, "SequencerThread: sent matching engine connection {} the {} void(s) in the WAL",
               engine.get_value(), committed_voids.size());
}

void SequencerThread::send_voids_committed_through(int64_t seq_no) {
    if (!venue_state_.take_voids_due(seq_no)) {
        return;
    }
    send_voided_commands(engine_routing_.active());
    if (engine_routing_.standby() != engine_routing_.active()) {
        send_voided_commands(engine_routing_.standby());
    }
}

void SequencerThread::SequencerReplicatedWalEvents::granted_lease_to_peer(std::chrono::steady_clock::time_point at) {
    // The peer now leads, and forwards the engine's reports, until at least a lease period from now.
    owner_.kept_reports_.granted_lease_to_leader(at);
}

void SequencerThread::handle_peer_pdu(const pubsub_itc_fw::ConnectionID& connection_id, const pubsub_itc_fw::EventMessage& message) {
    const auto pdu_id = message.pdu_id();

    if (replicated_wal_.has_value() && replicated_wal_->handle_message(connection_id, pdu_id, message.payload(), static_cast<size_t>(message.payload_size()),
                                                                       std::chrono::steady_clock::now())) {
        // The lease rules and the replicated WAL: handled there.
    } else {
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Warning, "SequencerThread: unknown peer PDU id {} -- dropping", pdu_id);
    }
}

// WAL replication helpers (Slice 7)

void SequencerThread::append_envelope_to_wal(const pubsub_itc_fw_app::WalRecord& envelope) {
    // Option B: the WAL stores the WalRecord envelope itself (record pdu_id =
    // WalRecord), so the persisted bytes are byte-identical to the replication and
    // external-subscriber streams. Encode the envelope into a scratch buffer, then
    // hand it to the framework WAL under its own pdu_id. Measure then fit: a zero-size
    // out buffer makes encode report bytes_needed, then the reusable buffer is grown to
    // hold it -- no fixed cap that could silently fail to persist an over-large record,
    // and no per-record allocation after the buffer reaches its high-water mark.
    size_t bytes_written = 0;
    size_t bytes_needed = 0;
    [[maybe_unused]] const bool measured = pubsub_itc_fw_app::encode(envelope, nullptr, 0, bytes_written, bytes_needed);
    if (wal_encode_buffer_.size() < bytes_needed) {
        wal_encode_buffer_.resize(bytes_needed);
    }
    if (!pubsub_itc_fw_app::encode(envelope, wal_encode_buffer_.data(), wal_encode_buffer_.size(), bytes_written, bytes_needed)) {
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Error,
                   "SequencerThread: failed to encode envelope for seq={} ({} bytes needed) -- record NOT persisted", envelope.seq_no, bytes_needed);
        return;
    }
    // The replicated WAL numbers the record itself, with the number the envelope was stamped with, writes
    // it, sends it to the follower, and commits it when it may.
    const int64_t written_as = replicated_wal().append(pubsub_itc_fw_app::WalRecord::message_pdu_id, wal_encode_buffer_.data(), bytes_written,
                                                       envelope.wall_time_ns, std::chrono::steady_clock::now());
    // A copy for the publishers and the engines that follow the WAL, so that they are sent it without its being read back
    // from the WAL. Each is sent a record's envelope byte for byte as it lies in the WAL (publisher_record_from_wal),
    // which is these bytes.
    serving_.written(written_as, pubsub_itc_fw_app::WalRecord::message_pdu_id, wal_encode_buffer_.data(), bytes_written);
    if (written_as != envelope.seq_no) {
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Error,
                   "SequencerThread: the envelope was stamped seq={} but the replicated WAL wrote the record as {} -- the two numberings differ",
                   envelope.seq_no, written_as);
    }
    // Every record this instance writes as leader is noted as it is written: a report, for the highest command answered;
    // a void of its own, sent to the engines once committed; and a TechnicalEvent, for the phase and whether trading is
    // halted. The gateways are told at once of a change to either: OrderAcceptance carries both, and a gateway refuses by
    // the phase and tells its members (docs/venue/trading_day_plan.md, section 4.1). A change of halt can change whether
    // the venue accepts orders, which tells the gateways itself; otherwise they are told here.
    const VenueStateFromTheWal::Noted noted = venue_state_.note_record(written_as, record_of(envelope), VenueStateFromTheWal::How::written_by_this_leader);
    after_noting(noted, VenueStateFromTheWal::How::written_by_this_leader, written_as);
    if (noted.halt_changed || noted.phase_changed) {
        // Told only once the record is committed: acknowledged by the follower, or, while the leader runs without it,
        // once a voter has confirmed that the follower may not lead. Before then a change of leader could lose the record.
        if (written_as <= replicated_wal().committed_through()) {
            tell_gateways_the_venue_state();
        } else {
            tell_venue_state_once_committed_through_ = written_as;
        }
    }
}

bool SequencerThread::order_takes_another_cancel_after(const pubsub_itc_fw_app::ExecutionReportView& report, int64_t command_seq_no,
                                                       const fix_common::SessionIdentity& session) {
    // A refused cancel: a rejected report that names the order it was to cancel. The order is still open if the report gives
    // its status as New.
    if (report.exec_type != pubsub_itc_fw_app::ExecType::Rejected || !report.has_orig_cl_ord_id || !report.has_cl_ord_id ||
        report.ord_status != pubsub_itc_fw_app::OrdStatus::New || command_seq_no <= 0 || session.empty()) {
        return false;
    }
    // A voided cancel is one that killed a matching engine. Another for the same order could kill the engines again, and
    // stop trading for every member.
    if (venue_state_.voids().voiding(command_seq_no, fix_common::VoidedKind::cancel) != nullptr) {
        return false;
    }
    // A refusal can be reported twice: a new leader writes again the reports it kept in case the old leader had not sent
    // them. The order was freed, and the firm charged, by the first.
    std::array<char, pubsub_itc_fw::CommandIdentityInterface::max_identity_size> identity{};
    const size_t identity_size = write_command_identity(session.comp_id_view(), session.protocol, report.cl_ord_id, identity.data(), identity.size());
    if (identity_size == 0 || replicated_wal().refused_cancel_freed_its_order(std::string_view(identity.data(), identity_size))) {
        return false;
    }
    // The refused cancel keeps its entry in the record of command identifiers, and the next will have one too. The firm's
    // share bounds how many, so that no member can fill the record with cancels it knows will be refused.
    return !command_record_nearly_full() && !(firm_shares_.has_value() && firm_shares_->at_share(session.comp_id_view()));
}

bool SequencerThread::command_record_nearly_full() const {
    const pubsub_itc_fw::LoggedCommandIdentifiers* record = replicated_wal_.has_value() ? replicated_wal_->record_of_commands() : nullptr;
    if (record == nullptr) {
        return false;
    }
    const auto room_left = static_cast<int64_t>(record->capacity()) - static_cast<int64_t>(record->size());
    return room_left <= config_.open_orders_capacity;
}

void SequencerThread::check_command_record() {
    const pubsub_itc_fw::LoggedCommandIdentifiers* record = replicated_wal_.has_value() ? replicated_wal_->record_of_commands() : nullptr;
    if (record == nullptr) {
        return;
    }
    const auto entries = static_cast<int64_t>(record->size());
    const auto capacity = static_cast<int64_t>(record->capacity());
    const std::string largest_firms = [this, entries, capacity]() -> std::string {
        // Worked out only when a warning is due, which is twice a day at most.
        if ((entries * 4 < capacity * 3 || command_record_percent_reported_ >= 75) && (entries * 10 < capacity * 9 || command_record_percent_reported_ >= 90)) {
            return {};
        }
        return firm_shares_.has_value() ? firm_shares_->largest_firms(5) : std::string("(no firms' shares are held)");
    }();
    if (entries * 4 >= capacity * 3 && command_record_percent_reported_ < 75) {
        command_record_percent_reported_ = 75;
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Warning,
                   "SequencerThread: the record of command identifiers holds {} entries, three quarters of the {} it can hold. The firms that have placed "
                   "the most new orders today: {}. When the room left falls to {}, the matching engine's open-order capacity, trading halts for the rest "
                   "of the day",
                   entries, capacity, largest_firms, config_.open_orders_capacity);
        report(pubsub_itc_fw_app::CommandRecordReported{entries, capacity, 75, largest_firms});
    }
    if (entries * 10 >= capacity * 9 && command_record_percent_reported_ < 90) {
        command_record_percent_reported_ = 90;
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Critical,
                   "SequencerThread: the record of command identifiers holds {} entries, nine tenths of the {} it can hold. The firms that have placed "
                   "the most new orders today: {}. When the room left falls to {}, the matching engine's open-order capacity, trading halts for the rest "
                   "of the day",
                   entries, capacity, largest_firms, config_.open_orders_capacity);
        report(pubsub_itc_fw_app::CommandRecordReported{entries, capacity, 90, largest_firms});
    }
    if (!command_record_halt_tried_ && capacity - entries <= config_.open_orders_capacity) {
        command_record_halt_due_ = true;
    }
}

void SequencerThread::write_command_record_halt() {
    command_record_halt_due_ = false;
    command_record_halt_tried_ = true;
    const int64_t seq_no = halts_.command_record_halt();
    if (seq_no == 0) {
        return;
    }
    const pubsub_itc_fw::LoggedCommandIdentifiers* record = replicated_wal().record_of_commands();
    report(pubsub_itc_fw_app::CommandRecordHaltWritten{seq_no, static_cast<int64_t>(record->size()), static_cast<int64_t>(record->capacity()),
                                                       config_.open_orders_capacity});
}

SequencerThread::VenueStateTold SequencerThread::venue_state_in_the_wal() const {
    VenueStateTold state{};
    state.day_started = venue_state_.trading_day_started();
    state.trading_day = venue_state_.trading_day();
    state.phase = venue_state_.trading_day_started()
                      ? pubsub_itc_fw::required_value(venue_state_.trading_phase().latest(), "SequencerThread: the latest trading phase").phase
                      : pubsub_itc_fw_app::TradingPhase::StartOfDay;
    state.halted = venue_state_.trading_halt().halted();
    state.halted_for_a_recovery_too_long =
        state.halted && pubsub_itc_fw::required_value(venue_state_.trading_halt().latest(), "SequencerThread: the latest trading halt").reason ==
                            pubsub_itc_fw_app::TechnicalEventReason::RecoveryTooLong;
    return state;
}

void SequencerThread::tell_gateways_the_venue_state() {
    venue_state_told_ = venue_state_in_the_wal();
    tell_venue_state_once_committed_through_.reset();
    if (!presence_.refresh_order_acceptance(std::chrono::steady_clock::now())) {
        broadcast_order_acceptance();
    }
}

void SequencerThread::send_held_order_to_matching_engine(const HeldOrder& held) {
    // Called only while an engine takes orders (an_engine_takes_orders).
    if (serving_.being_caught_up(engine_routing_.active())) {
        // The reading thread is sending the engine orders that waited in the log, and sends it this order too: it is
        // released, so at or below the limit the reading thread serves up to.
        return;
    }
    if (held.own_payload_size > 0) {
        // A command this sequencer wrote: its payload is held with it, since no inbound message holds it.
        pubsub_itc_fw_app::WalRecord envelope = held.envelope;
        envelope.payload = pubsub_itc_fw_app::BytesView{held.own_payload.data(), held.own_payload_size};
        send_pdu(engine_routing_.active(), pubsub_itc_fw_app::WalRecord::message_pdu_id, envelope.seq_no, envelope,
                 pubsub_itc_fw::SendLatencyClass{pubsub_itc_fw::SendLatencyClass::Waited});
        note_command_sent_to_engine(engine_routing_.active(), held.envelope);
        return;
    }
    send_pdu(engine_routing_.active(), pubsub_itc_fw_app::WalRecord::message_pdu_id, held.envelope.seq_no, held.envelope,
             pubsub_itc_fw::SendLatencyClass{pubsub_itc_fw::SendLatencyClass::Waited});
    note_command_sent_to_engine(engine_routing_.active(), held.envelope);
    if (held.envelope.pdu_id == static_cast<int16_t>(pubsub_itc_fw_app::PduId::PduIdTag::NewOrderSingle)) {
        order_path_metrics::observe_checkpoint(order_out_elapsed_histogram_, held.envelope.has_gateway_ingress_ns, held.envelope.gateway_ingress_ns,
                                               config_.wall_clock->now_ns());
    }
}

int64_t SequencerThread::OrderLinks::committed_through() const {
    return owner_.replicated_wal_.has_value() ? owner_.replicated_wal_->committed_through() : 0;
}

int64_t SequencerThread::OrderLinks::last_seq_no() const {
    return owner_.replicated_wal_.has_value() ? owner_.replicated_wal_->last_seq_no() : 0;
}

bool SequencerThread::OrderLinks::waits_for_confirmation() const {
    return owner_.replicated_wal_.has_value() && owner_.replicated_wal_->waits_for_confirmation();
}

bool SequencerThread::OrderLinks::waits_for_follower() const {
    return owner_.replicated_wal_.has_value() && owner_.replicated_wal_->waits_for_follower();
}

bool SequencerThread::OrderLinks::leading() const {
    return owner_.role_ == pubsub_itc_fw_app::Role::leader;
}

bool SequencerThread::OrderLinks::an_engine_takes_orders() const {
    return owner_.an_engine_takes_orders();
}

pubsub_itc_fw::ConnectionID SequencerThread::OrderLinks::leading_engine_connection() const {
    return owner_.engine_routing_.active();
}

void SequencerThread::OrderLinks::send_to_leading_engine(const HeldOrder& held) {
    owner_.send_held_order_to_matching_engine(held);
}

void SequencerThread::OrderLinks::release_through(int64_t committed_through) {
    owner_.release_held_orders_through(committed_through);
}

void SequencerThread::OrderLinks::send_engine_orders_after(int64_t after) {
    owner_.serving_.serve_engine(owner_.engine_routing_.active(), after, ServingWalFollowers::EngineServing{});
}

void SequencerThread::OrderLinks::release_message(pubsub_itc_fw::SlabHandle slab_id, const uint8_t* buffer) {
    owner_.release_pdu_payload(slab_id, buffer);
}

void SequencerThread::OrderLinks::pause_reading(const pubsub_itc_fw::ConnectionID& connection) {
    owner_.pause_reading(connection);
}

void SequencerThread::OrderLinks::resume_reading(const pubsub_itc_fw::ConnectionID& connection) {
    owner_.resume_reading(connection);
}

void SequencerThread::OrderLinks::released_position_moved(int64_t released_through) {
    if (owner_.replicated_wal_.has_value()) {
        owner_.wal_positions_.publish_released(released_through);
    }
}

void SequencerThread::OrderLinks::ask_engine_position(const pubsub_itc_fw::ConnectionID& connection, int64_t request_id) {
    pubsub_itc_fw_app::EnginePositionQuery query{};
    query.request_id = request_id;
    owner_.send_pdu(connection, pubsub_itc_fw_app::EnginePositionQuery::message_pdu_id, 0, query);
}

void SequencerThread::OrderLinks::held_orders_full(int64_t first_seq_no) {
    owner_.report(pubsub_itc_fw_app::HeldOrdersFull{first_seq_no});
}

bool SequencerThread::PresenceLinks::leading() const {
    return owner_.role_ == pubsub_itc_fw_app::Role::leader;
}

bool SequencerThread::PresenceLinks::an_engine_takes_orders() const {
    return owner_.an_engine_takes_orders();
}

bool SequencerThread::PresenceLinks::an_engine_is_routed_to() const {
    // An engine judged to have stopped working is not counted, so that the limit on automatic recovery halts trading if
    // no other engine takes its place, as it would if the engine were gone.
    return owner_.engine_routing_.active().is_valid() && !owner_.routed_engine_judged_stopped();
}

bool SequencerThread::PresenceLinks::wal_holds_records() const {
    return owner_.replicated_wal().wal().last_seq_no() > 0;
}

// Whether orders are accepted is told only to the gateways, so it follows the halt as they are told it.
bool SequencerThread::PresenceLinks::trading_halted() const {
    return owner_.venue_state_told_.halted;
}

bool SequencerThread::PresenceLinks::halted_for_a_recovery_too_long() const {
    return owner_.venue_state_told_.halted_for_a_recovery_too_long;
}

void SequencerThread::PresenceLinks::tell_every_gateway() {
    owner_.broadcast_order_acceptance();
}

void SequencerThread::PresenceLinks::engine_takes_orders_again(int64_t without_ms, int64_t orders_held, bool one_had_before) {
    owner_.report(pubsub_itc_fw_app::EngineTakesOrdersAgain{without_ms, orders_held, one_had_before});
}

void SequencerThread::PresenceLinks::write_recovery_halt(int64_t /*now_ns*/) {
    owner_.write_recovery_halt();
}

pubsub_itc_fw::CommandLookup SequencerThread::CommandLinks::look_up_command(std::string_view identity, int64_t first_sent_no_earlier_than) {
    return owner_.replicated_wal().look_up_command(identity, first_sent_no_earlier_than);
}

bool SequencerThread::CommandLinks::answer_from_wal(const pubsub_itc_fw_app::WalRecordView& inbound, const pubsub_itc_fw::CommandInWal& command) {
    return owner_.answer_from_wal(inbound, command);
}

void SequencerThread::CommandLinks::refuse(const pubsub_itc_fw::ConnectionID& came_by, const pubsub_itc_fw_app::WalRecordView& inbound, int64_t first_seq_no) {
    const int16_t protocol = inbound.has_origin_gateway_id ? inbound.origin_gateway_id : gateway_ids::default_when_absent;
    owner_.report(pubsub_itc_fw_app::IdentifierRefused{inbound.sender_comp_id, protocol, inbound.cl_ord_id, first_seq_no});
    owner_.send_command_refused(came_by, inbound, pubsub_itc_fw_app::CommandRefusedReason::IdentifierAlreadyUsed, first_seq_no);
}

bool SequencerThread::CommandLinks::order_has_cancel(std::string_view order_identity) {
    return owner_.replicated_wal().order_has_cancel(order_identity);
}

void SequencerThread::CommandLinks::refuse_second_cancel(const pubsub_itc_fw::ConnectionID& came_by, const pubsub_itc_fw_app::WalRecordView& inbound) {
    const int16_t protocol = inbound.has_origin_gateway_id ? inbound.origin_gateway_id : gateway_ids::default_when_absent;
    owner_.report(pubsub_itc_fw_app::SecondCancelRefused{inbound.sender_comp_id, protocol, inbound.cl_ord_id, inbound.orig_cl_ord_id});
    owner_.send_command_refused(came_by, inbound, pubsub_itc_fw_app::CommandRefusedReason::CancelAlreadyReceived, 0);
}

void SequencerThread::CommandLinks::refuse_record_full(const pubsub_itc_fw::ConnectionID& came_by, const pubsub_itc_fw_app::WalRecordView& inbound) {
    owner_.send_command_refused(came_by, inbound, pubsub_itc_fw_app::CommandRefusedReason::CommandRecordFull, 0);
}

std::optional<pubsub_itc_fw_app::CommandRefusedReason> SequencerThread::refusal_by_phase() const {
    // The same rule both gateways refuse by (fix_common/TradingSession.hpp).
    return fix_common::refusal_by_phase(
        venue_state_.trading_day_started(),
        venue_state_.trading_day_started()
            ? pubsub_itc_fw::required_value(venue_state_.trading_phase().latest(), "SequencerThread: the latest trading phase").phase
            : pubsub_itc_fw_app::TradingPhase::StartOfDay);
}

bool SequencerThread::the_venue_accepts_members_commands() const {
    return !refusal_by_phase().has_value();
}

void SequencerThread::refuse_by_phase(const pubsub_itc_fw::ConnectionID& came_by, const pubsub_itc_fw_app::WalRecordView& inbound,
                                      pubsub_itc_fw_app::CommandRefusedReason reason) {
    PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info,
               "SequencerThread: comp_id='{}' ClOrdID={} refused -- {}, so the venue accepts no member's command", inbound.sender_comp_id, inbound.cl_ord_id,
               venue_state_.trading_day_started()
                   ? fmt::format("the venue is in phase {}",
                                 pubsub_itc_fw_app::to_string(
                                     pubsub_itc_fw::required_value(venue_state_.trading_phase().latest(), "SequencerThread: the latest trading phase").phase))
                   : std::string("the WAL holds no start of day yet"));
    send_command_refused(came_by, inbound, reason, 0);
}

void SequencerThread::send_command_refused(const pubsub_itc_fw::ConnectionID& came_by, const pubsub_itc_fw_app::WalRecordView& inbound,
                                           pubsub_itc_fw_app::CommandRefusedReason reason, int64_t first_seq_no) {
    pubsub_itc_fw_app::CommandRefused refused{};
    refused.gateway_session_connection_id = inbound.has_gateway_session_connection_id ? inbound.gateway_session_connection_id : 0;
    refused.sender_comp_id = inbound.sender_comp_id;
    refused.cl_ord_id = inbound.cl_ord_id;
    refused.command_pdu_id = inbound.pdu_id;
    refused.command = inbound.payload;
    refused.reason = reason;
    refused.first_seq_no = first_seq_no;
    refused.has_member_msg_seq_num = inbound.has_member_msg_seq_num;
    refused.member_msg_seq_num = inbound.member_msg_seq_num;
    // On the connection the command came by, which the gateway dialled and certainly has open: the connection this
    // sequencer dials to send the gateway its reports may not be open yet, after the gateway has restarted. A refused
    // command has no reports, so nothing on that connection needs to arrive before this.
    send_pdu(came_by, pubsub_itc_fw_app::CommandRefused::message_pdu_id, 0, refused);
}

int64_t SequencerThread::CommandLinks::discard_command_search() {
    return owner_.replicated_wal().discard_command_search();
}

pubsub_itc_fw::ReplicatedWal::CommandCheckCounts SequencerThread::CommandLinks::command_check_counts() const {
    return owner_.replicated_wal().command_check_counts();
}

bool SequencerThread::HaltLinks::leading() const {
    return owner_.role_ == pubsub_itc_fw_app::Role::leader && owner_.replicated_wal_.has_value();
}

bool SequencerThread::HaltLinks::an_engine_takes_orders() const {
    return owner_.an_engine_takes_orders();
}

bool SequencerThread::HaltLinks::another_engine_leads(int64_t instance_id) const {
    return owner_.presence_.another_engine_leads(instance_id);
}

bool SequencerThread::HaltLinks::command_record_nearly_full() const {
    return owner_.command_record_nearly_full();
}

const TradingHaltState& SequencerThread::HaltLinks::trading_halt() const {
    return owner_.venue_state_.trading_halt();
}

int64_t SequencerThread::HaltLinks::highest_command_answered() const {
    return owner_.venue_state_.highest_command_answered();
}

int64_t SequencerThread::HaltLinks::released_through() const {
    return owner_.orders_.released_through();
}

int64_t SequencerThread::HaltLinks::last_seq_no() const {
    return owner_.replicated_wal().last_seq_no();
}

int64_t SequencerThread::HaltLinks::next_seq_no() const {
    return owner_.replicated_wal().next_seq_no();
}

const TradingPhaseState& SequencerThread::HaltLinks::trading_phase() const {
    return owner_.venue_state_.trading_phase();
}

bool SequencerThread::PhaseLinks::leading() const {
    return owner_.role_ == pubsub_itc_fw_app::Role::leader && owner_.replicated_wal_.has_value();
}

int32_t SequencerThread::PhaseLinks::trading_day_started_for() const {
    return owner_.config_.trading_day;
}

void SequencerThread::PhaseLinks::stop_for_end_of_day(int64_t end_seq_no) {
    // The next start must find the end on the disk, or the component would take itself to have the day still to do.
    owner_.last_state_.wait_until_written();
    owner_.ApplicationThread::stop_for_end_of_day(fmt::format(
        "the end-of-day end of trading day {} at seq={}, held by both sequencers or waited for as long as allowed", owner_.config_.trading_day, end_seq_no));
}

void SequencerThread::after_noting(const VenueStateFromTheWal::Noted& noted, VenueStateFromTheWal::How how, int64_t seq_no) {
    // Said by the leader that wrote the order only, so that an operator is told once, not by both instances.
    if (noted.firm_counted && how == VenueStateFromTheWal::How::written_by_this_leader) {
        report_firm_share(noted.firm);
    }
    if (how == VenueStateFromTheWal::How::written_by_this_leader) {
        check_command_record();
    }
    if (!noted.phase_changed || !venue_state_.trading_phase().started()) {
        return;
    }
    const pubsub_itc_fw_app::TradingPhase phase =
        pubsub_itc_fw::required_value(venue_state_.trading_phase().latest(), "SequencerThread: the latest trading phase").phase;
    if (phase == pubsub_itc_fw_app::TradingPhase::EndOfDayEnd) {
        // From now on every other component stops, so their leaving is expected: no Warning, no halt for an absent engine,
        // and no Error for a follower gone (docs/venue/start_and_end_of_day.md, section 4.4, item 5).
        note_the_day_has_ended();
        gateway_outage_.note_the_day_has_ended();
        presence_.note_the_day_has_ended();
        if (replicated_wal_.has_value()) {
            replicated_wal_->note_the_day_has_ended();
        }
    }
    last_state_.record(phase);
    // Only the follower stops here. The leader stops once the follower holds the end (TradingPhaseRequests). A sequencer
    // opening a WAL that already ends the day goes on: one restarted after the end has already exited on its last-state
    // file, and one started on a copy of a day's WAL, as a check does, has to serve it.
    if (phase != pubsub_itc_fw_app::TradingPhase::EndOfDayEnd || how != VenueStateFromTheWal::How::written_as_follower) {
        return;
    }
    // A follower that holds the end has acknowledged it, as it does every record, and has no more to do
    // (docs/venue/start_and_end_of_day.md, section 4.2, decision 4). The acknowledgement is sent before the stop takes effect.
    PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info,
               "SequencerThread: the end-of-day end of trading day {} at seq={} is held, as the follower -- stopping for the end of day", config_.trading_day,
               seq_no);
    // The next start must find the end on the disk, or the component would take itself to have the day still to do.
    last_state_.wait_until_written();
    ApplicationThread::stop_for_end_of_day(fmt::format("the end-of-day end of trading day {} at seq={}", config_.trading_day, seq_no));
}

const TradingPhaseState& SequencerThread::PhaseLinks::trading_phase() const {
    return owner_.venue_state_.trading_phase();
}

const TradingScheduleState& SequencerThread::PhaseLinks::trading_schedule() const {
    return owner_.venue_state_.trading_schedule();
}

const TradingHaltState& SequencerThread::PhaseLinks::trading_halt() const {
    return owner_.venue_state_.trading_halt();
}

int64_t SequencerThread::PhaseLinks::last_seq_no() const {
    return owner_.replicated_wal_.has_value() ? owner_.replicated_wal_->last_seq_no() : 0;
}

int64_t SequencerThread::PhaseLinks::next_seq_no() const {
    return owner_.replicated_wal().next_seq_no();
}

std::optional<EngineReportPosition> SequencerThread::PhaseLinks::latest_engine_report_in_wal() const {
    return owner_.venue_state_.latest_engine_report();
}

std::optional<int64_t> SequencerThread::PhaseLinks::last_execution_report_seq_no() const {
    return owner_.venue_state_.last_execution_report_seq_no();
}

bool SequencerThread::PhaseLinks::an_engine_takes_orders() const {
    return owner_.an_engine_takes_orders();
}

void SequencerThread::PhaseLinks::ask_engine_position() {
    pubsub_itc_fw_app::EnginePositionQuery query{};
    query.request_id = next_request_id_++;
    owner_.send_pdu(owner_.engine_routing_.active(), pubsub_itc_fw_app::EnginePositionQuery::message_pdu_id, 0, query);
}

std::optional<int64_t> SequencerThread::PhaseLinks::follower_sequencer_holds_through() const {
    if (!owner_.replicated_wal_.has_value() || owner_.replicated_wal_->alone()) {
        return std::nullopt;
    }
    return owner_.replicated_wal_->follower_acknowledged_through();
}

void SequencerThread::PhaseLinks::ask_publishers_what_they_hold(int64_t wanted_through) {
    pubsub_itc_fw::WalHeldRequest request{};
    request.wanted_through = wanted_through;
    for (const pubsub_itc_fw::ConnectionID& connection : owner_.publisher_connections_) {
        owner_.send_pdu(connection, pubsub_itc_fw::WalHeldRequest::message_pdu_id, 0, request);
    }
}

bool SequencerThread::PhaseLinks::write_technical_event(const pubsub_itc_fw_app::TechnicalEvent& event) {
    return owner_.write_own_encoded_command(event, "TechnicalEvent");
}

bool SequencerThread::PhaseLinks::write_trading_schedule(const pubsub_itc_fw_app::TradingSchedule& schedule) {
    // A record, not a command: no engine applies the schedule, so it is not sent to the matching engine as an order is.
    return owner_.write_own_encoded_record(schedule, "TradingSchedule");
}

int64_t SequencerThread::PhaseLinks::write_firm_shares_for_the_day(int32_t trading_day) {
    if (!owner_.firm_shares_.has_value()) {
        return -1;
    }
    std::vector<pubsub_itc_fw_app::FirmShareEntry> firms;
    std::vector<pubsub_itc_fw_app::CompIdFirmEntry> comp_ids;
    owner_.firm_shares_->fill_record(firms, comp_ids);
    pubsub_itc_fw_app::FirmSharesForTheDay record{};
    record.trading_day = trading_day;
    record.firms = pubsub_itc_fw_app::ListView<pubsub_itc_fw_app::FirmShareEntry>{firms.data(), firms.size()};
    record.comp_ids = pubsub_itc_fw_app::ListView<pubsub_itc_fw_app::CompIdFirmEntry>{comp_ids.data(), comp_ids.size()};
    const int64_t seq_no = owner_.replicated_wal().next_seq_no();
    // A record, not a command: no engine applies it. Written once a day, so the copies of the lists cost nothing that matters.
    return owner_.write_own_encoded_record(record, "FirmSharesForTheDay") ? seq_no : 0;
}

bool SequencerThread::HaltLinks::voided_already(int64_t seq_no) const {
    return owner_.venue_state_.voids().voiding(seq_no, fix_common::VoidedKind::cancel) != nullptr;
}

CommandInRecord SequencerThread::HaltLinks::command_in_wal_at(int64_t seq_no, bool& found) {
    return owner_.command_in_wal_at(seq_no, found);
}

bool SequencerThread::HaltLinks::write_technical_event(const pubsub_itc_fw_app::TechnicalEvent& event) {
    return owner_.write_own_encoded_command(event, "TechnicalEvent");
}

bool SequencerThread::HaltLinks::write_void_commands(const pubsub_itc_fw_app::VoidCommands& command) {
    return owner_.write_own_encoded_command(command, "VoidCommands");
}

bool SequencerThread::HaltLinks::write_cancel_book(const pubsub_itc_fw_app::CancelBook& command) {
    return owner_.write_own_encoded_command(command, "CancelBook");
}

void SequencerThread::HaltLinks::send_voids(const pubsub_itc_fw::ConnectionID& connection) {
    owner_.send_voided_commands(connection);
}

void SequencerThread::release_held_orders_through(int64_t acknowledged_seq_no) {
    orders_.release_to_leading_engine(acknowledged_seq_no);
    serving_.send_released_to_follower_engines(orders_.released_through());
}

void SequencerThread::OrderLinks::send_orders_that_waited_in_the_wal(int64_t first) {
    const pubsub_itc_fw::ConnectionID engine = owner_.engine_routing_.active();
    if (!owner_.serving_.being_caught_up(engine)) {
        PUBSUB_LOG(owner_.get_logger(), pubsub_itc_fw::FwLogLevel::Info,
                   "SequencerThread: orders from {} waited in the log -- the reading thread sends them to the matching engine on connection {}", first,
                   engine.get_value());
        owner_.report(pubsub_itc_fw_app::EngineServedFromWal{engine.get_value(), first - 1});
        owner_.serving_.serve_engine(engine, first - 1, ServingWalFollowers::EngineServing{});
    }
}

void SequencerThread::check_engine_absence() {
    if (!replicated_wal_.has_value()) {
        return;
    }
    presence_.check_absence(config_.wall_clock->now_ns(), std::chrono::steady_clock::now());
}

template <typename Command> bool SequencerThread::write_own_encoded_command(const Command& command, const char* name) {
    // Measured, then encoded into a buffer of the size measured.
    size_t bytes_written = 0;
    size_t bytes_needed = 0;
    static_cast<void>(pubsub_itc_fw_app::encode(command, nullptr, 0, bytes_written, bytes_needed));
    std::vector<uint8_t> bytes(bytes_needed);
    if (!pubsub_itc_fw_app::encode(command, bytes.data(), bytes.size(), bytes_written, bytes_needed)) {
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Error, "SequencerThread: a {} needs {} bytes and could not be encoded", name, bytes_needed);
        return false;
    }
    return write_own_command(static_cast<int16_t>(Command::message_pdu_id), bytes.data(), bytes_written);
}

template <typename Record> bool SequencerThread::write_own_encoded_record(const Record& record, const char* name) {
    size_t bytes_written = 0;
    size_t bytes_needed = 0;
    static_cast<void>(pubsub_itc_fw_app::encode(record, nullptr, 0, bytes_written, bytes_needed));
    std::vector<uint8_t> bytes(bytes_needed);
    if (!pubsub_itc_fw_app::encode(record, bytes.data(), bytes.size(), bytes_written, bytes_needed)) {
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Error, "SequencerThread: a {} needs {} bytes and could not be encoded", name, bytes_needed);
        return false;
    }
    if (!venue_state_.trading_day_started()) {
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Error,
                   "SequencerThread: a {} was not written -- the WAL holds no start of day yet, and the start of day is its first record", name);
        return false;
    }
    const int64_t seq = replicated_wal().next_seq_no();
    const int64_t wall_time_ns = config_.wall_clock->now_ns();
    pubsub_itc_fw_app::WalRecord envelope{};
    envelope.seq_no = seq;
    envelope.pdu_id = static_cast<int16_t>(Record::message_pdu_id);
    envelope.payload = pubsub_itc_fw_app::BytesView{bytes.data(), bytes_written};
    envelope.wall_time_ns = wall_time_ns;
    envelope.has_leader_epoch = true;
    envelope.leader_epoch = current_epoch();
    envelope.has_trading_date = true;
    envelope.trading_date = trading_date_to_write();
    append_envelope_to_wal(envelope);
    PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info, "SequencerThread: wrote {} at seq={}", name, seq);
    return true;
}

void SequencerThread::session_ended(const fix_common::SessionIdentity& identity, LoggedOutFlag logged_out) {
    if (role_ != pubsub_itc_fw_app::Role::leader || venue_state_.session_cancels().pending(identity)) {
        return;
    }
    if (!the_venue_accepts_members_commands()) {
        // Before pre-open no member's command has been accepted, so the session has no order to cancel; from the close on,
        // cancelling every order still open belongs to the close (docs/venue/trading_day_plan.md, section 2.4).
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Debug,
                   "SequencerThread: session comp_id='{}' protocol={} ended while the venue accepts no member's command -- no cancel is written for it",
                   identity.comp_id_view(), identity.protocol);
        return;
    }
    const MemberSessions::CancelOnDisconnectApplied applied = sessions_.applied_instruction(identity);
    if (!applied.cancel) {
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info,
                   "SequencerThread: session comp_id='{}' protocol={} ended -- its member did not ask for its orders to be cancelled, so they rest",
                   identity.comp_id_view(), identity.protocol);
        return;
    }
    const int32_t grace = logged_out.is_set() ? 0 : applied.grace_period_seconds;
    PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info,
               "SequencerThread: session comp_id='{}' protocol={} ended{} -- its resting orders are to be cancelled in {} s unless it binds again first",
               identity.comp_id_view(), identity.protocol, logged_out.is_set() ? " with a clean Logout" : "", grace);
    static_cast<void>(
        write_own_encoded_record(pubsub_itc_fw_app::SessionEnded{identity.comp_id_view(), identity.protocol, grace, logged_out.is_set()}, "SessionEnded"));
}

void SequencerThread::session_bound_again(const fix_common::SessionIdentity& identity) {
    // From the close on, a pending cancel is never carried out, so there is nothing to withdraw.
    if (role_ != pubsub_itc_fw_app::Role::leader || !venue_state_.session_cancels().pending(identity) || !the_venue_accepts_members_commands()) {
        return;
    }
    PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info,
               "SequencerThread: session comp_id='{}' protocol={} bound again within its grace period -- its resting orders are not cancelled",
               identity.comp_id_view(), identity.protocol);
    static_cast<void>(write_own_encoded_record(pubsub_itc_fw_app::SessionEndWithdrawn{identity.comp_id_view(), identity.protocol}, "SessionEndWithdrawn"));
}

void SequencerThread::carry_out_due_session_cancels() {
    // From the close on, cancelling every order still open belongs to the close (docs/venue/trading_day_plan.md, section
    // 2.4), so a cancel still pending is not carried out.
    if (role_ != pubsub_itc_fw_app::Role::leader || !replicated_wal_.has_value() || venue_state_.session_cancels().size() == 0 ||
        !the_venue_accepts_members_commands()) {
        return;
    }
    // Collected first: writing each cancel notes its record, which removes the session from what is pending.
    std::vector<fix_common::SessionIdentity> due;
    venue_state_.session_cancels().for_each_due(config_.wall_clock->now_ns(), [&due](const fix_common::SessionIdentity& identity) { due.push_back(identity); });
    for (const fix_common::SessionIdentity& identity : due) {
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info,
                   "SequencerThread: session comp_id='{}' protocol={} did not bind again within its grace period -- cancelling its resting orders",
                   identity.comp_id_view(), identity.protocol);
        const int64_t seq_no = replicated_wal_->next_seq_no();
        // The first command of a session's cancel carries its own number: every order placed by then is cancelled.
        if (write_own_encoded_command(
                pubsub_itc_fw_app::CancelSessionOrders{identity.comp_id_view(), identity.protocol, seq_no, config_.cancel_on_disconnect_orders_per_command},
                "CancelSessionOrders")) {
            report(pubsub_itc_fw_app::SessionCancelWritten{identity.comp_id_view(), identity.protocol, seq_no});
        }
    }
}

void SequencerThread::write_next_session_cancels() {
    if (!venue_state_.session_cancels().next_command_due() || role_ != pubsub_itc_fw_app::Role::leader || !replicated_wal_.has_value() ||
        !the_venue_accepts_members_commands()) {
        return;
    }
    for (const SessionCancelsPending::NextCommand& next : venue_state_.session_cancels().next_commands()) {
        static_cast<void>(
            write_own_encoded_command(pubsub_itc_fw_app::CancelSessionOrders{next.identity.comp_id_view(), next.identity.protocol, next.orders_placed_through,
                                                                             config_.cancel_on_disconnect_orders_per_command},
                                      "CancelSessionOrders"));
    }
}

void SequencerThread::carry_out_due_phase_change() {
    if (role_ != pubsub_itc_fw_app::Role::leader || !replicated_wal_.has_value()) {
        return;
    }
    phase_requests_.scheduled_check(config_.wall_clock->now_ns());
}

void SequencerThread::write_recovery_halt() {
    halts_.recovery_halt();
    presence_.refresh_order_acceptance(std::chrono::steady_clock::now());
}

void SequencerThread::on_raw_socket_message(const pubsub_itc_fw::EventMessage& message) {
    // Only the listener for operators delivers raw bytes to this thread. Every whole request is dealt with, and the bytes
    // of a request not yet whole are left for the next delivery.
    const pubsub_itc_fw::ConnectionID& connection_id = message.connection_id();
    const uint8_t* data = message.payload();
    const auto available = static_cast<int64_t>(message.payload_size());
    constexpr int64_t header_size = sizeof(pubsub_itc_fw::PduHeader);
    // A request is a few dozen bytes; anything much larger is not one.
    constexpr uint32_t largest_request = 4096;
    int64_t consumed = 0;
    while (available - consumed >= header_size) {
        // The header is in network byte order (PduHeader.hpp).
        const uint8_t* header = data + consumed;
        const uint32_t byte_count = (uint32_t{header[0]} << 24) | (uint32_t{header[1]} << 16) | (uint32_t{header[2]} << 8) | uint32_t{header[3]};
        const auto pdu_id = static_cast<int16_t>((uint16_t{header[4]} << 8) | uint16_t{header[5]});
        const uint32_t canary = (uint32_t{header[16]} << 24) | (uint32_t{header[17]} << 16) | (uint32_t{header[18]} << 8) | uint32_t{header[19]};
        if (canary != pubsub_itc_fw::pdu_canary_value || byte_count > largest_request) {
            // Not a stream of requests: everything received is discarded.
            PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Warning,
                       "SequencerThread: operator connection {} sent bytes that are not a request (canary 0x{:08x}, length {}) -- discarding {} byte(s)",
                       connection_id.get_value(), canary, byte_count, available);
            commit_raw_bytes(connection_id, available);
            return;
        }
        if (available - consumed < header_size + static_cast<int64_t>(byte_count)) {
            break;
        }
        const uint8_t* payload = header + header_size;
        if (pdu_id == pubsub_itc_fw_app::OperatorHaltRequest::message_pdu_id) {
            handle_operator_halt_request(connection_id, payload, byte_count);
        } else if (pdu_id == pubsub_itc_fw_app::TradingPhaseRequest::message_pdu_id) {
            handle_trading_phase_request(connection_id, payload, byte_count);
        } else if (pdu_id == pubsub_itc_fw_app::TradingScheduleRequest::message_pdu_id) {
            handle_trading_schedule_request(connection_id, payload, byte_count);
        } else if (pdu_id == pubsub_itc_fw_app::TradingStateQuery::message_pdu_id) {
            handle_trading_state_query(connection_id, payload, byte_count);
        } else if (pdu_id == pubsub_itc_fw_app::FirmShareChangeRequest::message_pdu_id) {
            handle_firm_share_change_request(connection_id, payload, byte_count);
        } else {
            PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Warning,
                       "SequencerThread: operator connection {} sent message pdu_id={}, which is not a request -- ignored", connection_id.get_value(), pdu_id);
        }
        consumed += header_size + static_cast<int64_t>(byte_count);
    }
    if (consumed > 0) {
        commit_raw_bytes(connection_id, consumed);
    }
}

void SequencerThread::handle_operator_halt_request(const pubsub_itc_fw::ConnectionID& connection_id, const uint8_t* payload, size_t size) {
    auto& arena_buffer = decode_arena_buffer();
    pubsub_itc_fw::BumpAllocator arena(arena_buffer.data(), arena_buffer.size());
    size_t arena_bytes_needed = 0;
    size_t bytes_consumed = 0;
    pubsub_itc_fw_app::OperatorHaltRequestView request{};
    if (!pubsub_itc_fw_app::decode(request, payload, size, bytes_consumed, arena, arena_bytes_needed)) {
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Error,
                   "SequencerThread: operator connection {} sent an OperatorHaltRequest that did not decode -- ignored", connection_id.get_value());
        return;
    }
    // Copied, so that nothing logged or answered points into the request's bytes, which are committed once it is dealt with.
    const std::string operator_name(request.operator_name);
    halts_.operator_request(connection_id, operator_name, request.halt);
}

void SequencerThread::handle_firm_share_change_request(const pubsub_itc_fw::ConnectionID& connection_id, const uint8_t* payload, size_t size) {
    using Outcome = pubsub_itc_fw_app::FirmShareChangeOutcome;
    auto& arena_buffer = decode_arena_buffer();
    pubsub_itc_fw::BumpAllocator arena(arena_buffer.data(), arena_buffer.size());
    size_t arena_bytes_needed = 0;
    size_t bytes_consumed = 0;
    pubsub_itc_fw_app::FirmShareChangeRequestView request{};
    if (!pubsub_itc_fw_app::decode(request, payload, size, bytes_consumed, arena, arena_bytes_needed)) {
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Error,
                   "SequencerThread: operator connection {} sent a FirmShareChangeRequest that did not decode -- ignored", connection_id.get_value());
        return;
    }
    // Copied, so that nothing logged or answered points into the request's bytes, which are committed once it is dealt with.
    const std::string operator_name(request.operator_name);
    const std::string firm_id(request.firm_id);
    const std::string reason(request.reason);
    PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Warning,
               "SequencerThread: operator {} asks for firm {}'s share of new orders on trading day {} to become {}, on connection {}, because: {}",
               operator_name, firm_id, request.trading_day, request.new_share, connection_id.get_value(), reason);
    if (role_ != pubsub_itc_fw_app::Role::leader || !replicated_wal_.has_value()) {
        answer_firm_share_change(connection_id, Outcome::NotLeader, 0,
                                 "this sequencer does not lead, so it wrote nothing; the sequencer that leads acts on the request");
        return;
    }
    if (!venue_state_.trading_day_started()) {
        answer_firm_share_change(connection_id, Outcome::TradingDayNotStarted, 0, "the WAL holds no start of day, so there is no day's share to change");
        return;
    }
    if (request.trading_day != venue_state_.trading_phase().trading_day()) {
        answer_firm_share_change(connection_id, Outcome::WrongTradingDay, 0,
                                 fmt::format("the WAL holds trading day {}, not {}; a change for a later day is made in the database",
                                             venue_state_.trading_phase().trading_day(), request.trading_day));
        return;
    }
    if (!firm_shares_.has_value()) {
        answer_firm_share_change(connection_id, Outcome::NoShares, 0,
                                 "this sequencer was started without a file of firms' shares, so there is no share to change");
        return;
    }
    if (reason.find_first_not_of(" \t") == std::string::npos) {
        answer_firm_share_change(connection_id, Outcome::NoReasonGiven, 0,
                                 "no reason was given, and a change of share is recorded with its reason; nothing was written");
        return;
    }
    if (request.new_share <= 0) {
        answer_firm_share_change(connection_id, Outcome::NotPositive, 0,
                                 fmt::format("a share of {} is not above zero; nothing was written", request.new_share));
        return;
    }
    const std::optional<int64_t> old_share = firm_shares_->share_of(firm_id);
    if (!old_share.has_value()) {
        answer_firm_share_change(connection_id, Outcome::UnknownFirm, 0, fmt::format("the day's shares name no firm {}; nothing was written", firm_id));
        return;
    }
    const int64_t total_after = firm_shares_->total_of_shares() - *old_share + request.new_share;
    if (total_after > room_for_firm_shares()) {
        answer_firm_share_change(connection_id, Outcome::SharesWouldNotFit, 0,
                                 fmt::format("with firm {} at {}, the firms' shares would add up to {} new orders a day, more than the {} the record of "
                                             "command identifiers allows; nothing was written",
                                             firm_id, request.new_share, total_after, room_for_firm_shares()));
        return;
    }
    pubsub_itc_fw_app::FirmShareChanged record{};
    record.trading_day = request.trading_day;
    record.firm_id = firm_id;
    record.old_share = *old_share;
    record.new_share = request.new_share;
    record.operator_name = operator_name;
    record.reason = reason;
    const int64_t seq_no = replicated_wal_->next_seq_no();
    // Applied as the record is noted, as every other sequencer applies it, so that the share changes from the record on.
    if (!write_own_encoded_record(record, "FirmShareChanged")) {
        answer_firm_share_change(connection_id, Outcome::NotWritten, 0, "the FirmShareChanged could not be written, so the share is as it was");
        return;
    }
    answer_firm_share_change(connection_id, Outcome::Changed, seq_no,
                             fmt::format("firm {}'s share of new orders for trading day {} is {}, was {}, from the FirmShareChanged at seq={}", firm_id,
                                         request.trading_day, request.new_share, *old_share, seq_no));
}

void SequencerThread::answer_firm_share_change(const pubsub_itc_fw::ConnectionID& connection_id, pubsub_itc_fw_app::FirmShareChangeOutcome outcome,
                                               int64_t seq_no, const std::string& explanation) {
    PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Warning, "SequencerThread: firm share change: {} -- {}", pubsub_itc_fw_app::to_string(outcome),
               explanation);
    pubsub_itc_fw_app::FirmShareChangeAnswer answer{};
    answer.outcome = outcome;
    answer.record_seq_no = seq_no;
    answer.explanation = explanation;
    send_operator_answer(connection_id, answer, "FirmShareChangeAnswer");
}

void SequencerThread::handle_trading_phase_request(const pubsub_itc_fw::ConnectionID& connection_id, const uint8_t* payload, size_t size) {
    auto& arena_buffer = decode_arena_buffer();
    pubsub_itc_fw::BumpAllocator arena(arena_buffer.data(), arena_buffer.size());
    size_t arena_bytes_needed = 0;
    size_t bytes_consumed = 0;
    pubsub_itc_fw_app::TradingPhaseRequestView request{};
    if (!pubsub_itc_fw_app::decode(request, payload, size, bytes_consumed, arena, arena_bytes_needed)) {
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Error,
                   "SequencerThread: operator connection {} sent a TradingPhaseRequest that did not decode -- ignored", connection_id.get_value());
        return;
    }
    // Copied, so that nothing logged or answered points into the request's bytes, which are committed once it is dealt with.
    const std::string operator_name(request.operator_name);
    phase_requests_.request(connection_id, operator_name, request.trading_day, request.requested_phase, scheduled_phases(request.schedule));
}

void SequencerThread::handle_trading_schedule_request(const pubsub_itc_fw::ConnectionID& connection_id, const uint8_t* payload, size_t size) {
    auto& arena_buffer = decode_arena_buffer();
    pubsub_itc_fw::BumpAllocator arena(arena_buffer.data(), arena_buffer.size());
    size_t arena_bytes_needed = 0;
    size_t bytes_consumed = 0;
    pubsub_itc_fw_app::TradingScheduleRequestView request{};
    if (!pubsub_itc_fw_app::decode(request, payload, size, bytes_consumed, arena, arena_bytes_needed)) {
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Error,
                   "SequencerThread: operator connection {} sent a TradingScheduleRequest that did not decode -- ignored", connection_id.get_value());
        return;
    }
    const std::string operator_name(request.operator_name);
    phase_requests_.schedule_request(connection_id, operator_name, request.trading_day, scheduled_phases(request.entries));
}

void SequencerThread::handle_trading_state_query(const pubsub_itc_fw::ConnectionID& connection_id, const uint8_t* payload, size_t size) {
    auto& arena_buffer = decode_arena_buffer();
    pubsub_itc_fw::BumpAllocator arena(arena_buffer.data(), arena_buffer.size());
    size_t arena_bytes_needed = 0;
    size_t bytes_consumed = 0;
    pubsub_itc_fw_app::TradingStateQueryView query{};
    if (!pubsub_itc_fw_app::decode(query, payload, size, bytes_consumed, arena, arena_bytes_needed)) {
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Error,
                   "SequencerThread: operator connection {} sent a TradingStateQuery that did not decode -- ignored", connection_id.get_value());
        return;
    }
    const std::string operator_name(query.operator_name);
    phase_requests_.state_query(connection_id, operator_name);
}

void SequencerThread::PhaseLinks::answer(const pubsub_itc_fw::ConnectionID& connection, const pubsub_itc_fw_app::TradingScheduleAnswer& answer) {
    owner_.send_operator_answer(connection, answer, "TradingScheduleAnswer");
}

void SequencerThread::PhaseLinks::answer(const pubsub_itc_fw::ConnectionID& connection, const pubsub_itc_fw_app::TradingPhaseAnswer& answer) {
    owner_.send_operator_answer(connection, answer, "TradingPhaseAnswer");
}

void SequencerThread::HaltLinks::answer_operator(const pubsub_itc_fw::ConnectionID& connection_id, pubsub_itc_fw_app::OperatorHaltOutcome outcome,
                                                 int64_t technical_event_seq_no, const std::string& explanation) {
    pubsub_itc_fw_app::OperatorHaltAnswer answer{};
    answer.outcome = outcome;
    answer.halted = owner_.venue_state_.trading_halt().halted();
    answer.technical_event_seq_no = technical_event_seq_no;
    answer.explanation = explanation;
    owner_.send_operator_answer(connection_id, answer, "OperatorHaltAnswer");
}

template <typename Answer>
void SequencerThread::send_operator_answer(const pubsub_itc_fw::ConnectionID& connection_id, const Answer& answer, const char* name) {
    // Encoded after a header of the size the framework puts in front of every message.
    constexpr size_t header_size = sizeof(pubsub_itc_fw::PduHeader);
    std::vector<uint8_t> bytes(header_size + pubsub_itc_fw_app::encoded_size(answer));
    size_t bytes_written = 0;
    size_t bytes_needed = 0;
    if (!pubsub_itc_fw_app::encode(answer, bytes.data() + header_size, bytes.size() - header_size, bytes_written, bytes_needed)) {
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Error, "SequencerThread: an {} needs {} bytes and could not be encoded", name, bytes_needed);
        return;
    }
    // The header in network byte order (PduHeader.hpp): length, message id, version, then zeros but for the canary.
    const auto byte_count = static_cast<uint32_t>(bytes_written);
    const auto pdu_id = static_cast<uint16_t>(Answer::message_pdu_id);
    bytes[0] = static_cast<uint8_t>(byte_count >> 24);
    bytes[1] = static_cast<uint8_t>(byte_count >> 16);
    bytes[2] = static_cast<uint8_t>(byte_count >> 8);
    bytes[3] = static_cast<uint8_t>(byte_count);
    bytes[4] = static_cast<uint8_t>(pdu_id >> 8);
    bytes[5] = static_cast<uint8_t>(pdu_id);
    bytes[6] = 1;
    bytes[16] = static_cast<uint8_t>(pubsub_itc_fw::pdu_canary_value >> 24);
    bytes[17] = static_cast<uint8_t>(pubsub_itc_fw::pdu_canary_value >> 16);
    bytes[18] = static_cast<uint8_t>(pubsub_itc_fw::pdu_canary_value >> 8);
    bytes[19] = static_cast<uint8_t>(pubsub_itc_fw::pdu_canary_value);
    send_raw(connection_id, bytes.data(), static_cast<uint32_t>(header_size + bytes_written));
}

void SequencerThread::handle_void_request(const pubsub_itc_fw::ConnectionID& connection_id, const pubsub_itc_fw::EventMessage& message) {
    auto& arena_buffer = decode_arena_buffer();
    pubsub_itc_fw::BumpAllocator arena(arena_buffer.data(), arena_buffer.size());
    size_t arena_bytes_needed = 0;
    size_t bytes_consumed = 0;
    pubsub_itc_fw_app::VoidRequestView request{};
    if (!pubsub_itc_fw_app::decode(request, message.payload(), static_cast<size_t>(message.payload_size()), bytes_consumed, arena, arena_bytes_needed)) {
        PUBSUB_LOG_STR(get_logger(), pubsub_itc_fw::FwLogLevel::Error, "SequencerThread: failed to decode VoidRequest -- dropping");
        return;
    }
    halts_.void_request(connection_id, request.instance_id, request.seq_no);
}

void SequencerThread::HaltLinks::decline_void(const pubsub_itc_fw::ConnectionID& connection, int64_t seq_no, pubsub_itc_fw_app::VoidDeclinedReason reason) {
    owner_.send_pdu(connection, pubsub_itc_fw_app::VoidDeclined::message_pdu_id, 0, pubsub_itc_fw_app::VoidDeclined{seq_no, reason});
}

CommandInRecord SequencerThread::command_in_wal_at(int64_t seq_no, bool& found) {
    found = false;
    if (seq_no <= 0 || seq_no > replicated_wal().last_seq_no()) {
        return CommandInRecord::OtherRecord;
    }
    try {
        pubsub_itc_fw::WalCursor cursor;
        cursor.open(config_.wal_directory, replicated_wal().wal().scan_start_for(seq_no));
        int64_t record_id = 0;
        const uint8_t* payload = nullptr;
        size_t size = 0;
        while (cursor.read_next(record_id, payload, size)) {
            if (record_id < seq_no) {
                continue;
            }
            if (record_id > seq_no) {
                break;
            }
            found = true;
            const std::optional<pubsub_itc_fw::WalEntryContents> contents = pubsub_itc_fw::read_wal_entry_contents(payload, size);
            return contents.has_value() ? command_in_record(*contents, decode_arena_buffer()) : CommandInRecord::NotDecodable;
        }
    } catch (const std::exception& error) {
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Error, "SequencerThread: reading the WAL for command seq={} failed: {}", seq_no, error.what());
    }
    return CommandInRecord::OtherRecord;
}

bool SequencerThread::write_own_command(int16_t inner_pdu_id, const uint8_t* bytes, size_t size) {
    if (size > HeldOrder::own_payload_capacity) {
        throw pubsub_itc_fw::PreconditionAssertion("SequencerThread::write_own_command: the command is larger than a held command can carry", __FILE__,
                                                   __LINE__);
    }
    // The start of day is the first record of the trading day's WAL; until it is written, it is the only command written.
    if (!venue_state_.trading_day_started() && inner_pdu_id != static_cast<int16_t>(pubsub_itc_fw_app::TechnicalEvent::message_pdu_id)) {
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Error,
                   "SequencerThread: command inner_pdu_id={} was not written -- the WAL holds no start of day yet, and the start of day is its first record",
                   inner_pdu_id);
        return false;
    }
    const int64_t seq = replicated_wal().next_seq_no();
    const int64_t wall_time_ns = config_.wall_clock->now_ns();
    pubsub_itc_fw_app::WalRecord envelope{};
    envelope.seq_no = seq;
    envelope.pdu_id = inner_pdu_id;
    envelope.payload = pubsub_itc_fw_app::BytesView{bytes, size};
    envelope.wall_time_ns = wall_time_ns;
    envelope.has_leader_epoch = true;
    envelope.leader_epoch = current_epoch();
    envelope.has_trading_date = true;
    envelope.trading_date = trading_date_to_write();
    stamp_reports_forwarded_through(envelope);
    append_envelope_to_wal(envelope);
    PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info, "SequencerThread: wrote command inner_pdu_id={} at seq={}", inner_pdu_id, seq);

    // Sent to the engine as an order is, once committed and while an engine leads, and never ahead of an order already
    // waiting.
    if (orders_.held_orders_wait_on_the_follower()) {
        replicated_wal().follower_too_far_behind("its storage for orders waiting on the follower is full", std::chrono::steady_clock::now());
    }
    orders_.hold_own_command(envelope, bytes, size);
    release_held_orders_through(replicated_wal().committed_through());
    return true;
}

int32_t SequencerThread::trading_date_to_write() const {
    return venue_state_.trading_day_started() ? venue_state_.trading_day() : config_.trading_day;
}

std::optional<ReportInWal> SequencerThread::first_report_answering(const pubsub_itc_fw::CommandInWal& command) {
    const int64_t command_seq_no = command.record_id;
    // The WAL remembers where the first answer to each recent command is, and a command sent again is almost always
    // recent, so the WAL is searched only when it cannot say (docs/bug_list.md, BUG-0260).
    const pubsub_itc_fw::RecentAnswers::Lookup known = replicated_wal().first_answer_to(command_seq_no);
    if (known.kind == pubsub_itc_fw::RecentAnswers::Kind::none_yet) {
        return std::nullopt;
    }
    if (known.kind == pubsub_itc_fw::RecentAnswers::Kind::found) {
        // Only a committed report: one written later is forwarded by the ordinary path once it is committed.
        if (known.answer_seq_no > replicated_wal_->committed_through()) {
            return std::nullopt;
        }
        return report_at(known.answer_seq_no, known.position, command_seq_no);
    }
    // Only committed records: a report written later is forwarded by the ordinary path once it is committed.
    const int64_t read_through = std::min(replicated_wal_->committed_through(), command_seq_no + reports_read_for_an_answer_at_most);
    if (read_through <= command_seq_no) {
        return std::nullopt;
    }
    try {
        // From the command's own record when its position is known, reading only the pages that hold the records read,
        // since the report is normally a few records later. Otherwise from the start of the segment that holds the
        // command, which may mean reading most of the segment, so the whole segment is read ahead.
        pubsub_itc_fw::WalCursor cursor;
        if (command.position.has_value()) {
            cursor.open(config_.wal_directory, *command.position, pubsub_itc_fw::WalCursor::ReadAhead::pages_read_only);
        } else {
            cursor.open(config_.wal_directory, replicated_wal_->wal().scan_start_for(command_seq_no + 1));
        }
        return find_report_answering(cursor, command_seq_no, read_through);
    } catch (const std::exception& error) {
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Warning,
                   "SequencerThread: reading the WAL forward from record {} for the report answering it failed: {} -- the command is answered by the "
                   "matching engine, as when the WAL holds no report of it",
                   command_seq_no, error.what());
    }
    return std::nullopt;
}

std::optional<ReportInWal> SequencerThread::report_at(int64_t report_seq_no, const pubsub_itc_fw::WalPosition& position, int64_t command_seq_no) {
    try {
        pubsub_itc_fw::WalCursor cursor;
        cursor.open(config_.wal_directory, position, pubsub_itc_fw::WalCursor::ReadAhead::pages_read_only);
        int64_t record_id = 0;
        const uint8_t* payload = nullptr;
        size_t size = 0;
        if (!cursor.read_next(record_id, payload, size) || record_id != report_seq_no) {
            PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Warning,
                       "SequencerThread: record {} was noted as answering command {}, but is not where it was noted (segment {}, byte {}) -- the "
                       "command is answered by the matching engine",
                       report_seq_no, command_seq_no, position.segment, position.offset);
            return std::nullopt;
        }
        const std::optional<pubsub_itc_fw::WalEntryContents> contents = pubsub_itc_fw::read_wal_entry_contents(payload, size);
        if (!contents.has_value() || contents->size == 0) {
            return std::nullopt;
        }
        // An arena of its own: the command being answered was decoded into the thread's decode arena, and its fields may
        // point into it.
        pubsub_itc_fw::BumpAllocator arena(report_arena_buffer_.data(), report_arena_buffer_.size());
        size_t consumed = 0;
        size_t needed = 0;
        pubsub_itc_fw_app::WalRecordView stored{};
        if (!pubsub_itc_fw_app::decode(stored, contents->bytes, contents->size, consumed, arena, needed) ||
            stored.pdu_id != static_cast<int16_t>(pubsub_itc_fw_app::PduId::PduIdTag::ExecutionReport) || !stored.has_answers_seq_no ||
            stored.answers_seq_no != command_seq_no) {
            PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Warning,
                       "SequencerThread: record {} was noted as answering command {}, but does not -- the command is answered by the matching engine",
                       report_seq_no, command_seq_no);
            return std::nullopt;
        }
        return ReportInWal{record_id, std::vector<uint8_t>(stored.payload.data, stored.payload.data + stored.payload.size)};
    } catch (const std::exception& error) {
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Warning,
                   "SequencerThread: reading record {}, the report answering command {}, failed: {} -- the command is answered by the matching engine",
                   report_seq_no, command_seq_no, error.what());
    }
    return std::nullopt;
}

bool SequencerThread::answer_from_wal(const pubsub_itc_fw_app::WalRecordView& inbound, const pubsub_itc_fw::CommandInWal& command) {
    const int64_t command_seq_no = command.record_id;
    const std::optional<ReportInWal> found = first_report_answering(command);
    if (!found.has_value()) {
        // The engine has not applied the command yet, or applies it after the change of leader, and its report
        // comes by the ordinary path; or the command is sent from the WAL to an engine that never received it.
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Debug,
                   "SequencerThread: command ClOrdID={} from comp_id='{}' sent again -- the WAL holds no report of record {} within {} records, so "
                   "the matching engine answers it",
                   inbound.cl_ord_id, inbound.sender_comp_id, command_seq_no, reports_read_for_an_answer_at_most);
        return false;
    }
    const int16_t protocol = inbound.has_origin_gateway_id ? inbound.origin_gateway_id : gateway_ids::default_when_absent;
    const fix_common::SessionIdentity identity = fix_common::SessionIdentity::make(inbound.sender_comp_id, protocol);
    // Where the member's session is now, which after a change of gateway may not be where the command came from.
    const fix_common::SessionDestination* destination = sessions_.destination(identity);
    if (destination == nullptr) {
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info,
                   "SequencerThread: command ClOrdID={} from comp_id='{}' sent again is answered by record {} of the WAL, but the session is not bound "
                   "to any gateway -- the report is not sent",
                   inbound.cl_ord_id, inbound.sender_comp_id, found->report_seq_no);
        return false;
    }
    pubsub_itc_fw_app::WalRecord envelope{};
    envelope.seq_no = found->report_seq_no;
    envelope.pdu_id = static_cast<int16_t>(pubsub_itc_fw_app::PduId::PduIdTag::ExecutionReport);
    envelope.payload = pubsub_itc_fw_app::BytesView{found->payload.data(), found->payload.size()};
    envelope.has_gateway_session_connection_id = true;
    envelope.gateway_session_connection_id = destination->connection_id;
    envelope.has_origin_gateway_id = true;
    envelope.origin_gateway_id = protocol;
    envelope.has_gateway_instance_id = true;
    envelope.gateway_instance_id = destination->instance;
    envelope.has_sender_comp_id = true;
    envelope.sender_comp_id = inbound.sender_comp_id;
    // The gateway marks its copy of the command answered by its comp id and ClOrdID.
    envelope.has_cl_ord_id = true;
    envelope.cl_ord_id = inbound.cl_ord_id;
    // The member may have had this report already, from the leader before this one.
    envelope.poss_resend = true;
    // Not timed: the report says nothing about how long the order path takes.
    const bool is_new_order_ack = false;
    // Sent again from the WAL, so it has no place in the engine's reports.
    reports_.send_to_gateway(protocol, destination->instance, 0, envelope, is_new_order_ack, std::nullopt);
    PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info,
               "SequencerThread: command ClOrdID={} from comp_id='{}' sent again is answered by the report the WAL holds as record {}, forwarded "
               "again marked as a possible repeat",
               inbound.cl_ord_id, inbound.sender_comp_id, found->report_seq_no);
    report(pubsub_itc_fw_app::ReportSentFromWal{inbound.sender_comp_id, protocol, inbound.cl_ord_id, command_seq_no, found->report_seq_no});
    return true;
}

void SequencerThread::stamp_reports_forwarded_through(pubsub_itc_fw_app::WalRecord& envelope) const {
    const std::optional<EngineReportPosition> through = reports_.forwarded_through();
    envelope.has_reports_forwarded_through_epoch = through.has_value();
    envelope.reports_forwarded_through_epoch = through.has_value() ? through->epoch : 0;
    envelope.has_reports_forwarded_through_number = through.has_value();
    envelope.reports_forwarded_through_number = through.has_value() ? through->number : 0;
}

void SequencerThread::handle_engine_position(const pubsub_itc_fw::ConnectionID& connection_id, const pubsub_itc_fw::EventMessage& message) {
    auto& arena_buffer = decode_arena_buffer();
    pubsub_itc_fw::BumpAllocator arena(arena_buffer.data(), arena_buffer.size());
    arena.reset();
    size_t arena_bytes_needed = 0;
    size_t bytes_consumed = 0;
    pubsub_itc_fw_app::EnginePositionView view{};
    if (!pubsub_itc_fw_app::decode(view, message.payload(), static_cast<size_t>(message.payload_size()), bytes_consumed, arena, arena_bytes_needed)) {
        PUBSUB_LOG_STR(get_logger(), pubsub_itc_fw::FwLogLevel::Error, "SequencerThread: failed to decode EnginePosition -- dropping");
        return;
    }
    for (int64_t instance = 1; instance <= 2; ++instance) {
        if (connection_id == engine_routing_.connection_of(instance) && view.process_started_ns != 0) {
            engine_process_started_ns_[static_cast<size_t>(instance - 1)] = view.process_started_ns;
        }
    }
    if (view.request_id >= follower_request_ids_from) {
        if (connection_id == judged_follower_) {
            const int64_t arrived_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
            stalled_follower_.answer(view.request_id - follower_request_ids_from, StalledEngineRule::Position{view.highest_applied, 0, 0, 0}, arrived_ns);
        }
        return;
    }
    if (view.request_id >= withdrawal_request_ids_from) {
        consider_withdrawal(view);
        return;
    }
    if (view.request_id >= stall_request_ids_from) {
        // Asked to judge whether the engine works: only an answer from the engine being judged counts.
        if (connection_id == judged_engine_) {
            leading_engine_applied_ = view.highest_applied;
            const int64_t arrived_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
            stalled_engine_.answer(
                view.request_id - stall_request_ids_from,
                StalledEngineRule::Position{view.highest_applied, view.reports_sent_epoch, view.reports_sent_through, view.reports_held_for_leading_sequencer},
                arrived_ns);
        }
        return;
    }
    if (view.request_id >= phase_request_ids_from) {
        // Asked for a phase request: only the engine orders are routed to answers for the venue.
        if (connection_id == engine_routing_.active()) {
            phase_requests_.engine_position(
                view.highest_applied,
                TradingPhaseRequests::EngineReports{EngineReportPosition{view.reports_sent_epoch, view.reports_sent_through}, view.reports_held});
        }
        return;
    }
    orders_.engine_position(view.request_id, view.highest_applied);
}

void SequencerThread::release_orders_that_waited_for_the_engine() {
    // The orders that arrived meanwhile now go the way they would have gone: once their records are
    // committed, which may already be the case.
    release_held_orders_through(replicated_wal().committed_through());
}

void SequencerThread::publish_released_position() {
    if (replicated_wal_.has_value()) {
        wal_positions_.publish_released(orders_.released_through());
    }
}

bool SequencerThread::an_engine_takes_orders() const {
    return an_engine_takes_orders_unjudged() && !routed_engine_judged_stopped();
}

bool SequencerThread::an_engine_takes_orders_unjudged() const {
    if (!engine_routing_.active_is_known_to_lead() || serving_.follows_the_wal(engine_routing_.active())) {
        return false;
    }
    // An engine being caught up to lead is sent the held orders live once it has been handed over, so that its reports
    // of them are first reports and not possible repeats. One being sent orders that waited in the log already leads.
    return !serving_.caught_up_on_its_request(engine_routing_.active());
}

bool SequencerThread::routed_engine_judged_stopped() const {
    return engine_judged_stopped_ && judged_engine_.is_valid() && judged_engine_ == engine_routing_.active();
}

void SequencerThread::note_command_sent_to_engine(const pubsub_itc_fw::ConnectionID& connection, const pubsub_itc_fw_app::WalRecord& envelope) {
    // Only the commands an engine applies, which are the ones that move the position it answers with: a record it passes
    // over would leave it looking as though it had work it never does.
    const int16_t pdu_id = envelope.pdu_id;
    const bool applied_by_an_engine = pdu_id == static_cast<int16_t>(pubsub_itc_fw_app::PduId::PduIdTag::NewOrderSingle) ||
                                      pdu_id == static_cast<int16_t>(pubsub_itc_fw_app::PduId::PduIdTag::OrderCancelRequest) ||
                                      pdu_id == static_cast<int16_t>(pubsub_itc_fw_app::CancelBook::message_pdu_id) ||
                                      pdu_id == static_cast<int16_t>(pubsub_itc_fw_app::TechnicalEvent::message_pdu_id) ||
                                      pdu_id == static_cast<int16_t>(pubsub_itc_fw_app::VoidCommands::message_pdu_id) ||
                                      pdu_id == static_cast<int16_t>(pubsub_itc_fw_app::CancelSessionOrders::message_pdu_id);
    if (!applied_by_an_engine) {
        return;
    }
    if (connection != highest_command_sent_to_) {
        highest_command_sent_to_ = connection;
        highest_command_sent_ = 0;
    }
    if (envelope.seq_no > highest_command_sent_) {
        highest_command_sent_ = envelope.seq_no;
    }
}

bool SequencerThread::unread_from_engines() const {
    if (report_reading_paused_) {
        return true;
    }
    // Every engine's connection for reports, not only the judged engine's: which is which is not recorded, and counting
    // the other one too can only put a judgement off, never bring one about.
    return std::any_of(report_connections_.begin(), report_connections_.end(),
                       [&](const pubsub_itc_fw::ConnectionID& connection) { return messages_waiting(connection) > 0; });
}

void SequencerThread::report_round_without_progress(int64_t now_ns) {
    const StalledEngineRule::RoundJudged& round = stalled_engine_.last_round_judged();
    constexpr int64_t nanoseconds_per_millisecond = 1'000'000;
    report(pubsub_itc_fw_app::EngineRoundWithoutProgress{stalled_engine_.applying_without_progress_ns(now_ns) / nanoseconds_per_millisecond,
                                                         stalled_engine_.sending_without_progress_ns(now_ns) / nanoseconds_per_millisecond,
                                                         round.gap_since_previous_ns / nanoseconds_per_millisecond, round.answered,
                                                         round.answer_delay_ns / nanoseconds_per_millisecond, round.answer.highest_applied,
                                                         round.answer.reports_sent_epoch, round.answer.reports_sent_through, round.answer.reports_held,
                                                         round.highest_sent, round.unread_from_engine, round.ended_after_ns / nanoseconds_per_millisecond});
}

void SequencerThread::say_engine_may_not_lead(int64_t engine_instance) {
    if (engine_instance != 1 && engine_instance != 2) {
        return;
    }
    // Numbered within this leadership, so that a late copy of an earlier statement cannot undo a later one.
    if (statement_about_engine_epoch_ != current_epoch()) {
        statement_about_engine_epoch_ = current_epoch();
        statement_about_engine_number_ = 0;
        engines_said_may_not_lead_ = pubsub_itc_fw::InstancesBarredFromLeading{};
    }
    // Added to whatever this leadership has already said: an engine judged stopped before stays barred, so that when both
    // have stopped, neither leads and trading halts by the limit on automatic recovery.
    (engine_instance == 1 ? engines_said_may_not_lead_.first : engines_said_may_not_lead_.second) = true;
    barred_engines_[static_cast<size_t>(engine_instance - 1)] =
        BarredEngine{engine_process_started_ns_[static_cast<size_t>(engine_instance - 1)], engine_routing_.connection_of(engine_instance), 0};
    ++statement_about_engine_number_;
    PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Error,
               "SequencerThread: saying that matching engine instance {} may not lead{} (statement {} at epoch {}), to both arbiters and the engines, so "
               "that its lease runs out",
               engine_instance, engines_said_may_not_lead_.first && engines_said_may_not_lead_.second ? ", and so that neither engine may" : "",
               statement_about_engine_number_, statement_about_engine_epoch_);
    send_statement_about_engine();
}

void SequencerThread::send_statement_about_engine() {
    // Sent while this leadership has made a statement, even once it bars nothing, so that a withdrawal reaches every holder.
    if (statement_about_engine_number_ == 0) {
        return;
    }
    // A statement lasts only for the leadership that made it: once this instance no longer leads in it, a new leadership
    // starts with none, and judges afresh.
    if (role_ != pubsub_itc_fw_app::Role::leader || statement_about_engine_epoch_ != current_epoch()) {
        engines_said_may_not_lead_ = pubsub_itc_fw::InstancesBarredFromLeading{};
        statement_about_engine_number_ = 0;
        return;
    }
    pubsub_itc_fw::StatementFromAnotherPair statement{};
    statement.maker_pair_id = fix_common::pair_id_of(pubsub_itc_fw_app::ComponentGroup::sequencer);
    statement.maker_instance_id = config_.instance_id;
    statement.maker_epoch = statement_about_engine_epoch_;
    statement.number = statement_about_engine_number_;
    statement.pair_id = fix_common::pair_id_of(pubsub_itc_fw_app::ComponentGroup::matching_engine);
    statement.first_may_not_lead = engines_said_may_not_lead_.first;
    statement.second_may_not_lead = engines_said_may_not_lead_.second;
    for (const pubsub_itc_fw::ConnectionID& connection :
         {arbiter_primary_connection_id_, arbiter_secondary_connection_id_, engine_routing_.active(), engine_routing_.standby()}) {
        if (connection.is_valid()) {
            send_pdu(connection, pubsub_itc_fw::StatementFromAnotherPair::message_pdu_id, 0, statement);
        }
    }
}

void SequencerThread::ask_barred_engines() {
    if (statement_about_engine_number_ == 0 || role_ != pubsub_itc_fw_app::Role::leader) {
        return;
    }
    for (int64_t instance = 1; instance <= 2; ++instance) {
        if (!engines_said_may_not_lead_.contains(instance)) {
            continue;
        }
        const pubsub_itc_fw::ConnectionID connection = engine_routing_.connection_of(instance);
        if (!connection.is_valid()) {
            continue;
        }
        BarredEngine& barred = barred_engines_[static_cast<size_t>(instance - 1)];
        barred.request_id = withdrawal_request_ids_from + ++next_withdrawal_request_id_;
        pubsub_itc_fw_app::EnginePositionQuery query{};
        query.request_id = barred.request_id;
        query.answer_while_following = true;
        send_pdu(connection, pubsub_itc_fw_app::EnginePositionQuery::message_pdu_id, 0, query);
    }
}

void SequencerThread::consider_withdrawal(const pubsub_itc_fw_app::EnginePositionView& answer) {
    if (role_ != pubsub_itc_fw_app::Role::leader) {
        return;
    }
    for (int64_t instance = 1; instance <= 2; ++instance) {
        const BarredEngine& barred = barred_engines_[static_cast<size_t>(instance - 1)];
        // Only the answer to the latest question asked of that engine counts, so that a late answer cannot withdraw a
        // statement made since.
        if (!engines_said_may_not_lead_.contains(instance) || answer.request_id != barred.request_id) {
            continue;
        }
        if (!BarredEngineRule::may_lead_again(
                instance, BarredEngineRule::Barred{barred.process_started_ns, barred.connection},
                BarredEngineRule::Now{answer.leads, answer.process_started_ns, engine_routing_.connection_of(instance), engine_routing_.announced_leader()})) {
            return;
        }
        const int64_t other = instance == 1 ? 2 : 1;
        (instance == 1 ? engines_said_may_not_lead_.first : engines_said_may_not_lead_.second) = false;
        ++statement_about_engine_number_;
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info,
                   "SequencerThread: matching engine instance {} answers from a new process (started at {} ns, the one barred at {} ns) and instance {} "
                   "leads -- saying it may lead again (statement {} at epoch {})",
                   instance, answer.process_started_ns, barred.process_started_ns, other, statement_about_engine_number_, statement_about_engine_epoch_);
        report(pubsub_itc_fw_app::EngineMayLeadAgain{instance, barred.process_started_ns, answer.process_started_ns, other});
        send_statement_about_engine();
        return;
    }
}

int64_t SequencerThread::following_engine_instance() const {
    const int64_t leader = engine_routing_.announced_leader();
    if (leader == 1) {
        return 2;
    }
    if (leader == 2) {
        return 1;
    }
    return 0;
}

void SequencerThread::report_gateway_outages() {
    for (const GatewayOutageRule::Report& outage : gateway_outage_.check(std::chrono::steady_clock::now())) {
        const std::string_view protocol = outage.protocol == gateway_ids::fix_order_gateway ? "FIX" : "binary";
        const int64_t milliseconds = std::chrono::duration_cast<std::chrono::milliseconds>(outage.lasted).count();
        // Critical, so that both reach syslog and the people who run the venue: only they can decide what to do.
        if (outage.kind == GatewayOutageRule::Report::Kind::OutageBegan) {
            PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Critical,
                       "SequencerThread: no {} gateway has been up for {:.1f} s: every one of the {} configured is down, and {} member session(s) ended when "
                       "the last went. Members who use it cannot trade, and their day orders are cancelled as their grace periods run out. Trading goes on "
                       "for every other member; an operator must decide what to do",
                       protocol, static_cast<double>(milliseconds) / 1000.0, outage.instances, outage.sessions);
            report(pubsub_itc_fw_app::GatewayOutageBegan{outage.protocol, outage.instances, milliseconds, outage.sessions});
        } else {
            PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Critical,
                       "SequencerThread: a {} gateway is up again, after {:.1f} s with none: members who use it can log on and trade", protocol,
                       static_cast<double>(milliseconds) / 1000.0);
            report(pubsub_itc_fw_app::GatewayOutageEnded{outage.protocol, milliseconds});
        }
    }
    gateway_outages_gauge_.set(static_cast<double>(gateway_outage_.outages()));
}

void SequencerThread::judge_following_engine() {
    const pubsub_itc_fw::ConnectionID follower = engine_routing_.standby();
    if (!replicated_wal_.has_value() || role_ != pubsub_itc_fw_app::Role::leader || !an_engine_takes_orders_unjudged() || !follower.is_valid()) {
        if (judged_follower_.is_valid()) {
            stalled_follower_.restart();
            judged_follower_ = pubsub_itc_fw::ConnectionID{};
            follower_judged_stopped_ = false;
            following_engine_without_progress_gauge_.set(0.0);
        }
        return;
    }
    if (follower != judged_follower_) {
        stalled_follower_.restart();
        judged_follower_ = follower;
        follower_judged_stopped_ = false;
    }
    const auto now = std::chrono::steady_clock::now();
    const int64_t now_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(now.time_since_epoch()).count();
    // Its work is what the leading engine has applied: both apply every command in the WAL, so a working follower keeps
    // moving towards it. Its reports are not judged: a following engine sends none.
    const StalledEngineRule::Verdict verdict =
        stalled_follower_.start_round(now_ns, leading_engine_applied_, unread_from_engines(), StalledEngineRule::ReportReceived{});
    following_engine_without_progress_gauge_.set(static_cast<double>(stalled_follower_.without_progress_ns(now_ns)) / 1e9);
    if (verdict != StalledEngineRule::Verdict::working) {
        if (!follower_judged_stopped_ || now - follower_stopped_said_at_ >= follower_stopped_repeat_interval) {
            PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Error,
                       "SequencerThread: the matching engine that follows (instance {}, connection {}) has applied nothing for {} s while the leading "
                       "engine applied through seq={} -- the venue has no working standby engine. The leading engine goes on serving; this is said again "
                       "every {} s while it lasts",
                       following_engine_instance(), follower.get_value(), stalled_follower_.without_progress_ns(now_ns) / 1'000'000'000,
                       leading_engine_applied_, follower_stopped_repeat_interval.count());
            if (!follower_judged_stopped_) {
                report(pubsub_itc_fw_app::FollowingEngineStopped{following_engine_instance(), stalled_follower_.without_progress_ns(now_ns) / 1'000'000,
                                                                 leading_engine_applied_});
            }
            follower_judged_stopped_ = true;
            follower_stopped_said_at_ = now;
        }
    } else if (follower_judged_stopped_) {
        follower_judged_stopped_ = false;
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info,
                   "SequencerThread: the matching engine that follows (instance {}) applies commands again -- the venue has a working standby engine",
                   following_engine_instance());
        report(pubsub_itc_fw_app::FollowingEngineWorking{following_engine_instance()});
    }
    pubsub_itc_fw_app::EnginePositionQuery query{};
    query.request_id = follower_request_ids_from + stalled_follower_.request_id();
    query.answer_while_following = true;
    send_pdu(follower, pubsub_itc_fw_app::EnginePositionQuery::message_pdu_id, 0, query);
}

void SequencerThread::judge_leading_engine() {
    if (!replicated_wal_.has_value() || role_ != pubsub_itc_fw_app::Role::leader || !an_engine_takes_orders_unjudged()) {
        if (judged_engine_.is_valid()) {
            stalled_engine_.restart();
            judged_engine_ = pubsub_itc_fw::ConnectionID{};
            engine_judged_stopped_ = false;
        }
        return;
    }
    const pubsub_itc_fw::ConnectionID engine = engine_routing_.active();
    if (engine != judged_engine_) {
        stalled_engine_.restart();
        judged_engine_ = engine;
        engine_judged_stopped_ = false;
    }
    const int64_t highest_sent = highest_command_sent_to_ == engine ? highest_command_sent_ : 0;
    const int64_t now_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
    const std::optional<EngineReportPosition>& latest_report = venue_state_.latest_engine_report();
    const StalledEngineRule::ReportReceived report_received =
        latest_report.has_value() ? StalledEngineRule::ReportReceived{latest_report->epoch, latest_report->number} : StalledEngineRule::ReportReceived{};
    const StalledEngineRule::Verdict verdict = stalled_engine_.start_round(now_ns, highest_sent, unread_from_engines(), report_received);

    // Every round is described to a test that listens: once a second, and nothing is sent when no test does.
    report_round_without_progress(now_ns);

    const int64_t longest_ms = stalled_engine_.longest_without_progress_ns() / 1'000'000;
    if (longest_ms > longest_without_progress_reported_ms_) {
        longest_without_progress_reported_ms_ = longest_ms;
        engine_longest_without_progress_gauge_.set(static_cast<double>(longest_ms) / 1000.0);
        report(pubsub_itc_fw_app::EngineLongestWithoutProgress{longest_ms});
    }

    if (verdict != StalledEngineRule::Verdict::working && !engine_judged_stopped_) {
        engine_judged_stopped_ = true;
        const bool stopped_applying = verdict == StalledEngineRule::Verdict::stopped_applying;
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Error,
                   "SequencerThread: the matching engine orders are routed to (instance {}, epoch {}, connection {}) has {} for {} s while connected -- "
                   "judging it to have stopped working. It is no longer sent orders: they are held in the WAL for whichever engine leads next, and the "
                   "venue counts this one as absent (docs/availability/a_matching_engine_that_stops_working.md)",
                   engine_routing_.announced_leader(), engine_routing_.announced_epoch(), engine.get_value(),
                   stopped_applying ? fmt::format("applied none of the commands it was sent, up to seq={}", highest_sent)
                                    : std::string("sent none of the reports it holds"),
                   stalled_engine_.without_progress_ns(now_ns) / 1'000'000'000);
        if (engine_routing_.standby().is_valid()) {
            say_engine_may_not_lead(engine_routing_.announced_leader());
        } else {
            PUBSUB_LOG_STR(get_logger(), pubsub_itc_fw::FwLogLevel::Error,
                           "SequencerThread: no other matching engine is connected to take the lead -- orders are held, then refused, and trading halts "
                           "by the limit on automatic recovery unless an engine that works leads");
        }
        report(pubsub_itc_fw_app::EngineJudgedStopped{engine_routing_.announced_leader(), engine_routing_.announced_epoch(), stopped_applying,
                                                      stalled_engine_.without_progress_ns(now_ns) / 1'000'000, highest_sent});
        note_whether_an_engine_takes_orders();
    }

    pubsub_itc_fw_app::EnginePositionQuery query{};
    query.request_id = stall_request_ids_from + stalled_engine_.request_id();
    send_pdu(engine, pubsub_itc_fw_app::EnginePositionQuery::message_pdu_id, 0, query);
}

void SequencerThread::note_whether_an_engine_takes_orders() {
    if (!replicated_wal_.has_value()) {
        return;
    }
    presence_.note_whether_an_engine_takes_orders(std::chrono::steady_clock::now());
}

void SequencerThread::send_order_acceptance(const pubsub_itc_fw::ConnectionID& connection_id) {
    // Only the leader has an opinion worth sending. A follower forwards nothing to a matching
    // engine, so it holds nothing for one and its state is permanently "accepting" -- and the gateway
    // holds a connection to BOTH sequencers and cannot tell which of them leads.
    //
    // Measured before this guard existed: a gateway restarted during an outage was correctly
    // told "not accepting" by the leader, and two seconds later told "accepting again" by the
    // follower, on a venue with no matching engine running at all. The follower was not lying
    // about itself; it was answering a question that was never about it.
    if (role_ != pubsub_itc_fw_app::Role::leader) {
        return;
    }

    pubsub_itc_fw_app::OrderAcceptance state{};
    state.accepting = presence_.acceptance() == pubsub_itc_fw_app::OrderAcceptanceReason::Accepting;
    state.held_order_count = presence_.orders_held_without_an_engine();
    state.no_engine_for_seconds =
        static_cast<int32_t>(std::chrono::duration_cast<std::chrono::seconds>(presence_.time_without_an_engine(std::chrono::steady_clock::now())).count());
    state.reason = presence_.acceptance();
    state.has_leader_epoch = true;
    state.leader_epoch = current_epoch();
    state.day_started = venue_state_told_.day_started;
    state.trading_day = venue_state_told_.trading_day;
    state.phase = venue_state_told_.phase;
    state.halted = venue_state_told_.halted;
    send_pdu(connection_id, pubsub_itc_fw_app::OrderAcceptance::message_pdu_id, 0, state);
}

void SequencerThread::broadcast_order_acceptance() {
    reports_.for_each_gateway_connection([this](const pubsub_itc_fw::ConnectionID& connection_id) { send_order_acceptance(connection_id); });
}

void SequencerThread::handle_session_bound(const pubsub_itc_fw::ConnectionID& connection_id, const pubsub_itc_fw::EventMessage& message) {
    auto& arena_buffer = decode_arena_buffer();
    pubsub_itc_fw::BumpAllocator arena(arena_buffer.data(), arena_buffer.size());
    arena.reset();
    size_t arena_bytes_needed = 0;
    size_t bytes_consumed = 0;
    pubsub_itc_fw_app::SessionBoundView view{};

    if (!pubsub_itc_fw_app::decode(view, message.payload(), static_cast<size_t>(message.payload_size()), bytes_consumed, arena, arena_bytes_needed)) {
        PUBSUB_LOG_STR(get_logger(), pubsub_itc_fw::FwLogLevel::Error, "SequencerThread: failed to decode SessionBound -- dropping");
        return;
    }
    if (view.comp_id.empty()) {
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Warning,
                   "SequencerThread: SessionBound with an empty comp id from protocol={} instance={} -- ignoring, there is no identity to bind",
                   view.gateway_protocol_id, view.gateway_instance_id);
        return;
    }

    const fix_common::SessionIdentity identity = fix_common::SessionIdentity::make(view.comp_id, view.gateway_protocol_id);
    fix_common::SessionDestination destination{};
    destination.instance = view.gateway_instance_id;
    destination.connection_id = view.gateway_session_connection_id;

    // The member's instruction for its resting orders when its connection ends, kept with the session by every instance,
    // leading or not, as the binding is (docs/availability/cancel_on_disconnect_where_the_orders_are.md, section 3.4).
    MemberSessions::CancelOnDisconnect stated{};
    if (view.has_cancel_on_disconnect_enabled) {
        stated.enabled = view.cancel_on_disconnect_enabled;
    }
    if (view.has_cancel_on_disconnect_grace_period_seconds) {
        stated.grace_period_seconds = view.cancel_on_disconnect_grace_period_seconds;
    }
    sessions_.instruction_stated(identity, stated);
    sessions_.gateway_default_stated(
        identity, MemberSessions::CancelOnDisconnectApplied{view.default_cancel_on_disconnect_enabled, view.default_cancel_on_disconnect_grace_period_seconds});
    const MemberSessions::Bound bound = sessions_.bind(identity, destination, view.still_connected);
    session_bound_again(identity);
    venue_state_.session_bound_again(identity);
    if (bound.still_connected) {
        // Reports held during a member's last round from the WAL are newer than those it is still being sent.
        if (!reports_.sent_from_the_wal(identity)) {
            reports_.send_held_for_session(identity);
        }
        return;
    }
    // An answer still being sent goes to the member's earlier connection.
    stop_answering(identity);
    // Reports held for this session until it was announced. A member that logs on, through either order gateway, is
    // asked for by its gateway for every report produced since the last it was delivered (UndeliveredReportsRequest):
    // the FIX gateway asks once the session's numbering is settled, the binary gateway once the logon is accepted. Those
    // are sent from the WAL, and the held ones are among them, so sending them here as well would give the member each
    // one twice.
    static_cast<void>(reports_.release_held_for_session(identity));
    const std::optional<MemberSessions::Resume> resumed =
        sessions_.resume(identity, view.reset_seq_nums, bound.previous_session_died, role_ == pubsub_itc_fw_app::Role::leader, replicated_wal().last_seq_no());
    if (!resumed.has_value()) {
        return;
    }
    // Nothing is sent to it live until its gateway has asked for the reports it is behind by, and it has been sent them.
    reports_.start_from_the_wal(identity);
    std::vector<pubsub_itc_fw_app::SeqNumRange> wire_ranges;
    wire_ranges.reserve(resumed->report_seq_nums.size());
    for (const fix_common::SeqNumRange& range : resumed->report_seq_nums) {
        wire_ranges.push_back(fix_common::session_wire::to_wire(range));
    }
    pubsub_itc_fw_app::SessionBoundAck ack{};
    ack.comp_id = identity.comp_id_view();
    ack.gateway_protocol_id = identity.protocol;
    ack.known = resumed->known;
    ack.outbound_seq_num = resumed->outbound_seq_num;
    ack.inbound_seq_num = resumed->inbound_seq_num;
    ack.report_seq_nums = pubsub_itc_fw_app::ListView<pubsub_itc_fw_app::SeqNumRange>{wire_ranges.data(), wire_ranges.size()};
    // Handed back so that a gateway that was not told the member's instruction at this logon applies the member's own
    // rather than the venue's default.
    const MemberSessions::CancelOnDisconnect held = sessions_.instruction(identity);
    ack.has_cancel_on_disconnect_enabled = held.enabled.has_value();
    ack.cancel_on_disconnect_enabled = held.enabled.value_or(false);
    ack.has_cancel_on_disconnect_grace_period_seconds = held.grace_period_seconds.has_value();
    ack.cancel_on_disconnect_grace_period_seconds = held.grace_period_seconds.value_or(0);
    send_pdu(connection_id, pubsub_itc_fw_app::SessionBoundAck::message_pdu_id, 0, ack);
}

namespace {

/// The wire's ranges as the ones the merge and query helpers work on.
std::vector<fix_common::SeqNumRange> to_seq_num_ranges(const pubsub_itc_fw_app::ListView<pubsub_itc_fw_app::SeqNumRangeView>& wire) {
    std::vector<fix_common::SeqNumRange> ranges;
    ranges.reserve(wire.size);
    for (size_t index = 0; index < wire.size; ++index) {
        ranges.push_back(fix_common::session_wire::from_wire(wire.data[index]));
    }
    return ranges;
}

} // namespaces

bool SequencerThread::SessionLinks::expects_no_session_for(std::string_view comp_id) const {
    return owner_.config_.test_events.expects_no_session_for(comp_id);
}

void SequencerThread::SessionLinks::reports_dropped_unbound(int64_t total) {
    owner_.reports_dropped_unbound_gauge_.set(static_cast<double>(total));
}

void SequencerThread::SessionLinks::report_dropped(const fix_common::SessionIdentity& identity, int64_t execution_report_seq_no) {
    owner_.report(pubsub_itc_fw_app::ReportDroppedSessionNotConnected{identity.comp_id_view(), identity.protocol, execution_report_seq_no});
}

void SequencerThread::SessionLinks::session_announced_again(const fix_common::SessionIdentity& identity, const fix_common::SessionDestination& destination) {
    owner_.report(pubsub_itc_fw_app::SessionAnnouncedAgain{identity.comp_id_view(), identity.protocol, destination.instance, destination.connection_id,
                                                           owner_.role_ == pubsub_itc_fw_app::Role::leader});
}

void SequencerThread::SessionLinks::session_unbound(const fix_common::SessionIdentity& identity, int16_t instance, int32_t connection) {
    owner_.report(pubsub_itc_fw_app::SessionUnboundRecorded{identity.comp_id_view(), identity.protocol, instance, connection});
}

void SequencerThread::handle_session_unbound(const pubsub_itc_fw::EventMessage& message) {
    auto& arena_buffer = decode_arena_buffer();
    pubsub_itc_fw::BumpAllocator arena(arena_buffer.data(), arena_buffer.size());
    arena.reset();
    size_t arena_bytes_needed = 0;
    size_t bytes_consumed = 0;
    pubsub_itc_fw_app::SessionUnboundView view{};

    if (!pubsub_itc_fw_app::decode(view, message.payload(), static_cast<size_t>(message.payload_size()), bytes_consumed, arena, arena_bytes_needed)) {
        PUBSUB_LOG_STR(get_logger(), pubsub_itc_fw::FwLogLevel::Error, "SequencerThread: failed to decode SessionUnbound -- dropping");
        return;
    }
    if (view.comp_id.empty()) {
        return;
    }

    const fix_common::SessionIdentity identity = fix_common::SessionIdentity::make(view.comp_id, view.gateway_protocol_id);
    MemberSessions::Reported reported{};
    reported.outbound_seq_num = view.outbound_seq_num;
    reported.inbound_seq_num = view.inbound_seq_num;
    reported.report_seq_nums = to_seq_num_ranges(view.report_seq_nums);
    reported.has_last_report_delivered = view.has_last_report_delivered;
    reported.last_report_delivered = view.last_report_delivered;
    if (sessions_.unbind(identity, view.gateway_instance_id, view.gateway_session_connection_id, reported)) {
        stop_answering(identity);
        session_ended(identity, LoggedOutFlag{view.logged_out ? LoggedOutFlag::LoggedOut : LoggedOutFlag::ConnectionLost});
    }
}

void SequencerThread::handle_undelivered_reports_request(const pubsub_itc_fw::EventMessage& message) {
    if (role_ != pubsub_itc_fw_app::Role::leader) {
        return;
    }
    auto& arena_buffer = decode_arena_buffer();
    pubsub_itc_fw::BumpAllocator arena(arena_buffer.data(), arena_buffer.size());
    arena.reset();
    size_t arena_bytes_needed = 0;
    size_t bytes_consumed = 0;
    pubsub_itc_fw_app::UndeliveredReportsRequestView view{};
    if (!pubsub_itc_fw_app::decode(view, message.payload(), static_cast<size_t>(message.payload_size()), bytes_consumed, arena, arena_bytes_needed)) {
        PUBSUB_LOG_STR(get_logger(), pubsub_itc_fw::FwLogLevel::Error, "SequencerThread: failed to decode UndeliveredReportsRequest -- dropping");
        return;
    }
    const fix_common::SessionIdentity identity = fix_common::SessionIdentity::make(view.comp_id, view.gateway_protocol_id);
    const std::optional<MemberSessions::Undelivered> undelivered = sessions_.undelivered(identity);
    // Not bound here, or bound since to another connection, whose own request follows.
    if (!undelivered.has_value() || undelivered->destination.connection_id != view.gateway_session_connection_id ||
        undelivered->destination.instance != view.gateway_instance_id) {
        return;
    }
    ReportsAsked asked{view.request_id, undelivered->after, undelivered->possible_repeat, undelivered->destination};
    if (view.has_last_report_passed_on) {
        // The gateway knows exactly how far the member was served.
        asked.after = view.last_report_passed_on;
        asked.possible_repeat = false;
        // At a binary member's logon the number is the member's own, so it may be one the venue never sent.
        if (view.gateway_protocol_id == gateway_ids::binary_order_gateway) {
            const WhereReportsStart start = where_reports_start(view.last_report_passed_on, replicated_wal().last_seq_no());
            if (start.after != view.last_report_passed_on) {
                PUBSUB_LOG(
                    get_logger(), pubsub_itc_fw::FwLogLevel::Warning,
                    "SequencerThread: session comp_id='{}' protocol={} says it has received report {}, but the WAL's last record is {} -- sending it every "
                    "report for the session since the start of the day, marked as possible repeats",
                    identity.comp_id_view(), identity.protocol, view.last_report_passed_on, replicated_wal().last_seq_no());
            }
            asked.after = start.after;
            asked.possible_repeat = start.possible_repeat;
        }
    }
    start_sending_from_the_wal(identity, asked);
}

void SequencerThread::start_requests_kept_for(int16_t protocol, int16_t instance) {
    std::vector<std::pair<fix_common::SessionIdentity, ReportsAsked>> to_start;
    for (const auto& [identity, asked] : requests_kept_for_a_connection_) {
        if (identity.protocol == protocol && asked.destination.instance == instance) {
            to_start.emplace_back(identity, asked);
        }
    }
    for (const auto& [identity, asked] : to_start) {
        requests_kept_for_a_connection_.erase(identity);
        start_sending_from_the_wal(identity, asked);
    }
}

void SequencerThread::start_sending_from_the_wal(const fix_common::SessionIdentity& identity, const ReportsAsked& asked) {
    // The gateway asks again when it cannot tell whether an earlier request is still being answered. The earlier answer
    // stops; a resend being sent to the same member goes on.
    bool stopped_an_answer = false;
    for (auto it = requests_being_answered_.begin(); it != requests_being_answered_.end();) {
        if (it->second.kind == RequestBeingAnswered::Kind::Undelivered && it->second.identity == identity) {
            auto command = std::make_unique<pubsub_itc_fw::WalReadingCommand>();
            command->kind = pubsub_itc_fw::WalReadingCommand::Kind::StopAnswer;
            command->answer_id = it->first;
            post_message(wal_reading_thread_id, pubsub_itc_fw::carry(get_thread_id(), std::move(command)));
            it = requests_being_answered_.erase(it);
            stopped_an_answer = true;
        } else {
            ++it;
        }
    }
    // A report whose record the follower does not yet hold is left to a later round.
    const int64_t through = confirmed_through();
    reports_.first_round(identity, through);
    const std::optional<pubsub_itc_fw::ConnectionID> connection = reports_.gateway_connection(identity.protocol, asked.destination.instance);
    if (!connection.has_value()) {
        requests_kept_for_a_connection_[identity] = asked;
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info,
                   "SequencerThread: session comp_id='{}' protocol={} asked for its reports through instance {}, which has no connection for reports now -- "
                   "they are sent once it has",
                   identity.comp_id_view(), identity.protocol, asked.destination.instance);
        return;
    }
    RequestBeingAnswered request;
    request.kind = RequestBeingAnswered::Kind::Undelivered;
    request.connection = *connection;
    request.after = asked.after;
    request.through = through;
    request.identity = identity;
    request.possible_repeat = asked.possible_repeat;
    request.gateway_request_id = asked.gateway_request_id;
    request.first_round = true;
    // The reading thread may still be sending an answer it has just been told to stop, and the gateway takes every report that
    // follows MemberReportsStart as part of the new answer (docs/bug_list.md, BUG-0396). So the reading thread sends that message
    // itself, before the first report of the round, even when the round has none. Only when nothing has been stopped, and there
    // is nothing to read, is it sent from here.
    if (through <= asked.after && !stopped_an_answer) {
        send_pdu(*connection, pubsub_itc_fw_app::MemberReportsStart::message_pdu_id, 0,
                 pubsub_itc_fw_app::MemberReportsStart{asked.gateway_request_id, asked.destination.connection_id, asked.after});
        after_round(next_answer_id_++, request);
        return;
    }
    send_round_from_the_wal(*connection, request, asked.destination);
}

int64_t SequencerThread::confirmed_through() const {
    return replicated_wal().waits_for_follower() ? replicated_wal().committed_through() : replicated_wal().last_seq_no();
}

void SequencerThread::after_round(uint64_t answer_id, const RequestBeingAnswered& request) {
    const fix_common::SessionDestination* destination = sessions_.destination(request.identity);
    if (destination == nullptr) {
        return;
    }
    const MembersSentFromTheWal::AfterRound sent = reports_.round_sent(request.identity, confirmed_through());
    switch (sent.next) {
        case MembersSentFromTheWal::Next::NotBehind:
            return;
        case MembersSentFromTheWal::Next::CaughtUp:
            member_has_caught_up(request.connection, request.identity, request.gateway_request_id);
            return;
        case MembersSentFromTheWal::Next::WaitForTheFollower:
            requests_being_answered_[answer_id] = request;
            return;
        case MembersSentFromTheWal::Next::AnotherRound: {
            RequestBeingAnswered following = request;
            // Never before the last report the member has, which a request to carry on may put past the first round.
            following.after = std::max(request.after, sent.round.after);
            following.through = sent.round.through;
            following.possible_repeat = false;
            send_round_from_the_wal(request.connection, following, *destination);
            return;
        }
    }
}

void SequencerThread::continue_rounds_waiting_for_the_follower() {
    for (const fix_common::SessionIdentity& identity : reports_.take_waiting_for_the_follower()) {
        for (auto it = requests_being_answered_.begin(); it != requests_being_answered_.end(); ++it) {
            if (it->second.kind == RequestBeingAnswered::Kind::Undelivered && it->second.identity == identity) {
                const uint64_t answer_id = it->first;
                const RequestBeingAnswered request = it->second;
                requests_being_answered_.erase(it);
                after_round(answer_id, request);
                break;
            }
        }
    }
}

void SequencerThread::member_has_caught_up(const pubsub_itc_fw::ConnectionID& connection, const fix_common::SessionIdentity& identity,
                                           int64_t gateway_request_id) {
    const fix_common::SessionDestination* destination = sessions_.destination(identity);
    if (destination == nullptr) {
        return;
    }
    // Before the reports held during the last round, which its gateway passes on because they are live.
    send_pdu(connection, pubsub_itc_fw_app::MemberReportsComplete::message_pdu_id, 0,
             pubsub_itc_fw_app::MemberReportsComplete{gateway_request_id, destination->connection_id});
    const size_t held = reports_.send_held_after_the_last_round(identity);
    report(pubsub_itc_fw_app::MemberCaughtUp{identity.comp_id_view(), identity.protocol, static_cast<int64_t>(held)});
    PUBSUB_LOG(
        get_logger(), pubsub_itc_fw::FwLogLevel::Info,
        "SequencerThread: session comp_id='{}' protocol={} has caught up from the WAL -- sent {} report(s) held during the last round, and its reports live "
        "from now on",
        identity.comp_id_view(), identity.protocol, held);
}

void SequencerThread::send_round_from_the_wal(const pubsub_itc_fw::ConnectionID& connection, RequestBeingAnswered request,
                                              const fix_common::SessionDestination& destination) {
    request.kind = RequestBeingAnswered::Kind::Undelivered;
    request.started_ns = config_.wall_clock->now_ns();
    const fix_common::SessionIdentity identity = request.identity;
    // The first batch. Each later one is counted when the gateway says that the one before was taken.
    sessions_.reports_forwarded(identity, pubsub_itc_fw::WalReadingThread::records_per_batch);

    // The member's reports in the round's records, read by the reading thread and sent oldest first, each as the report the
    // gateway would have been sent live.
    auto answerer = std::make_shared<pubsub_itc_fw::WalAnswerer>();
    answerer->select = [identity](int64_t /*seq_no*/, const pubsub_itc_fw::WalEntryContents& entry, std::vector<uint8_t>& kept) {
        return select_session_report(entry, identity, kept, KeepForGateway::Yes);
    };
    const bool possible_repeat = request.possible_repeat;
    answerer->encode_record = [identity, destination, possible_repeat](const pubsub_itc_fw::WalAnswerRecord& record, std::vector<uint8_t>& out) {
        pubsub_itc_fw_app::WalRecord envelope{};
        envelope.seq_no = record.seq_no;
        envelope.pdu_id = static_cast<int16_t>(pubsub_itc_fw_app::PduId::PduIdTag::ExecutionReport);
        // What select_session_report kept: the mark, the length of the ClOrdID, the ClOrdID, and then the payload.
        const size_t cl_ord_id_length = record.kept[1];
        const size_t payload_start = 2 + cl_ord_id_length;
        envelope.has_cl_ord_id = cl_ord_id_length > 0;
        envelope.cl_ord_id = std::string_view(reinterpret_cast<const char*>(record.kept.data()) + 2, cl_ord_id_length);
        envelope.payload = pubsub_itc_fw_app::BytesView{record.kept.data() + payload_start, record.kept.size() - payload_start};
        envelope.has_gateway_session_connection_id = true;
        envelope.gateway_session_connection_id = destination.connection_id;
        envelope.has_origin_gateway_id = true;
        envelope.origin_gateway_id = identity.protocol;
        envelope.has_gateway_instance_id = true;
        envelope.gateway_instance_id = destination.instance;
        envelope.has_sender_comp_id = true;
        envelope.sender_comp_id = identity.comp_id_view();
        // Repeats only if the gateway that last served the member died without saying how far.
        envelope.poss_resend = record.kept[0] != 0 || possible_repeat;
        encode_for_answer(envelope, out);
        return static_cast<int16_t>(pubsub_itc_fw_app::WalRecord::message_pdu_id);
    };
    answerer->encode_close = [](const pubsub_itc_fw::WalAnswerSummary& /*summary*/, std::vector<uint8_t>& /*out*/) { return int16_t{0}; };
    if (request.first_round) {
        const pubsub_itc_fw_app::MemberReportsStart start{request.gateway_request_id, destination.connection_id, request.after};
        answerer->encode_open = [start](std::vector<uint8_t>& out) {
            encode_for_answer(start, out);
            return static_cast<int16_t>(pubsub_itc_fw_app::MemberReportsStart::message_pdu_id);
        };
    }

    ask_reading_thread_to_answer(connection, request, 0, 0, std::move(answerer));
}

void SequencerThread::ReportLinks::send_report(const pubsub_itc_fw::ConnectionID& connection, int64_t execution_report_seq_no,
                                               const pubsub_itc_fw_app::WalRecord& envelope) {
    owner_.send_pdu(connection, pubsub_itc_fw_app::WalRecord::message_pdu_id, execution_report_seq_no, envelope,
                    pubsub_itc_fw::SendLatencyClass{pubsub_itc_fw::SendLatencyClass::Waited});
}

void SequencerThread::ReportLinks::send_encoded_report(const pubsub_itc_fw::ConnectionID& connection, int64_t execution_report_seq_no, const uint8_t* bytes,
                                                       size_t size) {
    owner_.send_pdu_payload(connection, pubsub_itc_fw_app::WalRecord::message_pdu_id, execution_report_seq_no, bytes, size);
}

void SequencerThread::ReportLinks::acknowledgement_sent(const pubsub_itc_fw_app::WalRecord& envelope) {
    order_path_metrics::observe_checkpoint(owner_.execution_report_out_elapsed_histogram_, envelope.has_gateway_ingress_ns, envelope.gateway_ingress_ns,
                                           owner_.config_.wall_clock->now_ns());
}

bool SequencerThread::ReportLinks::leading() const {
    return owner_.role_ == pubsub_itc_fw_app::Role::leader;
}

bool SequencerThread::ReportLinks::expects_no_session_for(std::string_view comp_id) const {
    return owner_.config_.test_events.expects_no_session_for(comp_id);
}

bool SequencerThread::ReportLinks::session_has_ended(const fix_common::SessionIdentity& identity) const {
    return owner_.venue_state_.session_cancels().has_ended(identity);
}

const fix_common::SessionDestination* SequencerThread::ReportLinks::destination(const fix_common::SessionIdentity& identity) const {
    return owner_.sessions_.destination(identity);
}

void SequencerThread::ReportLinks::command_answered(const fix_common::SessionIdentity& identity, std::string_view cl_ord_id) {
    const fix_common::SessionDestination* destination = owner_.sessions_.destination(identity);
    if (destination == nullptr) {
        return;
    }
    // With no connection now, the gateway sends its unanswered commands again once it has one, and each is answered then.
    if (const auto connection = owner_.reports_.gateway_connection(identity.protocol, destination->instance); connection.has_value()) {
        owner_.send_pdu(*connection, pubsub_itc_fw_app::CommandAnswered::message_pdu_id, 0,
                        pubsub_itc_fw_app::CommandAnswered{identity.comp_id_view(), cl_ord_id});
    }
}

void SequencerThread::ReportLinks::report_forwarded(const fix_common::SessionIdentity& identity) {
    owner_.sessions_.report_forwarded(identity);
}

void SequencerThread::ReportLinks::report_dropped_unbound(const fix_common::SessionIdentity& identity, int64_t execution_report_seq_no) {
    owner_.sessions_.report_dropped_unbound(identity, execution_report_seq_no);
}

void SequencerThread::ReportLinks::reports_held(const fix_common::SessionIdentity& identity, int32_t gateways_not_announced) {
    owner_.report(pubsub_itc_fw_app::ReportsHeld{identity.comp_id_view(), identity.protocol, gateways_not_announced});
}

void SequencerThread::ReportLinks::held_reports_released(std::string_view comp_id, int16_t protocol, int64_t sent, int64_t dropped) {
    owner_.report(pubsub_itc_fw_app::HeldReportsReleased{comp_id, protocol, sent, dropped});
}

void SequencerThread::ReportLinks::report_dropped_gateway_not_connected(int16_t protocol, int16_t instance, int64_t execution_report_seq_no) {
    owner_.report(pubsub_itc_fw_app::ReportDroppedGatewayNotConnected{protocol, instance, execution_report_seq_no});
}

void SequencerThread::ReportLinks::reports_held_for_gateway(int16_t protocol, int16_t instance, int64_t execution_report_seq_no) {
    owner_.report(pubsub_itc_fw_app::ReportsHeldForGateway{protocol, instance, execution_report_seq_no});
}

void SequencerThread::ReportLinks::reports_sent_to_gateway(int16_t protocol, int16_t instance, int64_t sent, int64_t dropped) {
    owner_.report(pubsub_itc_fw_app::ReportsSentToGateway{protocol, instance, sent, dropped});
}

void SequencerThread::ReportLinks::held_reports_dropped(int64_t total) {
    owner_.held_reports_dropped_gauge_.set(static_cast<double>(total));
}

void SequencerThread::ReportLinks::release_report_chunk(pubsub_itc_fw::SlabHandle slab, const uint8_t* chunk) {
    owner_.release_pdu_payload(slab, chunk);
}

std::vector<std::pair<int16_t, int16_t>> SequencerThread::configured_gateways(const SequencerConfiguration& config) {
    std::vector<std::pair<int16_t, int16_t>> gateways;
    gateways.reserve(config.gateway_endpoints.size());
    for (const auto& endpoint : config.gateway_endpoints) {
        gateways.emplace_back(endpoint.protocol, endpoint.instance);
    }
    return gateways;
}

void SequencerThread::handle_sessions_announced(const pubsub_itc_fw::ConnectionID& connection_id, const pubsub_itc_fw::EventMessage& message) {
    auto& arena_buffer = decode_arena_buffer();
    pubsub_itc_fw::BumpAllocator arena(arena_buffer.data(), arena_buffer.size());
    arena.reset();
    size_t arena_bytes_needed = 0;
    size_t bytes_consumed = 0;
    pubsub_itc_fw_app::SessionsAnnouncedView view{};
    if (!pubsub_itc_fw_app::decode(view, message.payload(), static_cast<size_t>(message.payload_size()), bytes_consumed, arena, arena_bytes_needed)) {
        PUBSUB_LOG_STR(get_logger(), pubsub_itc_fw::FwLogLevel::Error, "SequencerThread: failed to decode SessionsAnnounced -- dropping");
        return;
    }
    reports_.sessions_announced(view.gateway_protocol_id, view.gateway_instance_id, connection_id, view.sessions_announced);
}

void SequencerThread::handle_session_sequence_update(const pubsub_itc_fw::EventMessage& message) {
    auto& arena_buffer = decode_arena_buffer();
    pubsub_itc_fw::BumpAllocator arena(arena_buffer.data(), arena_buffer.size());
    arena.reset();
    size_t arena_bytes_needed = 0;
    size_t bytes_consumed = 0;
    pubsub_itc_fw_app::SessionSequenceUpdateView view{};

    if (!pubsub_itc_fw_app::decode(view, message.payload(), static_cast<size_t>(message.payload_size()), bytes_consumed, arena, arena_bytes_needed)) {
        PUBSUB_LOG_STR(get_logger(), pubsub_itc_fw::FwLogLevel::Error, "SequencerThread: failed to decode SessionSequenceUpdate -- dropping");
        return;
    }
    if (view.comp_id.empty()) {
        return;
    }

    const fix_common::SessionIdentity identity = fix_common::SessionIdentity::make(view.comp_id, view.gateway_protocol_id);
    MemberSessions::Reported reported{};
    reported.outbound_seq_num = view.outbound_seq_num;
    reported.inbound_seq_num = view.inbound_seq_num;
    reported.report_seq_nums = to_seq_num_ranges(view.report_seq_nums);
    reported.has_last_report_delivered = view.has_last_report_delivered;
    reported.last_report_delivered = view.last_report_delivered;
    sessions_.sequence_update(identity, reported);
}

void SequencerThread::handle_session_replay_request(const pubsub_itc_fw::ConnectionID& connection_id, const pubsub_itc_fw::EventMessage& message) {
    auto& arena_buffer = decode_arena_buffer();
    pubsub_itc_fw::BumpAllocator arena(arena_buffer.data(), arena_buffer.size());
    arena.reset();
    size_t arena_bytes_needed = 0;
    size_t bytes_consumed = 0;
    pubsub_itc_fw_app::SessionReplayRequestView view{};

    if (!pubsub_itc_fw_app::decode(view, message.payload(), static_cast<size_t>(message.payload_size()), bytes_consumed, arena, arena_bytes_needed)) {
        PUBSUB_LOG_STR(get_logger(), pubsub_itc_fw::FwLogLevel::Error, "SequencerThread: failed to decode SessionReplayRequest -- dropping");
        return;
    }

    const fix_common::SessionIdentity identity = fix_common::SessionIdentity::make(view.comp_id, view.gateway_protocol_id);
    const int64_t from_seq_no = view.from_seq_no;
    const int32_t max_records = view.max_records > 0 ? view.max_records : default_replay_max_records;

    // How many of the session's reports to pass over before collecting, counting back from the one the gateway names. Without it a member asking for
    // numbers from the middle of a range would be sent later reports on the numbers it asked for, with nothing to show that they are the
    // wrong ones.
    const int32_t skip_most_recent = view.skip_most_recent > 0 ? view.skip_most_recent : 0;

    // Only the leader answers. The gateway sends every request to both sequencers, because it does
    // not know which one leads. A follower's WAL may not yet hold the newest reports, so counting
    // back from its newest would find the wrong ones; and when both answered, the gateway placed the
    // two answers' records on the member's numbers in the order they arrived, so the member was sent
    // the wrong orders under the right numbers (BUG-0148). An instance whose role is not yet known
    // declines too. The decline is sent rather than left unsaid so that the gateway can tell it
    // from an answer still coming; a gateway that is only declined asks again when a new leader
    // announces itself.
    if (role_ != pubsub_itc_fw_app::Role::leader) {
        pubsub_itc_fw_app::SessionReplayComplete declined{};
        declined.request_id = view.request_id;
        declined.record_count = 0;
        declined.last_seq_no = from_seq_no;
        declined.truncated = false;
        declined.declined = true;
        send_pdu(connection_id, pubsub_itc_fw_app::SessionReplayComplete::message_pdu_id, 0, declined);
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info,
                   "SequencerThread: SessionReplayRequest id={} comp_id='{}' declined -- this instance is {}, and only the leader answers", view.request_id,
                   identity.comp_id_view(), pubsub_itc_fw_app::to_string(role_));
        report(pubsub_itc_fw_app::ReplayDeclined{view.request_id, identity.comp_id_view()});
        return;
    }

    PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info,
               "SequencerThread: SessionReplayRequest id={} comp_id='{}' protocol={} from_seq_no={} max_records={} skip_most_recent={}", view.request_id,
               identity.comp_id_view(), identity.protocol, from_seq_no, max_records, skip_most_recent);

    // Walk the WAL and hand back this session's execution reports.
    //
    // Nothing is stored twice to make this possible: every report is already in the WAL with
    // the session that originated it on its envelope. What the venue lacked was a way to ask
    // for one session's slice of that stream, and this is it.
    //
    // The log has no index of each member's reports, so the segments are read from the newest
    // backwards, and that stops as soon as as many as were asked for are found, or the segment reached
    // begins at or before from_seq_no. What a member has missed is the end of its stream, so an
    // ordinary resend reads the last few segments, not the whole day. Reading the whole log from
    // its first record on every request, on this thread, stopped the venue sequencing orders for
    // as long as that took (docs/bug_list.md, BUG-0113). A request reaching far back still reads
    // far back; serving resends from a separate recovery service is the longer-term answer.
    // The MOST RECENT max_records reports, not the first found.
    //
    // What a member has missed is by definition the tail of its stream, so streaming as the
    // scan goes -- oldest first -- fills the gap with the session's ancient history and stops
    // before reaching anything it actually missed. It also makes the reply unbounded: the WAL
    // holds the session's whole retained history, and a member asking for a handful of
    // messages was being sent thousands, which in testing was enough for the client to give
    // up and close the connection mid-answer.
    //
    // So the reading thread first counts the session's reports back from the newest, to find where the last max_records of
    // them begin, and then reads forwards from there and sends them, keeping none in memory.
    //
    // With skip_most_recent it counts that many more, and does not send the newest skip_most_recent -- so what is
    // returned is the max_records reports sitting immediately behind the ones skipped. "Most recent" becomes "most recent
    // below a point the caller names", and the tail case is the same code with the point at zero.
    RequestBeingAnswered request;
    request.kind = RequestBeingAnswered::Kind::Resend;
    request.identity = identity;
    request.request_id = view.request_id;
    request.max_records = max_records;
    request.after = from_seq_no;
    // Counting back starts at the report the member's gateway names, not at the newest in the WAL (docs/bug_list.md, BUG-0397).
    request.through = view.numbered_through;
    request.started_ns = config_.wall_clock->now_ns();

    // The session's execution reports after from_seq_no, the newest max_records + skip_most_recent of them less the
    // newest skip_most_recent, read by the reading thread and sent oldest first, then SessionReplayComplete.
    auto answerer = std::make_shared<pubsub_itc_fw::WalAnswerer>();
    answerer->select = [identity](int64_t /*seq_no*/, const pubsub_itc_fw::WalEntryContents& entry, std::vector<uint8_t>& kept) {
        return select_session_report(entry, identity, kept, KeepForGateway::No);
    };
    const uint32_t request_id = view.request_id;
    answerer->encode_record = [request_id](const pubsub_itc_fw::WalAnswerRecord& record, std::vector<uint8_t>& out) {
        pubsub_itc_fw_app::SessionReplayRecord replay_record{};
        replay_record.request_id = request_id;
        replay_record.seq_no = record.seq_no;
        replay_record.wall_time_ns = record.wall_time_ns;
        replay_record.payload = pubsub_itc_fw_app::BytesView{record.kept.data(), record.kept.size()};
        encode_for_answer(replay_record, out);
        return static_cast<int16_t>(pubsub_itc_fw_app::SessionReplayRecord::message_pdu_id);
    };
    answerer->encode_close = [request_id](const pubsub_itc_fw::WalAnswerSummary& summary, std::vector<uint8_t>& out) {
        pubsub_itc_fw_app::SessionReplayComplete complete{};
        complete.request_id = request_id;
        complete.record_count = static_cast<int32_t>(summary.records_sent);
        complete.last_seq_no = summary.last_seq_no;
        // Fewer than were asked for: the session holds no more in the range.
        complete.truncated = summary.records_sent < summary.asked_for;
        encode_for_answer(complete, out);
        return static_cast<int16_t>(pubsub_itc_fw_app::SessionReplayComplete::message_pdu_id);
    };
    ask_reading_thread_to_answer(connection_id, request, static_cast<int64_t>(max_records) + skip_most_recent, skip_most_recent, std::move(answerer));
}

namespace {

/// How the reading thread is told which member an answer is for.
std::string answer_recipient(const fix_common::SessionIdentity& identity) {
    return fmt::format("{}/{}", identity.protocol, identity.comp_id_view());
}

} // un-named namespace

void SequencerThread::ask_reading_thread_to_answer(const pubsub_itc_fw::ConnectionID& connection, const RequestBeingAnswered& request, int64_t keep_newest,
                                                   int64_t skip_newest, std::shared_ptr<pubsub_itc_fw::WalAnswerer> answerer) {
    const uint64_t answer_id = next_answer_id_++;
    RequestBeingAnswered& kept = requests_being_answered_[answer_id];
    kept = request;
    kept.connection = connection;
    // Each batch waits for the member's connection to take the one before (docs/availability/pacing_each_members_reports.md,
    // section 4). A session bound nowhere has no connection to wait for.
    if (const fix_common::SessionDestination* member = sessions_.destination(request.identity); member != nullptr) {
        const int32_t member_connection = member->connection_id;
        const int32_t epoch = current_epoch();
        answerer->encode_batch_end = [member_connection, epoch](uint64_t batch_of, std::vector<uint8_t>& out) {
            encode_for_answer(pubsub_itc_fw_app::MemberBatchEnd{static_cast<int64_t>(batch_of), epoch, member_connection}, out);
            return static_cast<int16_t>(pubsub_itc_fw_app::MemberBatchEnd::message_pdu_id);
        };
    }
    auto command = std::make_unique<pubsub_itc_fw::WalReadingCommand>();
    command->kind = pubsub_itc_fw::WalReadingCommand::Kind::Answer;
    command->connection = connection;
    command->after_seq_no = request.after;
    command->through_seq_no = request.through;
    command->keep_newest = keep_newest;
    command->skip_newest = skip_newest;
    command->answer_id = answer_id;
    // Two answers for one member are never mixed: its gateway numbers the member's messages in the order they arrive.
    command->recipient = answer_recipient(request.identity);
    command->answerer = std::move(answerer);
    // Every record written, as this thread read when it answered these requests itself
    // (docs/availability/member_reports_read_off_the_order_thread.md, section 2): a resend asking for a member's newest
    // report is answered with the newest there is.
    command->limit = pubsub_itc_fw::FollowerLimit::LastWritten;
    post_message(wal_reading_thread_id, pubsub_itc_fw::carry(get_thread_id(), std::move(command)));
}

void SequencerThread::handle_member_batch_taken(const pubsub_itc_fw::EventMessage& message) {
    auto& arena_buffer = decode_arena_buffer();
    pubsub_itc_fw::BumpAllocator arena(arena_buffer.data(), arena_buffer.size());
    arena.reset();
    size_t arena_bytes_needed = 0;
    size_t bytes_consumed = 0;
    pubsub_itc_fw_app::MemberBatchTakenView view{};
    if (!pubsub_itc_fw_app::decode(view, message.payload(), static_cast<size_t>(message.payload_size()), bytes_consumed, arena, arena_bytes_needed)) {
        PUBSUB_LOG_STR(get_logger(), pubsub_itc_fw::FwLogLevel::Error, "SequencerThread: failed to decode MemberBatchTaken -- dropping");
        return;
    }
    // Meant for the instance that sent the batch, in the epoch it led in: a gateway tells both.
    if (role_ != pubsub_itc_fw_app::Role::leader || view.epoch != current_epoch()) {
        return;
    }
    if (const auto found = requests_being_answered_.find(static_cast<uint64_t>(view.answer_id));
        found != requests_being_answered_.end() && found->second.kind == RequestBeingAnswered::Kind::Undelivered) {
        // Another batch is about to be sent. Counting a whole one may count too many, which is the safe way to be wrong
        // (MemberSessions::resume).
        sessions_.reports_forwarded(found->second.identity, pubsub_itc_fw::WalReadingThread::records_per_batch);
    }
    auto command = std::make_unique<pubsub_itc_fw::WalReadingCommand>();
    command->kind = pubsub_itc_fw::WalReadingCommand::Kind::BatchTaken;
    command->answer_id = static_cast<uint64_t>(view.answer_id);
    post_message(wal_reading_thread_id, pubsub_itc_fw::carry(get_thread_id(), std::move(command)));
}

void SequencerThread::stop_answering(const fix_common::SessionIdentity& identity) {
    requests_kept_for_a_connection_.erase(identity);
    const size_t discarded = reports_.stop_sending_from_the_wal(identity);
    size_t stopped = 0;
    for (auto it = requests_being_answered_.begin(); it != requests_being_answered_.end();) {
        if (it->second.identity == identity) {
            it = requests_being_answered_.erase(it);
            ++stopped;
        } else {
            ++it;
        }
    }
    if (stopped == 0) {
        return;
    }
    auto command = std::make_unique<pubsub_itc_fw::WalReadingCommand>();
    command->kind = pubsub_itc_fw::WalReadingCommand::Kind::StopAnswers;
    command->recipient = answer_recipient(identity);
    post_message(wal_reading_thread_id, pubsub_itc_fw::carry(get_thread_id(), std::move(command)));
    PUBSUB_LOG(
        get_logger(), pubsub_itc_fw::FwLogLevel::Info,
        "SequencerThread: session comp_id='{}' protocol={} is gone or bound afresh while it was being sent reports from the WAL -- {} request(s) stopped, "
        "and {} report(s) held meanwhile left to be sent from the WAL when it asks again",
        identity.comp_id_view(), identity.protocol, stopped, discarded);
}

void SequencerThread::stop_answering_on(const pubsub_itc_fw::ConnectionID& connection) {
    std::vector<fix_common::SessionIdentity> members;
    for (const auto& [answer_id, request] : requests_being_answered_) {
        if (request.connection == connection) {
            members.push_back(request.identity);
        }
    }
    for (const fix_common::SessionIdentity& identity : members) {
        stop_answering(identity);
    }
}

void SequencerThread::stop_answering_everyone() {
    requests_kept_for_a_connection_.clear();
    while (!requests_being_answered_.empty()) {
        const fix_common::SessionIdentity identity = requests_being_answered_.begin()->second.identity;
        stop_answering(identity);
    }
}

void SequencerThread::ServingLinks::request_answered(const pubsub_itc_fw::ConnectionID& /*connection*/, uint64_t answer_id, int64_t records_sent,
                                                     int64_t last_seq_no) {
    owner_.on_request_answered(answer_id, records_sent, last_seq_no);
}

void SequencerThread::on_request_answered(uint64_t answer_id, int64_t records_sent, int64_t last_seq_no) {
    const auto found = requests_being_answered_.find(answer_id);
    if (found == requests_being_answered_.end()) {
        return;
    }
    const RequestBeingAnswered request = found->second;
    requests_being_answered_.erase(found);
    const int64_t elapsed_ms = (config_.wall_clock->now_ns() - request.started_ns) / 1'000'000;
    if (request.kind == RequestBeingAnswered::Kind::Resend) {
        const bool truncated = records_sent < request.max_records;
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info,
                   "SequencerThread: SessionReplayComplete id={} comp_id='{}' records={} last_seq_no={} truncated={} answered_in_ms={}, read by the "
                   "reading thread",
                   request.request_id, request.identity.comp_id_view(), records_sent, last_seq_no, truncated, elapsed_ms);
        report(pubsub_itc_fw_app::ReplayAnswered{static_cast<int64_t>(request.request_id), request.identity.comp_id_view(), records_sent, truncated});
        return;
    }
    PUBSUB_LOG(
        get_logger(), pubsub_itc_fw::FwLogLevel::Info,
        "SequencerThread: session comp_id='{}' protocol={} -- sent it {} report(s) from the WAL (records {} to {}){}, read by the reading thread in {} ms",
        request.identity.comp_id_view(), request.identity.protocol, records_sent, request.after + 1, request.through,
        request.possible_repeat ? ", marked as possible repeats" : "", elapsed_ms);
    if (request.first_round) {
        report(pubsub_itc_fw_app::UndeliveredReportsSent{request.identity.comp_id_view(), request.identity.protocol, records_sent});
    }
    RequestBeingAnswered sent = request;
    sent.first_round = false;
    after_round(answer_id, sent);
}

// Matching engine publishers (docs/availability/following_the_wal.md, section 4.3)

void SequencerThread::SequencerTestEventLinks::send_test_event(const pubsub_itc_fw::ConnectionID& connection, int16_t pdu_id, const uint8_t* bytes,
                                                               size_t size) {
    owner_.send_pdu_payload(connection, pdu_id, 0, bytes, size);
}

void SequencerThread::SequencerPublisherLinks::send_record(const pubsub_itc_fw::ConnectionID& follower, int16_t pdu_id, int64_t seq_no, const uint8_t* bytes,
                                                           size_t size) {
    owner_.send_pdu_payload(follower, pdu_id, seq_no, bytes, size);
}

void SequencerThread::handle_publisher_follow_request(const pubsub_itc_fw::ConnectionID& connection_id, const pubsub_itc_fw::EventMessage& message) {
    auto& arena_buffer = decode_arena_buffer();
    pubsub_itc_fw::BumpAllocator arena(arena_buffer.data(), arena_buffer.size());
    arena.reset();
    size_t arena_bytes_needed = 0;
    size_t bytes_consumed = 0;
    pubsub_itc_fw::WalFollowRequestView view{};
    if (!pubsub_itc_fw::decode(view, message.payload(), static_cast<size_t>(message.payload_size()), bytes_consumed, arena, arena_bytes_needed)) {
        PUBSUB_LOG_STR(get_logger(), pubsub_itc_fw::FwLogLevel::Error, "SequencerThread: failed to decode a publisher's WalFollowRequest -- dropping");
        return;
    }
    // A publisher asks both sequencers, since it cannot tell which leads. Only the leader serves it: if both
    // did, it would be sent every record twice (BUG-0153). One that does not lead declines, and tells the
    // publisher if it takes the lead, when the publisher asks it again.
    const pubsub_itc_fw::Leading leading = role_ == pubsub_itc_fw_app::Role::leader ? pubsub_itc_fw::Leading::Leads : pubsub_itc_fw::Leading::DoesNotLead;
    serving_.publisher_asks(connection_id, view, leading);
}

void SequencerThread::handle_publisher_held_reply(const pubsub_itc_fw::ConnectionID& connection_id, const pubsub_itc_fw::EventMessage& message) {
    auto& arena_buffer = decode_arena_buffer();
    pubsub_itc_fw::BumpAllocator arena(arena_buffer.data(), arena_buffer.size());
    arena.reset();
    size_t arena_bytes_needed = 0;
    size_t bytes_consumed = 0;
    pubsub_itc_fw::WalHeldReplyView view{};
    if (!pubsub_itc_fw::decode(view, message.payload(), static_cast<size_t>(message.payload_size()), bytes_consumed, arena, arena_bytes_needed)) {
        PUBSUB_LOG_STR(get_logger(), pubsub_itc_fw::FwLogLevel::Error, "SequencerThread: failed to decode a publisher's WalHeldReply -- dropping");
        return;
    }
    PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Debug, "SequencerThread: the publisher on connection {} holds every record up to {}",
               connection_id.get_value(), view.last_seq_no);
    phase_requests_.publisher_holds(connection_id, view.last_seq_no);
}

// ME failover reconciliation (Slice D)

void SequencerThread::handle_role_announcement(const pubsub_itc_fw::ConnectionID& connection_id, const pubsub_itc_fw::EventMessage& message) {
    auto& arena_buffer = decode_arena_buffer();
    pubsub_itc_fw::BumpAllocator arena(arena_buffer.data(), arena_buffer.size());
    arena.reset();
    size_t arena_bytes_needed = 0;
    size_t bytes_consumed = 0;
    pubsub_itc_fw_app::RoleAnnouncementView announcement{};

    if (!pubsub_itc_fw_app::decode(announcement, message.payload(), static_cast<size_t>(message.payload_size()), bytes_consumed, arena, arena_bytes_needed)) {
        PUBSUB_LOG_STR(get_logger(), pubsub_itc_fw::FwLogLevel::Error, "SequencerThread: failed to decode RoleAnnouncement -- dropping");
        return;
    }

    if (announcement.group != pubsub_itc_fw_app::ComponentGroup::matching_engine) {
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Warning,
                   "SequencerThread: RoleAnnouncement for group={} -- ignoring, only matching_engine is routed",
                   pubsub_itc_fw_app::to_string(announcement.group));
        return;
    }

    // The epoch is what makes a claim safe to believe: an instance whose leadership has been
    // superseded may still announce that it leads, and its epoch is behind the one already accepted.
    // The announcement arrives on the announcing instance's ER connection, which is not the socket
    // orders travel on; EngineOrderRouting maps the instance to this sequencer's own order connection.
    const int32_t accepted_epoch = engine_routing_.announced_epoch();
    const EngineOrderRouting::AnnouncementOutcome outcome = engine_routing_.announced(announcement.instance_id, announcement.current_role, announcement.epoch);
    if (outcome != EngineOrderRouting::AnnouncementOutcome::RefusedAsBehind) {
        presence_.engine_announced(announcement.instance_id, announcement.current_role == pubsub_itc_fw_app::Role::leader, connection_id);
    }
    switch (outcome) {
        case EngineOrderRouting::AnnouncementOutcome::RefusedAsBehind:
            PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Warning,
                       "SequencerThread: RoleAnnouncement from instance {} on connection {} quotes epoch {}, behind the {} already accepted -- refusing",
                       announcement.instance_id, connection_id.get_value(), announcement.epoch, accepted_epoch);
            break;
        case EngineOrderRouting::AnnouncementOutcome::NoOrderConnection:
            PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Warning,
                       "SequencerThread: matching engine instance {} announced role at epoch {} but this sequencer holds no order connection to it",
                       announcement.instance_id, announcement.epoch);
            break;
        case EngineOrderRouting::AnnouncementOutcome::RoutedToLeader:
            PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info,
                       "SequencerThread: matching engine instance {} leads at epoch {} -- orders now route to connection {}", announcement.instance_id,
                       announcement.epoch, engine_routing_.active().get_value());
            break;
        case EngineOrderRouting::AnnouncementOutcome::AlreadyRoutedToLeader:
        case EngineOrderRouting::AnnouncementOutcome::FollowerNotCarryingOrders:
            break;
        case EngineOrderRouting::AnnouncementOutcome::FollowerHandedToLeader:
            // Handed to the instance last known to lead rather than left empty: a leader announces
            // only on a change of role or a new connection, and neither follows a follower's
            // announcement, so an emptied slot would stay empty beside a healthy leader (BUG-0077).
            PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Warning,
                       "SequencerThread: matching engine instance {} on connection {} is a follower at epoch {} -- order routing handed to instance {} on "
                       "connection {}, which is the leader this sequencer knows of",
                       announcement.instance_id, connection_id.get_value(), announcement.epoch, engine_routing_.announced_leader(),
                       engine_routing_.active().get_value());
            break;
        case EngineOrderRouting::AnnouncementOutcome::FollowerWithdrawnNoLeader:
            PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Warning,
                       "SequencerThread: matching engine instance {} on connection {} is a follower at epoch {} -- withdrawn from order routing, and this "
                       "sequencer knows of no leader to hand it to. Orders are held until an engine leads",
                       announcement.instance_id, connection_id.get_value(), announcement.epoch);
            break;
    }
    engine_routing_changed();
}

void SequencerThread::handle_reports_received_query(const pubsub_itc_fw::ConnectionID& connection_id, const pubsub_itc_fw::EventMessage& message) {
    auto& arena_buffer = decode_arena_buffer();
    pubsub_itc_fw::BumpAllocator arena(arena_buffer.data(), arena_buffer.size());
    arena.reset();
    size_t arena_bytes_needed = 0;
    size_t bytes_consumed = 0;
    pubsub_itc_fw_app::ReportsReceivedQueryView query{};
    if (!pubsub_itc_fw_app::decode(query, message.payload(), static_cast<size_t>(message.payload_size()), bytes_consumed, arena, arena_bytes_needed)) {
        PUBSUB_LOG_STR(get_logger(), pubsub_itc_fw::FwLogLevel::Error, "SequencerThread: failed to decode ReportsReceivedQuery -- dropping");
        return;
    }
    const EngineReportPosition last = reports_from_engines_.engine_asks(query.engine_instance_id, connection_id, venue_state_.latest_engine_report());
    PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info,
               "SequencerThread: matching engine instance {} asks on connection {} which of the reports arrived last: number {} under epoch {}",
               query.engine_instance_id, connection_id.get_value(), last.number, last.epoch);
    send_pdu(connection_id, pubsub_itc_fw_app::ReportsReceived::message_pdu_id, 0, pubsub_itc_fw_app::ReportsReceived{last.epoch, last.number});
}

void SequencerThread::handle_wal_follow_request(const pubsub_itc_fw::ConnectionID& connection_id, const pubsub_itc_fw::EventMessage& message) {
    auto& arena_buffer = decode_arena_buffer();
    pubsub_itc_fw::BumpAllocator arena(arena_buffer.data(), arena_buffer.size());
    arena.reset();
    size_t arena_bytes_needed = 0;
    size_t bytes_consumed = 0;
    pubsub_itc_fw::WalFollowRequestView view{};
    if (!pubsub_itc_fw::decode(view, message.payload(), static_cast<size_t>(message.payload_size()), bytes_consumed, arena, arena_bytes_needed)) {
        PUBSUB_LOG_STR(get_logger(), pubsub_itc_fw::FwLogLevel::Error, "SequencerThread: failed to decode WalFollowRequest -- dropping");
        return;
    }
    const int64_t last_seq_no = view.last_seq_no;
    const bool asking_to_lead = view.to_lead;
    // Whatever this connection was sent as a follower of the WAL stops: the engine has asked afresh, from the last command
    // it applied, to follow or to lead.
    serving_.engine_asks_afresh(connection_id);

    // Only the leader may serve a catch-up. The promoted engine asks every sequencer it holds an order
    // connection to, since it cannot tell which leads; if a follower also served, the engine would be
    // sent the WAL twice and act on the second as live traffic once promoted. The follower instead
    // re-points its own order connection to the asker -- so that if it later takes the lead it sends
    // orders to the promoted engine -- and declines, remembering the engine, so that it tells it to ask
    // again the moment it takes the lead (WalLeaderChanged).
    if (role_ != pubsub_itc_fw_app::Role::leader) {
        engine_routing_.asked_to_catch_up_while_following(connection_id);
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info,
                   "SequencerThread: WalFollowRequest on connection {} but I am follower -- re-pointed ME order connection, declined, and will say when "
                   "this instance leads",
                   connection_id.get_value());
        serving_.engine_asks_while_not_leading(connection_id, view);
        return;
    }

    // An engine that asks to follow does not lead. If orders are routed to it, they go to the engine known to lead, or
    // are held until one does. This happens when an engine's lease ran out while it was being brought up to date in
    // order to lead, and the hand-over of that catch-up was acted on after the engine said it follows.
    if (!asking_to_lead) {
        switch (engine_routing_.asked_to_follow(connection_id)) {
            case EngineOrderRouting::AnnouncementOutcome::FollowerHandedToLeader:
                PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Warning,
                           "SequencerThread: the matching engine on connection {} carried orders and asks to follow the WAL, so it does not lead -- "
                           "order routing handed to instance {} on connection {}, which is the leader this sequencer knows of",
                           connection_id.get_value(), engine_routing_.announced_leader(), engine_routing_.active().get_value());
                engine_routing_changed();
                break;
            case EngineOrderRouting::AnnouncementOutcome::FollowerWithdrawnNoLeader:
                PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Warning,
                           "SequencerThread: the matching engine on connection {} carried orders and asks to follow the WAL, so it does not lead -- "
                           "withdrawn from order routing, and this sequencer knows of no leader to hand it to. Orders are held until an engine leads",
                           connection_id.get_value());
                engine_routing_changed();
                break;
            case EngineOrderRouting::AnnouncementOutcome::FollowerNotCarryingOrders:
            case EngineOrderRouting::AnnouncementOutcome::NoOrderConnection:
            case EngineOrderRouting::AnnouncementOutcome::RefusedAsBehind:
            case EngineOrderRouting::AnnouncementOutcome::RoutedToLeader:
            case EngineOrderRouting::AnnouncementOutcome::AlreadyRoutedToLeader:
                break;
        }
    }

    // Every void, before the reading thread is asked to start: this thread and the reading thread send through the
    // reactor's one queue of commands, so the engine is sent the list before WalFollowStarted and before any record the
    // list names (docs/availability/voided_commands.md, section 3.3).
    send_voided_commands(connection_id);

    // Only orders already released to the engine: one still waiting for the follower's
    // acknowledgement, or for a voter's confirmation, is sent live when it is released, and sending it
    // here as well would act on it early.
    const int64_t wal_head = orders_.released_through();

    // The start of the answer, sent before the first record. Its request number is echoed on WalFollowCaughtUp, so that
    // the engine can tell this answer from an earlier one still on its way.
    //
    // It carries the last command the WAL holds every report of, which the reading thread reads from the newest records,
    // so that the engine does not send those reports again: they reach their members through the sequencers
    // (docs/availability/far_back_catch_up.md, section 2). With [catch_up] send_every_report it carries 0, and the
    // engine sends every report again.
    pubsub_itc_fw::WalFollowStart started{};
    started.message.request_number = view.request_number;
    started.message.after_seq_no = last_seq_no;
    started.message.serving_through_seq_no = wal_head;
    started.message.application_value = 0;
    started.application_value_from_wal = !config_.send_every_report;
    const ServingWalFollowers::EngineServing serving{
        asking_to_lead ? ServingWalFollowers::EngineKind::caught_up_to_lead : ServingWalFollowers::EngineKind::caught_up_to_follow, started};

    // A negative position is an engine saying it holds nothing and has applied nothing of this
    // venue's record -- a process that found no region where a predecessor would have left one.
    // It is not behind by the whole log; it is new. Sending it the retained history would
    // rebuild a book out of orders it never held, and issue a report to a member for every one,
    // so it is placed at the head and told nothing.
    //
    // The cost is stated rather than hidden: an order this venue took and no engine ever
    // applied is not recovered by an instance that starts this way. Recovering it needs an
    // engine that can say where it had got to, which is what the region is for.
    if (last_seq_no < 0) {
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Warning,
                   "SequencerThread: WalFollowRequest from connection {} carries no position -- the engine holds nothing and is placed at head={} without "
                   "catch-up. Any order taken and not yet applied is not recovered by this instance",
                   connection_id.get_value(), wal_head);
        // Through the reading thread, so that the start of the answer reaches the engine after anything it was still
        // sending this connection: it sends the engine only the orders released after the head. An engine that asked to
        // lead, which it does only holding a lease, or always with high availability off, is then sent orders, and the
        // orders held while no engine led go to it (docs/availability/voided_commands.md, section 5.1); one that is
        // starting leaves order routing where it is.
        serving_.serve_engine(connection_id, wal_head, serving);
        return;
    }

    // The reading thread reads the WAL and sends the orders, and this thread carries on; the engine is answered when it
    // is handed over (ServingWalFollowers::follower_handed_over). Orders released meanwhile reach it too.
    PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info,
               "SequencerThread: WalFollowRequest from connection {} last_seq_no={} ({}) -- the reading thread sends it the orders after that, up "
               "to the last released, now {}",
               connection_id.get_value(), last_seq_no, asking_to_lead ? "asking to lead" : "starting, not asking to lead", wal_head);
    serving_.serve_engine(connection_id, last_seq_no, serving);
}

bool SequencerThread::stream_wal_record_to_me(const pubsub_itc_fw::ConnectionID& connection_id, int64_t record_id, int16_t pdu_id, const uint8_t* pdu_payload,
                                              size_t pdu_size, int64_t /*wall_time_ns*/) {
    // Each stored WAL record is a WalRecord envelope. Orders and cancels are sent to the engine, which
    // unwraps the envelope and reads wall_time_ns as the sequencing time; execution reports are outputs,
    // not inputs, and are not sent.
    if (pdu_id != pubsub_itc_fw_app::WalRecord::message_pdu_id) {
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Warning, "SequencerThread: catch-up -- record seq={} is not a WalRecord (pdu_id={}) -- skipping",
                   record_id, pdu_id);
        return false;
    }
    pubsub_itc_fw_app::WalRecord envelope{};
    const EngineRecordFromWal found = engine_record_from_wal(pdu_id, pdu_payload, pdu_size, decode_arena_buffer(), envelope);
    if (found == EngineRecordFromWal::NotDecodable) {
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Error, "SequencerThread: catch-up -- failed to decode envelope seq={} -- skipping", record_id);
        return false;
    }
    if (found != EngineRecordFromWal::ForEngine) {
        return false;
    }
    send_pdu(connection_id, pubsub_itc_fw_app::WalRecord::message_pdu_id, record_id, envelope);
    return true;
}

} // namespaces

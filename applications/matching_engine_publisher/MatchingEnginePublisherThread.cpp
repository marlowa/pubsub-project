// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include "MatchingEnginePublisherThread.hpp"
#include "MatchingEnginePublisherConfiguration.hpp"
#include "ReplayStop.hpp"

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <fmt/format.h>

#include <pubsub_itc_fw/AllocatorConfiguration.hpp>
#include <pubsub_itc_fw/ApplicationThread.hpp>
#include <pubsub_itc_fw/ApplicationThreadConfiguration.hpp>
#include <pubsub_itc_fw/BumpAllocator.hpp>
#include <pubsub_itc_fw/ConfigurationException.hpp>
#include <pubsub_itc_fw/ConnectionID.hpp>
#include <pubsub_itc_fw/CpuLayout.hpp>
#include <pubsub_itc_fw/EventMessage.hpp>
#include <pubsub_itc_fw/FwLogLevel.hpp>
#include <pubsub_itc_fw/LeaderStatement.hpp>
#include <pubsub_itc_fw/LeaseTiming.hpp>
#include <pubsub_itc_fw/LoggingMacros.hpp>
#include <pubsub_itc_fw/PeerStatementsFlag.hpp>
#include <pubsub_itc_fw/PrometheusEndpoint.hpp>
#include <pubsub_itc_fw/QueueConfiguration.hpp>
#include <pubsub_itc_fw/QuillLogger.hpp>
#include <pubsub_itc_fw/Reactor.hpp>
#include <pubsub_itc_fw/ReactorControlCommand.hpp>
#include <pubsub_itc_fw/RequiredValue.hpp>
#include <pubsub_itc_fw/TestEventChannel.hpp>
#include <pubsub_itc_fw/ThreadID.hpp>
#include <pubsub_itc_fw/TimerType.hpp>
#include <pubsub_itc_fw/TopicPublisher.hpp>
#include <pubsub_itc_fw/TradingDayOfFile.hpp>
#include <pubsub_itc_fw/WalCursor.hpp>
#include <pubsub_itc_fw/WalEntryContents.hpp>
#include <pubsub_itc_fw/WalPosition.hpp>
#include <replication_messages.hpp>
#include <test_events.hpp>
#include <venue_messages.hpp>

#include <LeasePairNumbers.hpp>
#include <PublishedRecordFromEnvelope.hpp>
#include <RecorderSubscriberId.hpp>
#include <lease_messages.hpp>
#include <matching_engine_publisher_test_events.hpp>
#include <topics.hpp>
#include <topics_registry.hpp>

namespace matching_engine_publisher {

// Recognised topics and the pdu ids that belong to each are owned by the generated
// registry (topics_registry.hpp, from pubsub.dsl): pubsub_itc_fw_app::Topic,
// topic_from_name(), pdu_in_topic(). No topic names or application pdu ids are
// hardcoded here.

namespace {

// The arbiter pool's identity as a voter in deciding which publisher leads. The publishers are 1 and 2.
constexpr int64_t arbiter_pool_voter_id = 3;

// How often the leading publisher works out how long the oldest execution report the order activity recorder has not
// acknowledged has been waiting. The age it reports can be short by up to this much.
constexpr std::chrono::seconds recorder_backlog_check_interval{1};
// In a replay at a rate, how often the records the rate allows by then are written into the WAL. Short, so that they arrive
// steadily and not in bursts.
constexpr std::chrono::milliseconds replay_writing_interval{1};

// The name the publisher's thread gives in its test events.
constexpr const char* thread_name = "MepThread";

pubsub_itc_fw::QueueConfiguration make_queue_config() {
    pubsub_itc_fw::QueueConfiguration configuration{};
    configuration.low_watermark = 1;
    configuration.high_watermark = 64;
    return configuration;
}

pubsub_itc_fw::AllocatorConfiguration make_allocator_config(const MatchingEnginePublisherConfiguration& config, pubsub_itc_fw::QuillLogger& logger) {
    pubsub_itc_fw::AllocatorConfiguration configuration{};
    configuration.pool_name = "MepPool";
    configuration.objects_per_pool = config.event_queue_pool_objects_per_slab;
    configuration.initial_pools = config.event_queue_pool_initial_slabs;
    configuration.handler_for_pool_exhausted = [&logger](void*, int objects_per_pool) {
        PUBSUB_LOG(logger, pubsub_itc_fw::FwLogLevel::Error, "MepPool exhausted: chaining new pool slab ({} objects)", objects_per_pool);
    };
    return configuration;
}

} // namespaces

MatchingEnginePublisherThread::MatchingEnginePublisherThread(pubsub_itc_fw::ApplicationThread::ConstructorToken token, pubsub_itc_fw::QuillLogger& logger,
                                                             pubsub_itc_fw::Reactor& reactor, const MatchingEnginePublisherConfiguration& config)
    : ApplicationThread(token, logger, reactor, thread_name, pubsub_itc_fw::ThreadID{1}, make_queue_config(), make_allocator_config(config, logger),
                        pubsub_itc_fw::ApplicationThreadConfiguration{})
    , config_(config)
    , follower_name_("mep_" + std::to_string(config.instance_id))
    , orders_inbound_service_("inbound:" + std::to_string(config.orders_listen_port))
    , execution_report_inbound_service_("inbound:" + std::to_string(config.execution_report_listen_port))
    , technical_events_inbound_service_("inbound:" + std::to_string(config.technical_events_listen_port))
    , peer_inbound_service_("inbound:" + std::to_string(config.peer_listen_port))
    , orders_publisher_(
          *this, std::string(pubsub_itc_fw_app::to_string(pubsub_itc_fw_app::Topic::orders)),
          [](int16_t pdu_id) { return pubsub_itc_fw_app::pdu_in_topic(pdu_id, pubsub_itc_fw_app::Topic::orders); }, wal_, 0,
          pubsub_itc_fw::TopicPublisher::default_max_records_per_page, fix_common::make_envelope_record_reader(envelope_arena_bytes))
    , execution_report_publisher_(
          *this, std::string(pubsub_itc_fw_app::to_string(pubsub_itc_fw_app::Topic::execution_reports)),
          [](int16_t pdu_id) { return pubsub_itc_fw_app::pdu_in_topic(pdu_id, pubsub_itc_fw_app::Topic::execution_reports); }, wal_, 0,
          pubsub_itc_fw::TopicPublisher::default_max_records_per_page, fix_common::make_envelope_record_reader(envelope_arena_bytes))
    , technical_events_publisher_(
          *this, std::string(pubsub_itc_fw_app::to_string(pubsub_itc_fw_app::Topic::technical_events)),
          [](int16_t pdu_id) { return pubsub_itc_fw_app::pdu_in_topic(pdu_id, pubsub_itc_fw_app::Topic::technical_events); }, wal_, 0,
          pubsub_itc_fw::TopicPublisher::default_max_records_per_page, fix_common::make_envelope_record_reader(envelope_arena_bytes)) {
    register_extra_thread(last_state_.writer_pthread_id(), last_state_thread_name);
    if (config.recorder_backlog_enabled) {
        recorder_backlog_.emplace(config.recorder_backlog_alarm_after, recorder_backlog_check_interval);
        register_recorder_backlog_metrics();
    }
}

void MatchingEnginePublisherThread::register_recorder_backlog_metrics() {
    constexpr const char* scope = "publisher_thread";
    pubsub_itc_fw::PrometheusEndpoint& metrics = get_reactor().metrics();
    recorder_records_behind_gauge_ =
        metrics.register_gauge(scope, "recorder_records_behind",
                               "Records of the publisher's WAL from the last execution report the order activity recorder acknowledged to the newest written");
    recorder_oldest_waiting_age_gauge_ = metrics.register_gauge(
        scope, "recorder_oldest_waiting_age_seconds",
        "Seconds the oldest execution report the order activity recorder has not acknowledged has waited, up to one second less than the true "
        "time; 0 when none is waiting");
    recorder_backlog_alarm_after_gauge_ = metrics.register_gauge(
        scope, "recorder_backlog_alarm_after_seconds", "backlog_alarm_after: how long an execution report may wait before the backlog alarm is raised");
    recorder_backlog_alarm_raised_gauge_ =
        metrics.register_gauge(scope, "recorder_backlog_alarm_raised", "1 while the alarm that the order activity recorder is behind is raised, 0 otherwise");
    recorder_backlog_alarm_after_gauge_.set(std::chrono::duration<double>(config_.recorder_backlog_alarm_after).count());
}

void MatchingEnginePublisherThread::refuse_a_wal_of_another_day() const {
    const std::optional<std::vector<uint8_t>> first = wal_.first_entry();
    if (!first.has_value()) {
        return;
    }
    // The trading day is read from the first record's message: the sequencer's start of day, a TechnicalEvent that states
    // the day. The publisher keeps each record in the sequencer's envelope, so the message is read from inside it.
    int32_t recorded = 0;
    const std::optional<pubsub_itc_fw::WalEntryContents> contents = pubsub_itc_fw::read_wal_entry_contents(first->data(), first->size());
    if (contents.has_value() && contents->pdu_id == static_cast<int16_t>(pubsub_itc_fw_app::TechnicalEvent::message_pdu_id)) {
        std::vector<uint8_t> envelope_arena(envelope_arena_bytes);
        pubsub_itc_fw::PublishedRecordContents published{};
        if (fix_common::published_record_from_envelope(*contents, envelope_arena, published)) {
            std::vector<uint8_t> arena(published.payload_size + 1024);
            pubsub_itc_fw::BumpAllocator allocator(arena.data(), arena.size());
            size_t arena_bytes_needed = 0;
            size_t bytes_consumed = 0;
            pubsub_itc_fw_app::TechnicalEventView event{};
            if (pubsub_itc_fw_app::decode(event, published.payload, published.payload_size, bytes_consumed, allocator, arena_bytes_needed)) {
                recorded = event.trading_day;
            }
        }
    }
    if (recorded == config_.trading_day) {
        return;
    }
    // The publisher's WAL is a copy of the sequencer's, the record of one trading day. One from another day is never taken
    // for a restart of this one (BUG-0137), and is left exactly as it was.
    // TEST CONTRACT -- ha_test.py matches "refusing to start" and "trading day" in this Error.
    const std::string problem = pubsub_itc_fw::another_days_file(config_.wal_directory, recorded, config_.trading_day);
    PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Error, "MepThread: refusing to start for trading day {} -- {}. The WAL is left as it was: {}",
               config_.trading_day, problem, pubsub_itc_fw::another_days_files_remedy);
    throw pubsub_itc_fw::ConfigurationException(problem);
}

void MatchingEnginePublisherThread::on_initial_event() {
    // As the sequencer does, and for the same reason: the log's helper thread would otherwise
    // inherit this thread's processor, which is reserved for the order path. See BUG-0093.
    pubsub_itc_fw::CpuLayout helper_layout;
    const auto [helper_layout_loaded, helper_layout_error] = helper_layout.load(config_.cpu_layout_file, config_.cpu_layout_component);
    if (helper_layout_loaded) {
        wal_.set_helper_cores(helper_layout.background_cores());
    }
    wal_.set_segments_kept_ready(config_.wal_segments_kept_ready);
    wal_.set_warning_sink([this](const std::string& message) { PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Warning, "MepThread: {}", message); });
    if (!helper_layout_loaded) {
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Warning,
                   "MepThread: could not read the CPU layout, so the log's helper thread stays where it lands: {}", helper_layout_error);
    }

    int64_t recovered_seq = 0;
    if (!config_.replay) {
        recovered_seq = wal_.open(config_.wal_directory, config_.wal_segment_size, nullptr);
    } else if (config_.replay_source_directory.empty()) {
        recovered_seq = open_the_day_to_replay();
    } else {
        recovered_seq = open_the_day_to_replay_at_a_rate();
    }
    refuse_a_wal_of_another_day();
    // A publisher wants every record of the day, so one whose WAL is empty asks from the first record.
    follower_client_.emplace(follower_name_, true, recovered_seq > 0 ? recovered_seq : 0, follow_links_);
    if (recovered_seq > 0) {
        // Each topic tells its subscribers the newest record in the WAL, which includes the records recovered here.
        orders_publisher_.note_recovered_head(recovered_seq);
        execution_report_publisher_.note_recovered_head(recovered_seq);
        technical_events_publisher_.note_recovered_head(recovered_seq);
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info, "MepThread: WAL open complete: recovered seq_no={} record_count={}", recovered_seq,
                   wal_.record_count());
    } else {
        PUBSUB_LOG_STR(get_logger(), pubsub_itc_fw::FwLogLevel::Info, "MepThread: WAL is fresh");
    }

    wal_snapshot_timer_id_ = create_timer(pubsub_itc_fw::TimerType(pubsub_itc_fw::TimerType::Recurring));
    start_timer(wal_snapshot_timer_id_, std::chrono::seconds(config_.snapshot_interval_seconds));
    // Started at the end of the day, if the publisher is to stay up after it.
    end_of_day_timer_id_ = create_timer(pubsub_itc_fw::TimerType(pubsub_itc_fw::TimerType::SingleShot));
    if (!config_.replay_source_directory.empty()) {
        // Started when writing the replay starts.
        replay_writing_timer_id_ = create_timer(pubsub_itc_fw::TimerType(pubsub_itc_fw::TimerType::Recurring));
    }

    if (config_.test_events.enabled) {
        test_events_.emplace(test_event_links_, config_.test_events.component, static_cast<int64_t>(config_.instance_id), thread_name);
    }
    if (recorder_backlog_.has_value()) {
        recorder_backlog_timer_id_ = create_timer(pubsub_itc_fw::TimerType(pubsub_itc_fw::TimerType::Recurring));
        start_timer(recorder_backlog_timer_id_, recorder_backlog_check_interval);
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info,
                   "MepThread: while this publisher leads, it reports at Critical when an execution report has waited longer than {} ms for the "
                   "order activity recorder to acknowledge it",
                   config_.recorder_backlog_alarm_after.count());
    } else {
        PUBSUB_LOG_STR(get_logger(), pubsub_itc_fw::FwLogLevel::Info,
                       "MepThread: the environment does not run the order activity recorder, so this publisher does not measure how far behind it is");
    }

    // Publish nothing until this instance actually becomes leader (adopt_role flips this).
    set_publisher_role(pubsub_itc_fw_app::Role::unknown);

    if (!config_.ha_enabled) {
        ++epoch_;
        adopt_role(pubsub_itc_fw_app::Role::leader);
        PUBSUB_LOG_STR(get_logger(), pubsub_itc_fw::FwLogLevel::Info, "MepThread: ha_enabled=false -- starting as leader");
    } else {
        // Instance ids are 1 for the primary and 2 for the secondary, so the peer is the other one.
        // The publisher keeps no epoch on disk, so it starts knowing none.
        const auto self_id = static_cast<int64_t>(config_.instance_id);
        const int64_t peer_id = self_id == 1 ? 2 : 1;
        lease_agent_.emplace("MepThread", get_logger(), lease_links_, fix_common::pair_id_of(pubsub_itc_fw_app::ComponentGroup::matching_engine_publisher),
                             self_id, peer_id, arbiter_pool_voter_id, "the arbiter", config_.lease, std::chrono::steady_clock::now(), 0,
                             pubsub_itc_fw::PeerStatementsFlag{pubsub_itc_fw::PeerStatementsFlag::PeerAlwaysMayLead});
        lease_tick_timer_id_ = create_recurring_timer_checked_between_messages();
        start_timer(lease_tick_timer_id_, pubsub_itc_fw::LeaseTiming::tick_interval);
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info,
                   "MepThread: ha_enabled=true -- leading only while the peer or the arbiter grants a lease (period={} ms)", config_.lease.period.count());
    }
}

int64_t MatchingEnginePublisherThread::open_the_day_to_replay() {
    // Every record is read, whatever snapshot the WAL holds, because the newest execution report in it is the day's last, which
    // the recorder must acknowledge before the day is published whole.
    int64_t execution_reports = 0;
    const int64_t last_seq_no = wal_.open(
        config_.wal_directory, config_.wal_segment_size,
        [this, &execution_reports](int64_t seq_no, int16_t pdu_id, const uint8_t* /*payload*/, size_t /*payload_size*/, int64_t /*wall_time_ns*/,
                                   int32_t /*leader_epoch*/) {
            if (pubsub_itc_fw_app::pdu_in_topic(pdu_id, pubsub_itc_fw_app::Topic::execution_reports)) {
                recorder_backlog_->report_written(seq_no);
                ++execution_reports;
            }
        },
        pubsub_itc_fw::WalOpenMode{pubsub_itc_fw::WalOpenMode::IgnoreSnapshot});
    if (last_seq_no == 0) {
        const std::string problem = fmt::format("the WAL in {} holds no records, so there is no day to publish again", config_.wal_directory);
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Error, "MepThread: refusing to replay trading day {} -- {}", config_.trading_day, problem);
        throw pubsub_itc_fw::ConfigurationException(problem);
    }
    PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info,
               "MepThread: replaying trading day {} from the WAL in {}: {} records, of which {} are execution reports, the last at seq={}. This publisher "
               "follows no sequencer and leads at once; it stops once the order activity recorder has subscribed and then stopped",
               config_.trading_day, config_.wal_directory, last_seq_no, execution_reports, recorder_backlog().newest_written());
    return last_seq_no;
}

int64_t MatchingEnginePublisherThread::open_the_day_to_replay_at_a_rate() {
    int64_t records = 0;
    int64_t execution_reports = 0;
    pubsub_itc_fw::WalCursor counting;
    counting.open(config_.replay_source_directory, pubsub_itc_fw::WalPosition{});
    int64_t seq_no = 0;
    const uint8_t* entry = nullptr;
    size_t size = 0;
    while (counting.read_next(seq_no, entry, size)) {
        const std::optional<pubsub_itc_fw::WalEntryContents> contents = pubsub_itc_fw::read_wal_entry_contents(entry, size);
        ++records;
        if (contents.has_value() && pubsub_itc_fw_app::pdu_in_topic(contents->pdu_id, pubsub_itc_fw_app::Topic::execution_reports)) {
            ++execution_reports;
        }
    }
    if (records == 0) {
        const std::string problem = fmt::format("the WAL in {} holds no records, so there is no day to publish again", config_.replay_source_directory);
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Error, "MepThread: refusing to replay trading day {} -- {}", config_.trading_day, problem);
        throw pubsub_itc_fw::ConfigurationException(problem);
    }
    if (wal_.open(config_.wal_directory, config_.wal_segment_size, nullptr) != 0) {
        const std::string problem =
            fmt::format("the WAL in {}, which the records are written into at the rate, already holds records; it must be new", config_.wal_directory);
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Error, "MepThread: refusing to replay trading day {} -- {}", config_.trading_day, problem);
        throw pubsub_itc_fw::ConfigurationException(problem);
    }
    replay_source_.open(config_.replay_source_directory, pubsub_itc_fw::WalPosition{});
    PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info,
               "MepThread: replaying trading day {} from the WAL in {}: {} records, of which {} are execution reports. Once the order activity "
               "recorder subscribes they are written into the WAL in {} at {} execution reports a second, as on a trading day",
               config_.trading_day, config_.replay_source_directory, records, execution_reports, config_.wal_directory,
               config_.replay_execution_reports_per_second);
    return 0;
}

void MatchingEnginePublisherThread::start_writing_the_replay() {
    if (!replay_writing_timer_id_.has_value() || timer_is_running(*replay_writing_timer_id_) || replay_writing_finished_) {
        return;
    }
    replay_pace_.emplace(config_.replay_execution_reports_per_second, std::chrono::steady_clock::now());
    start_timer(*replay_writing_timer_id_, replay_writing_interval);
    write_the_replay_at_its_rate();
}

void MatchingEnginePublisherThread::write_the_replay_at_its_rate() {
    const auto now = std::chrono::steady_clock::now();
    const int64_t allowed = pubsub_itc_fw::required_value(replay_pace_, "MatchingEnginePublisherThread: the pace of the replay").allowed_by(now);
    int64_t seq_no = 0;
    const uint8_t* entry = nullptr;
    size_t size = 0;
    while (replay_reports_written_ < allowed) {
        if (!replay_source_.read_next(seq_no, entry, size)) {
            stop_timer(pubsub_itc_fw::required_value(replay_writing_timer_id_, "MatchingEnginePublisherThread: the timer that writes the replay"));
            replay_writing_finished_ = true;
            const auto elapsed = std::chrono::duration<double>(
                now - pubsub_itc_fw::required_value(replay_pace_, "MatchingEnginePublisherThread: the pace of the replay").started());
            PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info,
                       "MepThread: every record of the replay is in the WAL: {} execution reports in {:.3f} s, {:.0f} a second", replay_reports_written_,
                       elapsed.count(), static_cast<double>(replay_reports_written_) / elapsed.count());
            return;
        }
        const std::optional<pubsub_itc_fw::WalEntryContents> contents = pubsub_itc_fw::read_wal_entry_contents(entry, size);
        if (!contents.has_value()) {
            continue;
        }
        wal_.append(seq_no, contents->pdu_id, contents->bytes, static_cast<int>(contents->size), contents->wall_time_ns, contents->leader_epoch);
        if (pubsub_itc_fw_app::pdu_in_topic(contents->pdu_id, pubsub_itc_fw_app::Topic::execution_reports)) {
            ++replay_reports_written_;
        }
        publish_the_appended_record(seq_no, contents->pdu_id);
    }
}

void MatchingEnginePublisherThread::publish_the_appended_record(int64_t seq_no, int16_t pdu_id) {
    if (recorder_backlog_.has_value() && pubsub_itc_fw_app::pdu_in_topic(pdu_id, pubsub_itc_fw_app::Topic::execution_reports)) {
        recorder_backlog_->report_written(seq_no);
    }
    orders_publisher_.notify_record_appended(seq_no, pdu_id);
    execution_report_publisher_.notify_record_appended(seq_no, pdu_id);
    technical_events_publisher_.notify_record_appended(seq_no, pdu_id);
}

void MatchingEnginePublisherThread::stop_when_the_replay_is_done() {
    const int64_t acknowledged_through = recorder_backlog().acknowledged_through();
    const int64_t last_report = recorder_backlog().newest_written();
    // The recorder always subscribes to the technical events, which tell it the day has ended, and to the execution reports only when
    // the day has any, so either subscription says it is running.
    const bool recorder_subscribed = execution_report_publisher_.has_subscriber(fix_common::is_recorder_subscriber_id) ||
                                     technical_events_publisher_.has_subscriber(fix_common::is_recorder_subscriber_id);
    const ReplayStop::Decision decision = replay_stop_.decide(recorder_subscribed, acknowledged_through, last_report);
    if (decision == ReplayStop::Decision::NothingYet) {
        return;
    }
    recorder_subscribed_at_the_end_ = true;
    if (decision == ReplayStop::Decision::Stop) {
        report_stopping_for_the_end_of_day_to_test(IncompleteDay::NotReported, acknowledged_through, last_report);
        stop_for_end_of_day(fmt::format("the order activity recorder acknowledged every execution report of trading day {}, up to seq={}, and stopped: "
                                        "the day has been published again",
                                        config_.trading_day, last_report));
        return;
    }
    // Critical, as for an incomplete day at the end of a trading day: the people who run the venue must know the day's external
    // record is still not complete.
    PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Critical,
               "MepThread: the replay of trading day {} is incomplete: the order activity recorder stopped having acknowledged the execution reports "
               "only up to seq={}, while the day's last execution report is seq={}. The day's archived WALs must be kept, and the replay run again",
               config_.trading_day, acknowledged_through, last_report);
    report_stopping_for_the_end_of_day_to_test(IncompleteDay::Reported, acknowledged_through, last_report);
    // A replay exists only to complete the day, so one that did not has failed, and the publisher's exit status says so to the
    // procedure that started it.
    get_reactor().shutdown_for_a_failure(
        fmt::format("the order activity recorder stopped before acknowledging every execution report of trading day {}", config_.trading_day));
}

void MatchingEnginePublisherThread::on_app_ready_event() {
    if (test_events_.has_value()) {
        connect_to_service(std::string(pubsub_itc_fw::TestEventChannel::service_name));
    }
    if (config_.replay) {
        // The day is in the WAL already, and no sequencer runs during a replay.
        return;
    }
    connect_to_service("sequencer");
    connect_to_service("sequencer_secondary");
    if (config_.ha_enabled) {
        connect_to_service("arbiter_primary");
        connect_to_service("arbiter_secondary");
        connect_to_service("peer");
    }
}

void MatchingEnginePublisherThread::on_connection_established(pubsub_itc_fw::ConnectionID id) {
    if (test_events_.has_value() && test_events_->on_connection_established(id)) {
        if (role_ != pubsub_itc_fw_app::Role::unknown) {
            // A role taken before the connection was made, so that the test learns it whenever it connects.
            report_role_to_test(pubsub_itc_fw_app::Role::unknown);
        }
        return;
    }
    const std::string_view service = id.service_name();

    if (service == "sequencer" || service == "sequencer_secondary") {
        if (service == "sequencer") {
            sequencer_connection_id_ = id;
        } else {
            sequencer_secondary_connection_id_ = id;
        }
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info, "MepThread: {} connection {} established -- asking to be sent the records after {}", service,
                   id.get_value(), follower_client().last_seq_no());
        follower_client().on_connected(id);
    } else if (service == "arbiter_primary") {
        arbiter_primary_connection_id_ = id;
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info, "MepThread: arbiter-primary connection {} established", id.get_value());
    } else if (service == "arbiter_secondary") {
        arbiter_secondary_connection_id_ = id;
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info, "MepThread: arbiter-secondary connection {} established", id.get_value());
    } else if (service == "peer") {
        peer_connection_id_ = id;
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info, "MepThread: outbound peer connection {} established", id.get_value());
    } else if (service == peer_inbound_service_) {
        peer_inbound_connection_id_ = id;
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info, "MepThread: inbound peer connection {} established", id.get_value());
    } else if (service == orders_inbound_service_ || service == execution_report_inbound_service_ || service == technical_events_inbound_service_) {
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info,
                   "MepThread: topic subscriber connection {} established on {} -- awaiting TopicSubscribeRequest", id.get_value(), service);
    }
}

void MatchingEnginePublisherThread::on_connection_lost(const pubsub_itc_fw::ConnectionID& id, const std::string& reason) {
    if (test_events_.has_value() && test_events_->on_connection_lost(id, reason)) {
        PUBSUB_LOG(get_logger(), departure_level(), "MepThread: the connection to the test's event listener is lost ({}) -- no more test events are sent",
                   reason);
        return;
    }
    if (id == sequencer_connection_id_) {
        sequencer_connection_id_ = pubsub_itc_fw::ConnectionID{};
        follower_client().on_disconnected(id);
        PUBSUB_LOG(get_logger(), departure_level(), "MepThread: sequencer (primary) connection {} lost: {}", id.get_value(), reason);
    } else if (id == sequencer_secondary_connection_id_) {
        sequencer_secondary_connection_id_ = pubsub_itc_fw::ConnectionID{};
        follower_client().on_disconnected(id);
        PUBSUB_LOG(get_logger(), departure_level(), "MepThread: sequencer (secondary) connection {} lost: {}", id.get_value(), reason);
    } else if (id == peer_connection_id_) {
        peer_connection_id_ = pubsub_itc_fw::ConnectionID{};
        PUBSUB_LOG(get_logger(), departure_level(), "MepThread: outbound peer connection {} lost: {}", id.get_value(), reason);
    } else if (id == peer_inbound_connection_id_) {
        peer_inbound_connection_id_ = pubsub_itc_fw::ConnectionID{};
        PUBSUB_LOG(get_logger(), departure_level(), "MepThread: inbound peer connection {} lost: {}", id.get_value(), reason);
    } else if (id == arbiter_primary_connection_id_) {
        arbiter_primary_connection_id_ = pubsub_itc_fw::ConnectionID{};
        PUBSUB_LOG(get_logger(), departure_level(), "MepThread: arbiter-primary connection {} lost: {}", id.get_value(), reason);
    } else if (id == arbiter_secondary_connection_id_) {
        arbiter_secondary_connection_id_ = pubsub_itc_fw::ConnectionID{};
        PUBSUB_LOG(get_logger(), departure_level(), "MepThread: arbiter-secondary connection {} lost: {}", id.get_value(), reason);
    } else {
        // Topic subscriber connection (or already gone): the owning publisher tears down
        // its data+control pair; the others no-op on a connection they do not own.
        orders_publisher_.on_connection_lost(id);
        execution_report_publisher_.on_connection_lost(id);
        technical_events_publisher_.on_connection_lost(id);
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info, "MepThread: connection {} lost: {}", id.get_value(), reason);
    }
}

void MatchingEnginePublisherThread::on_connection_writable(pubsub_itc_fw::ConnectionID id) {
    // The socket can accept another frame: let the owning publisher stream the next page.
    orders_publisher_.on_connection_writable(id);
    execution_report_publisher_.on_connection_writable(id);
    technical_events_publisher_.on_connection_writable(id);
}

void MatchingEnginePublisherThread::on_framework_pdu_message(const pubsub_itc_fw::EventMessage& message) {
    if (test_events_.has_value() && test_events_->on_framework_pdu_message(message)) {
        release_pdu_payload(message);
        return;
    }
    const pubsub_itc_fw::ConnectionID& connection_id = message.connection_id();
    const std::string_view service = connection_id.service_name();

    // Peer PDUs.
    if (connection_id == peer_connection_id_ || connection_id == peer_inbound_connection_id_) {
        handle_peer_pdu(connection_id, message);
        release_pdu_payload(message);
        return;
    }

    // Arbiter PDUs: the active arbiter's answers to this publisher's lease requests.
    if (connection_id == arbiter_primary_connection_id_ || connection_id == arbiter_secondary_connection_id_) {
        if (message.pdu_id() == pubsub_itc_fw::LeaseGrant::message_pdu_id) {
            handle_lease_grant(message);
        } else if (message.pdu_id() == pubsub_itc_fw::LeaseRefusal::message_pdu_id) {
            handle_lease_refusal(message);
        } else {
            PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Warning, "MepThread: unexpected PDU {} from an arbiter -- dropping", message.pdu_id());
        }
        release_pdu_payload(message);
        return;
    }

    // What the sequencers send this publisher as it follows their WAL.
    if (connection_id == sequencer_connection_id_ || connection_id == sequencer_secondary_connection_id_) {
        if (message.pdu_id() == pubsub_itc_fw_app::WalRecord::message_pdu_id) {
            handle_wal_record_from_sequencer(connection_id, message);
        } else if (message.pdu_id() == pubsub_itc_fw::WalFollowStarted::message_pdu_id) {
            handle_follow_started(connection_id, message);
        } else if (message.pdu_id() == pubsub_itc_fw::WalFollowCaughtUp::message_pdu_id) {
            handle_follow_caught_up(connection_id, message);
        } else if (message.pdu_id() == pubsub_itc_fw::WalFollowDeclined::message_pdu_id) {
            follower_client().on_declined(connection_id);
            PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info, "MepThread: the sequencer on connection {} does not lead, and declined",
                       connection_id.get_value());
        } else if (message.pdu_id() == pubsub_itc_fw::WalLeaderChanged::message_pdu_id) {
            handle_leader_changed(connection_id, message);
        } else if (message.pdu_id() == pubsub_itc_fw::WalHeldRequest::message_pdu_id) {
            handle_held_request(connection_id, message);
        } else {
            PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Warning, "MepThread: unexpected PDU {} from sequencer connection {} -- dropping",
                       message.pdu_id(), connection_id.get_value());
        }
        release_pdu_payload(message);
        return;
    }

    // Topic subscriber PDUs.
    if (service == orders_inbound_service_ || service == execution_report_inbound_service_ || service == technical_events_inbound_service_) {
        if (message.pdu_id() == pubsub_itc_fw::TopicSubscribeRequest::message_pdu_id) {
            handle_topic_subscribe_request(connection_id, message);
        } else if (message.pdu_id() == pubsub_itc_fw::TopicAck::message_pdu_id) {
            handle_topic_ack(connection_id, message);
        } else {
            PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Warning, "MepThread: unexpected PDU {} from topic subscriber {} -- dropping", message.pdu_id(),
                       connection_id.get_value());
        }
        release_pdu_payload(message);
        return;
    }

    PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Warning, "MepThread: PDU on unrecognised connection {} ({}) -- dropping", connection_id.get_value(),
               service);
    release_pdu_payload(message);
}

void MatchingEnginePublisherThread::on_timer_event(pubsub_itc_fw::TimerID id) {
    if (id == wal_snapshot_timer_id_) {
        try {
            wal_.take_snapshot();
            PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info, "MepThread: WAL snapshot taken: last_seq_no={} record_count={}", wal_.last_seq_no(),
                       wal_.record_count());
        } catch (const std::exception& ex) {
            PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Error, "MepThread: WAL snapshot failed: {}", ex.what());
        }
        return;
    }

    if (id == lease_tick_timer_id_) {
        act_on(pubsub_itc_fw::required_value(lease_agent_, "MatchingEnginePublisherThread: the lease agent").on_tick(std::chrono::steady_clock::now()));
        return;
    }

    if (replay_writing_timer_id_.has_value() && id == *replay_writing_timer_id_) {
        write_the_replay_at_its_rate();
        return;
    }

    if (id == recorder_backlog_timer_id_) {
        if (config_.replay) {
            // A replay that gives the recorder the whole day at once has the whole day waiting from the start, so the backlog
            // would say nothing useful. One at a rate writes the records as a trading day does, so its backlog is measured and
            // reported in the same way.
            if (!config_.replay_source_directory.empty()) {
                check_recorder_backlog();
            }
            stop_when_the_replay_is_done();
            return;
        }
        check_recorder_backlog();
        stop_if_the_day_is_done();
        return;
    }

    if (id == end_of_day_timer_id_) {
        stop_if_the_day_is_done();
        return;
    }
}

void MatchingEnginePublisherThread::on_itc_message([[maybe_unused]] const pubsub_itc_fw::EventMessage& message) {}

pubsub_itc_fw::ConnectionID MatchingEnginePublisherThread::peer_active_connection() const {
    return peer_connection_id_.is_valid() ? peer_connection_id_ : peer_inbound_connection_id_;
}

void MatchingEnginePublisherThread::adopt_role(pubsub_itc_fw_app::Role new_role) {
    if (new_role == role_) {
        return;
    }
    const auto transition_level = (role_ == pubsub_itc_fw_app::Role::unknown) ? pubsub_itc_fw::FwLogLevel::Info : pubsub_itc_fw::FwLogLevel::Warning;
    PUBSUB_LOG(get_logger(), transition_level, "MepThread: role transition {} -> {} (epoch={})", pubsub_itc_fw_app::to_string(role_),
               pubsub_itc_fw_app::to_string(new_role), epoch_);
    const pubsub_itc_fw_app::Role old_role = role_;
    role_ = new_role;
    // A publisher replaying a day has every record of it already, and follows no sequencer it could ask.
    accepts_subscriptions_once_caught_up_ = new_role == pubsub_itc_fw_app::Role::leader && !config_.replay;
    if (accepts_subscriptions_once_caught_up_) {
        // Asked again even if it had caught up before: the publisher that led until now may have been sent a record that this one was not.
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info,
                   "MepThread: this publisher leads, and accepts subscriptions once the leading sequencer has sent it every record after {}",
                   follower_client().last_seq_no());
        follower_client().ask_again();
    } else {
        set_publisher_role(new_role);
    }
    report_role_to_test(old_role);
    if (recorder_backlog_.has_value()) {
        if (new_role == pubsub_itc_fw_app::Role::leader) {
            recorder_backlog_->start_watching(std::chrono::steady_clock::now());
        } else if (recorder_backlog_->stop_watching()) {
            PUBSUB_LOG_STR(get_logger(), pubsub_itc_fw::FwLogLevel::Info,
                           "MepThread: this publisher no longer leads, so it no longer reports how far behind the order activity recorder is. The "
                           "publisher that leads now reports it, and says again that the recorder is behind if it still is");
            report_recorder_backlog_to_test();
        }
    }
    if (new_role == pubsub_itc_fw_app::Role::follower) {
        // Stop publishing and drop all topic subscribers so they rediscover the new leader.
        orders_publisher_.drop_all_subscribers();
        execution_report_publisher_.drop_all_subscribers();
        technical_events_publisher_.drop_all_subscribers();
    }
}

void MatchingEnginePublisherThread::accept_subscriptions_if_waiting() {
    if (!accepts_subscriptions_once_caught_up_) {
        return;
    }
    accepts_subscriptions_once_caught_up_ = false;
    PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info,
               "MepThread: this publisher leads and holds every record up to {}, so it accepts subscriptions from now on", follower_client().last_seq_no());
    set_publisher_role(role_);
}

void MatchingEnginePublisherThread::act_on(pubsub_itc_fw::PairLeaseAgent::Change change) {
    epoch_ = pubsub_itc_fw::required_value(lease_agent_, "MatchingEnginePublisherThread: the lease agent").highest_epoch();
    if (keeps_the_lead_until_it_stops_ &&
        (change == pubsub_itc_fw::PairLeaseAgent::Change::StoppedLeading || change == pubsub_itc_fw::PairLeaseAgent::Change::AgreedPeerLeads)) {
        if (!said_the_lease_ran_out_after_the_end_) {
            said_the_lease_ran_out_after_the_end_ = true;
            PUBSUB_LOG_STR(get_logger(), pubsub_itc_fw::FwLogLevel::Info,
                           "MepThread: this publisher's lease has run out, as it must once the day has ended and the arbiters have stopped. It goes "
                           "on leading until it stops for the end of day");
        }
        return;
    }
    switch (change) {
        case pubsub_itc_fw::PairLeaseAgent::Change::BecameLeader:
            adopt_role(pubsub_itc_fw_app::Role::leader);
            break;
        case pubsub_itc_fw::PairLeaseAgent::Change::StoppedLeading:
        case pubsub_itc_fw::PairLeaseAgent::Change::AgreedPeerLeads:
            adopt_role(pubsub_itc_fw_app::Role::follower);
            break;
        case pubsub_itc_fw::PairLeaseAgent::Change::Nothing:
            break;
    }
}

void MatchingEnginePublisherThread::PublisherLeaseLinks::send_request_to_peer(const pubsub_itc_fw::LeaseRequest& request) {
    const pubsub_itc_fw::ConnectionID peer = owner_.peer_active_connection();
    if (peer.is_valid()) {
        owner_.send_pdu(peer, pubsub_itc_fw::LeaseRequest::message_pdu_id, 0, request);
    }
}

void MatchingEnginePublisherThread::PublisherLeaseLinks::send_request_to_third_voter(const pubsub_itc_fw::LeaseRequest& request) {
    // Both arbiters: only the active one answers, and which one that is may have changed.
    for (const pubsub_itc_fw::ConnectionID& connection_id : {owner_.arbiter_primary_connection_id_, owner_.arbiter_secondary_connection_id_}) {
        if (connection_id.is_valid()) {
            owner_.send_pdu(connection_id, pubsub_itc_fw::LeaseRequest::message_pdu_id, 0, request);
        }
    }
}

void MatchingEnginePublisherThread::PublisherLeaseLinks::send_grant(const pubsub_itc_fw::ConnectionID& connection_id, const pubsub_itc_fw::LeaseGrant& grant) {
    owner_.send_pdu(connection_id, pubsub_itc_fw::LeaseGrant::message_pdu_id, 0, grant);
}

void MatchingEnginePublisherThread::PublisherLeaseLinks::send_refusal(const pubsub_itc_fw::ConnectionID& connection_id,
                                                                      const pubsub_itc_fw::LeaseRefusal& refusal) {
    owner_.send_pdu(connection_id, pubsub_itc_fw::LeaseRefusal::message_pdu_id, 0, refusal);
}

void MatchingEnginePublisherThread::handle_lease_request(const pubsub_itc_fw::ConnectionID& connection_id, const pubsub_itc_fw::EventMessage& message) {
    auto& arena_buffer = decode_arena_buffer();
    pubsub_itc_fw::BumpAllocator arena(arena_buffer.data(), arena_buffer.size());
    arena.reset();
    size_t arena_needed = 0;
    size_t consumed = 0;
    pubsub_itc_fw::LeaseRequestView request{};
    if (!pubsub_itc_fw::decode(request, message.payload(), static_cast<size_t>(message.payload_size()), consumed, arena, arena_needed)) {
        PUBSUB_LOG_STR(get_logger(), pubsub_itc_fw::FwLogLevel::Error, "MepThread: failed to decode LeaseRequest -- dropping");
        return;
    }
    if (fix_common::group_of(request.pair_id) != pubsub_itc_fw_app::ComponentGroup::matching_engine_publisher || !lease_agent_.has_value()) {
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Warning, "MepThread: LeaseRequest for group={} on the peer link -- dropping",
                   pubsub_itc_fw_app::to_string(fix_common::group_of(request.pair_id)));
        return;
    }
    act_on(lease_agent_->on_request(
        connection_id, request.candidate_instance_id, request.epoch, request.request_id,
        pubsub_itc_fw::LeaderStatement{request.statement_leader_id, request.statement_epoch, request.statement_number, request.peer_may_lead},
        std::chrono::steady_clock::now()));
}

void MatchingEnginePublisherThread::handle_lease_grant(const pubsub_itc_fw::EventMessage& message) {
    auto& arena_buffer = decode_arena_buffer();
    pubsub_itc_fw::BumpAllocator arena(arena_buffer.data(), arena_buffer.size());
    arena.reset();
    size_t arena_needed = 0;
    size_t consumed = 0;
    pubsub_itc_fw::LeaseGrantView grant{};
    if (!pubsub_itc_fw::decode(grant, message.payload(), static_cast<size_t>(message.payload_size()), consumed, arena, arena_needed)) {
        PUBSUB_LOG_STR(get_logger(), pubsub_itc_fw::FwLogLevel::Error, "MepThread: failed to decode LeaseGrant -- dropping");
        return;
    }
    if (fix_common::group_of(grant.pair_id) != pubsub_itc_fw_app::ComponentGroup::matching_engine_publisher || !lease_agent_.has_value()) {
        return;
    }
    act_on(lease_agent_->on_grant(grant.voter_instance_id, grant.epoch, grant.request_id, grant.echoed_statement_number, std::chrono::steady_clock::now()));
}

void MatchingEnginePublisherThread::handle_lease_refusal(const pubsub_itc_fw::EventMessage& message) {
    auto& arena_buffer = decode_arena_buffer();
    pubsub_itc_fw::BumpAllocator arena(arena_buffer.data(), arena_buffer.size());
    arena.reset();
    size_t arena_needed = 0;
    size_t consumed = 0;
    pubsub_itc_fw::LeaseRefusalView refusal{};
    if (!pubsub_itc_fw::decode(refusal, message.payload(), static_cast<size_t>(message.payload_size()), consumed, arena, arena_needed)) {
        PUBSUB_LOG_STR(get_logger(), pubsub_itc_fw::FwLogLevel::Error, "MepThread: failed to decode LeaseRefusal -- dropping");
        return;
    }
    if (fix_common::group_of(refusal.pair_id) != pubsub_itc_fw_app::ComponentGroup::matching_engine_publisher || !lease_agent_.has_value()) {
        return;
    }
    act_on(lease_agent_->on_refusal(refusal.voter_instance_id, refusal.highest_epoch, refusal.request_id, refusal.reason, std::chrono::steady_clock::now()));
}

void MatchingEnginePublisherThread::handle_peer_pdu(const pubsub_itc_fw::ConnectionID& connection_id, const pubsub_itc_fw::EventMessage& message) {
    const auto pdu_id = message.pdu_id();
    if (pdu_id == pubsub_itc_fw::LeaseRequest::message_pdu_id) {
        handle_lease_request(connection_id, message);
    } else if (pdu_id == pubsub_itc_fw::LeaseGrant::message_pdu_id) {
        handle_lease_grant(message);
    } else if (pdu_id == pubsub_itc_fw::LeaseRefusal::message_pdu_id) {
        handle_lease_refusal(message);
    } else {
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Warning, "MepThread: unknown peer PDU {} -- dropping", pdu_id);
    }
}

void MatchingEnginePublisherThread::PublisherFollowLinks::send_follow_request(const pubsub_itc_fw::ConnectionID& to,
                                                                              const pubsub_itc_fw::WalFollowRequest& request) {
    owner_.send_pdu(to, pubsub_itc_fw::WalFollowRequest::message_pdu_id, 0, request);
}

void MatchingEnginePublisherThread::handle_follow_started(const pubsub_itc_fw::ConnectionID& connection_id, const pubsub_itc_fw::EventMessage& message) {
    auto& arena_buffer = decode_arena_buffer();
    pubsub_itc_fw::BumpAllocator arena(arena_buffer.data(), arena_buffer.size());
    arena.reset();
    size_t arena_needed = 0;
    size_t consumed = 0;
    pubsub_itc_fw::WalFollowStartedView started{};
    if (!pubsub_itc_fw::decode(started, message.payload(), static_cast<size_t>(message.payload_size()), consumed, arena, arena_needed)) {
        PUBSUB_LOG_STR(get_logger(), pubsub_itc_fw::FwLogLevel::Error, "MepThread: failed to decode WalFollowStarted -- dropping");
        return;
    }
    follower_client().on_started(connection_id, started);
    PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info,
               "MepThread: the sequencer on connection {} has started to answer request {}, with the records after {}", connection_id.get_value(),
               started.request_number, started.after_seq_no);
}

void MatchingEnginePublisherThread::handle_follow_caught_up(const pubsub_itc_fw::ConnectionID& connection_id, const pubsub_itc_fw::EventMessage& message) {
    auto& arena_buffer = decode_arena_buffer();
    pubsub_itc_fw::BumpAllocator arena(arena_buffer.data(), arena_buffer.size());
    arena.reset();
    size_t arena_needed = 0;
    size_t consumed = 0;
    pubsub_itc_fw::WalFollowCaughtUpView caught_up{};
    if (!pubsub_itc_fw::decode(caught_up, message.payload(), static_cast<size_t>(message.payload_size()), consumed, arena, arena_needed)) {
        PUBSUB_LOG_STR(get_logger(), pubsub_itc_fw::FwLogLevel::Error, "MepThread: failed to decode WalFollowCaughtUp -- dropping");
        return;
    }
    const pubsub_itc_fw::WalFollowerClient::CaughtUpVerdict verdict = follower_client().on_caught_up(connection_id, caught_up);
    if (verdict == pubsub_itc_fw::WalFollowerClient::CaughtUpVerdict::ForAnEarlierRequest) {
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info,
                   "MepThread: the sequencer on connection {} says it has finished answering request {}, which is not the latest asked -- ignored",
                   connection_id.get_value(), caught_up.request_number);
        return;
    }
    if (verdict == pubsub_itc_fw::WalFollowerClient::CaughtUpVerdict::CountMismatch) {
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Warning,
                   "MepThread: the sequencer on connection {} says it sent {} record(s), which is not how many arrived -- asked again from record {}",
                   connection_id.get_value(), caught_up.records_sent, follower_client_->last_seq_no());
        return;
    }
    PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info,
               "MepThread: caught up from the sequencer on connection {} through record {} ({} sent) -- each record from here arrives as it is committed",
               connection_id.get_value(), follower_client_->last_seq_no(), caught_up.records_sent);
    accept_subscriptions_if_waiting();
}

void MatchingEnginePublisherThread::handle_leader_changed(const pubsub_itc_fw::ConnectionID& connection_id, const pubsub_itc_fw::EventMessage& message) {
    auto& arena_buffer = decode_arena_buffer();
    pubsub_itc_fw::BumpAllocator arena(arena_buffer.data(), arena_buffer.size());
    arena.reset();
    size_t arena_needed = 0;
    size_t consumed = 0;
    pubsub_itc_fw::WalLeaderChangedView changed{};
    if (!pubsub_itc_fw::decode(changed, message.payload(), static_cast<size_t>(message.payload_size()), consumed, arena, arena_needed)) {
        PUBSUB_LOG_STR(get_logger(), pubsub_itc_fw::FwLogLevel::Error, "MepThread: failed to decode WalLeaderChanged -- dropping");
        return;
    }
    PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info,
               "MepThread: the sequencer on connection {} now leads (epoch={}) -- asking it for the records after {}", connection_id.get_value(), changed.epoch,
               follower_client().last_seq_no());
    follower_client().on_leader_changed(connection_id);
}

void MatchingEnginePublisherThread::handle_held_request(const pubsub_itc_fw::ConnectionID& connection_id, const pubsub_itc_fw::EventMessage& message) {
    auto& arena_buffer = decode_arena_buffer();
    pubsub_itc_fw::BumpAllocator arena(arena_buffer.data(), arena_buffer.size());
    arena.reset();
    size_t arena_needed = 0;
    size_t consumed = 0;
    pubsub_itc_fw::WalHeldRequestView request{};
    if (!pubsub_itc_fw::decode(request, message.payload(), static_cast<size_t>(message.payload_size()), consumed, arena, arena_needed)) {
        PUBSUB_LOG_STR(get_logger(), pubsub_itc_fw::FwLogLevel::Error, "MepThread: failed to decode WalHeldRequest -- dropping");
        return;
    }
    // The client says -1 before it holds anything; the reply says zero, as the message defines.
    const int64_t held_through = std::max<int64_t>(0, follower_client().last_seq_no());
    // Asked once a second until the copy is complete; the sequencer logs each change in what the copies hold.
    PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Debug,
               "MepThread: the sequencer on connection {} asks how far this publisher's copy of the WAL goes, waiting for record {} -- it holds every "
               "record up to {}",
               connection_id.get_value(), request.wanted_through, held_through);
    pubsub_itc_fw::WalHeldReply reply{};
    reply.last_seq_no = held_through;
    send_pdu(connection_id, pubsub_itc_fw::WalHeldReply::message_pdu_id, 0, reply);
}

void MatchingEnginePublisherThread::handle_wal_record_from_sequencer(const pubsub_itc_fw::ConnectionID& connection_id,
                                                                     const pubsub_itc_fw::EventMessage& message) {
    auto& arena_buffer = decode_arena_buffer();
    pubsub_itc_fw::BumpAllocator arena(arena_buffer.data(), arena_buffer.size());
    arena.reset();
    size_t arena_needed = 0;
    size_t consumed = 0;
    pubsub_itc_fw_app::WalRecordView view{};
    if (!pubsub_itc_fw_app::decode(view, message.payload(), static_cast<size_t>(message.payload_size()), consumed, arena, arena_needed)) {
        PUBSUB_LOG_STR(get_logger(), pubsub_itc_fw::FwLogLevel::Error, "MepThread: failed to decode WalRecord from sequencer -- dropping");
        return;
    }

    // Only the record after the last one held is written. One already held arrives when a request is made
    // again; one further on means records were lost on the way, and the client has asked again.
    switch (follower_client().on_record(connection_id, view.seq_no)) {
        case pubsub_itc_fw::WalFollowerClient::RecordVerdict::Accept:
            break;
        case pubsub_itc_fw::WalFollowerClient::RecordVerdict::AlreadyHeld:
            PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Debug, "MepThread: record {} from connection {} is held already -- dropped", view.seq_no,
                       connection_id.get_value());
            return;
        case pubsub_itc_fw::WalFollowerClient::RecordVerdict::ForAnEarlierRequest:
            PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Debug,
                       "MepThread: record {} from connection {} answers an earlier request, still on its way -- dropped", view.seq_no,
                       connection_id.get_value());
            return;
        case pubsub_itc_fw::WalFollowerClient::RecordVerdict::Gap:
            PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Warning,
                       "MepThread: record {} from connection {} does not follow the last held -- dropped, and asked again from record {}", view.seq_no,
                       connection_id.get_value(), follower_client().last_seq_no());
            return;
    }

    // The envelope is written as it arrived, so that this WAL holds the sequencer's record byte for byte, and a
    // subscriber can be told whose order each record concerns. It is written under the type of the message inside it,
    // by which each topic chooses its records.
    wal_.append(view.seq_no, view.pdu_id, message.payload(), message.payload_size(), view.wall_time_ns, view.has_leader_epoch ? view.leader_epoch : 0);
    PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Debug, "MepThread: WalRecord seq={} pdu_id={} written to MEP WAL", view.seq_no, view.pdu_id);

    // The record is now in the WAL; wake each publisher so it streams the new record to any
    // caught-up subscriber. Each filters by topic membership and only publishes while leader.
    // A TechnicalEvent is noted before it is published: a subscriber that receives the end of the day stops at once, and
    // this publisher must already know the day has ended when it sees that subscriber leave.
    if (view.pdu_id == static_cast<int16_t>(pubsub_itc_fw_app::TechnicalEvent::message_pdu_id)) {
        note_technical_event(view.seq_no, view.payload.data, view.payload.size);
    }
    publish_the_appended_record(view.seq_no, view.pdu_id);
}

void MatchingEnginePublisherThread::note_technical_event(int64_t seq_no, const uint8_t* bytes, size_t size) {
    std::vector<uint8_t> arena(size + 1024);
    pubsub_itc_fw::BumpAllocator allocator(arena.data(), arena.size());
    size_t arena_bytes_needed = 0;
    size_t bytes_consumed = 0;
    pubsub_itc_fw_app::TechnicalEventView event{};
    if (!pubsub_itc_fw_app::decode(event, bytes, size, bytes_consumed, allocator, arena_bytes_needed)) {
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Error, "MepThread: the TechnicalEvent at seq={} did not decode -- its phase is not recorded",
                   seq_no);
        return;
    }
    if (last_phase_recorded_ == event.phase) {
        return;
    }
    if (event.phase == pubsub_itc_fw_app::TradingPhase::EndOfDayEnd) {
        // The other components stop from now on; their leaving is expected (docs/venue/start_and_end_of_day.md, section
        // 4.4).
        note_the_day_has_ended();
        // The end is the last record of the day, so this publisher holds them all, and the sequencers may stop before they can say so.
        accept_subscriptions_if_waiting();
    }
    last_state_.record(event.phase);
    last_phase_recorded_ = event.phase;
    if (event.phase == pubsub_itc_fw_app::TradingPhase::EndOfDayBegin) {
        end_of_day_stop_.last_execution_report_is(event.last_execution_report_seq_no);
        return;
    }
    if (event.phase != pubsub_itc_fw_app::TradingPhase::EndOfDayEnd) {
        return;
    }
    end_of_day_seq_no_ = seq_no;
    end_of_day_stop_.day_ended(std::chrono::steady_clock::now());
    // The arbiters stop on the end-of-day end, so a leader's lease cannot be renewed from now on, and runs out while this publisher
    // stays up. The publisher that leads now goes on leading until it stops (docs/pubsub/oar_external_stream.md, section 13.6): with no
    // arbiter running, no other publisher can be given the lead.
    keeps_the_lead_until_it_stops_ = role_ == pubsub_itc_fw_app::Role::leader;
    // Noted now, because a recorder that gives up the day stops before this publisher does.
    recorder_subscribed_at_the_end_ = execution_report_publisher_.has_subscriber(fix_common::is_recorder_subscriber_id);
    if (end_of_day_stop_.waits_for_the_recorder()) {
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info,
                   "MepThread: the end-of-day end of trading day {} at seq={} is in this publisher's copy of the WAL -- staying up {} s, so that a "
                   "subscriber reconnecting meanwhile still receives it, and, while this publisher leads, until the order activity recorder has "
                   "acknowledged the day's last execution report, seq={}, for no longer than {} ms; then stopping for the end of day",
                   config_.trading_day, seq_no, config_.stay_up_after_the_end_seconds,
                   end_of_day_stop_.last_execution_report(recorder_backlog_->newest_written()),
                   std::chrono::duration_cast<std::chrono::milliseconds>(end_of_day_stop_.longest_wait_for_the_recorder()).count());
    } else {
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info,
                   "MepThread: the end-of-day end of trading day {} at seq={} is in this publisher's copy of the WAL -- staying up {} s, so that a "
                   "subscriber reconnecting meanwhile still receives it, then stopping for the end of day",
                   config_.trading_day, seq_no, config_.stay_up_after_the_end_seconds);
    }
    if (config_.stay_up_after_the_end_seconds > 0) {
        start_timer(end_of_day_timer_id_, std::chrono::seconds(config_.stay_up_after_the_end_seconds));
    }
    stop_if_the_day_is_done();
}

void MatchingEnginePublisherThread::stop_if_the_day_is_done() {
    const bool leads = role_ == pubsub_itc_fw_app::Role::leader;
    const int64_t acknowledged_through = recorder_backlog_.has_value() ? recorder_backlog_->acknowledged_through() : 0;
    const int64_t newest_written = recorder_backlog_.has_value() ? recorder_backlog_->newest_written() : 0;
    const EndOfDayStop::Decision decision = end_of_day_stop_.decide(std::chrono::steady_clock::now(), leads, acknowledged_through, newest_written);
    if (decision == EndOfDayStop::Decision::NothingYet) {
        return;
    }
    // The next start must find the end on the disk, or the component would take itself to have the day still to do.
    last_state_.wait_until_written();
    const std::string the_end = fmt::format("the end-of-day end of trading day {} at seq={}, published, and the time to stay up after it passed",
                                            config_.trading_day, end_of_day_seq_no_);
    const int64_t last_report = end_of_day_stop_.last_execution_report(newest_written);
    if (decision == EndOfDayStop::Decision::Stop) {
        report_stopping_for_the_end_of_day_to_test(IncompleteDay::NotReported, acknowledged_through, last_report);
        stop_for_end_of_day(end_of_day_stop_.waits_for_the_recorder() && leads
                                ? fmt::format("{}, and the order activity recorder acknowledged every execution report of the day", the_end)
                                : the_end);
        return;
    }
    // Critical, because that is what production monitoring watches for in syslog. The day has ended as usual; only the record
    // in the external messaging system is incomplete, and the rest of it is in the day's archived WALs.
    PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Critical,
               "MepThread: the external record of trading day {} is incomplete: {} ms after the end of the day, the order activity recorder had "
               "acknowledged the execution reports only up to seq={}, while the day's last execution report is seq={}. {}. The day's archived WALs "
               "must be kept until the record has been completed from them",
               config_.trading_day, std::chrono::duration_cast<std::chrono::milliseconds>(end_of_day_stop_.longest_wait_for_the_recorder()).count(),
               acknowledged_through, last_report,
               recorder_subscribed_at_the_end_
                   ? "A recorder was subscribed to the execution_reports topic when the day ended, so one was running, but it did not get every "
                     "event confirmed by the external messaging system in time"
                   : "No recorder was subscribed to the execution_reports topic when the day ended, so none was running, or none could reach this "
                     "publisher");
    report_stopping_for_the_end_of_day_to_test(IncompleteDay::Reported, acknowledged_through, last_report);
    stop_for_end_of_day(fmt::format("{}, with the day's external record incomplete", the_end));
}

void MatchingEnginePublisherThread::handle_topic_subscribe_request(const pubsub_itc_fw::ConnectionID& connection_id,
                                                                   const pubsub_itc_fw::EventMessage& message) {
    auto& arena_buffer = decode_arena_buffer();
    pubsub_itc_fw::BumpAllocator arena(arena_buffer.data(), arena_buffer.size());
    arena.reset();
    size_t arena_needed = 0;
    size_t consumed = 0;
    pubsub_itc_fw::TopicSubscribeRequestView view{};
    if (!pubsub_itc_fw::decode(view, message.payload(), static_cast<size_t>(message.payload_size()), consumed, arena, arena_needed)) {
        PUBSUB_LOG_STR(get_logger(), pubsub_itc_fw::FwLogLevel::Error, "MepThread: failed to decode TopicSubscribeRequest -- dropping");
        return;
    }

    const std::string subscriber_id(view.subscriber_id);
    const std::string topic_name(view.topic_name);

    PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info, "MepThread: TopicSubscribeRequest subscriber_id={} topic={} from_seq_no={} conn={}",
               subscriber_id, topic_name, view.from_seq_no, connection_id.get_value());

    // Route by topic to the owning publisher. The publisher handles the not-leader reply,
    // orphan pre-emption, the subscribe ack, and socket-paced streaming from the shared WAL;
    // an unknown topic is rejected here. Data and control channels both arrive here (they
    // carry the same topic_name) and route to the same publisher.
    pubsub_itc_fw_app::Topic topic{};
    if (!pubsub_itc_fw_app::topic_from_name(topic_name, topic)) {
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Warning, "MepThread: unknown topic '{}' from subscriber {} -- disconnecting", topic_name,
                   subscriber_id);
        topic_disconnect(connection_id);
        return;
    }
    if (config_.replay && fix_common::is_recorder_subscriber_id(subscriber_id)) {
        replay_stop_.recorder_subscribed();
        start_writing_the_replay();
    }
    switch (topic) {
        case pubsub_itc_fw_app::Topic::orders:
            orders_publisher_.on_subscribe_request(connection_id, view);
            return;
        case pubsub_itc_fw_app::Topic::execution_reports:
            // The recorder asks for the execution reports after the last one it has found in the external messaging system, so
            // everything up to that one has been published.
            if (recorder_backlog_.has_value() && fix_common::is_recorder_subscriber_id(subscriber_id)) {
                recorder_backlog_->acknowledged(view.from_seq_no);
                stop_if_the_day_is_done();
            }
            execution_report_publisher_.on_subscribe_request(connection_id, view);
            return;
        case pubsub_itc_fw_app::Topic::technical_events:
            technical_events_publisher_.on_subscribe_request(connection_id, view);
            return;
    }
}

void MatchingEnginePublisherThread::handle_topic_ack(const pubsub_itc_fw::ConnectionID& connection_id, const pubsub_itc_fw::EventMessage& message) {
    auto& arena_buffer = decode_arena_buffer();
    pubsub_itc_fw::BumpAllocator arena(arena_buffer.data(), arena_buffer.size());
    arena.reset();
    size_t arena_needed = 0;
    size_t consumed = 0;
    pubsub_itc_fw::TopicAckView view{};
    if (!pubsub_itc_fw::decode(view, message.payload(), static_cast<size_t>(message.payload_size()), consumed, arena, arena_needed)) {
        PUBSUB_LOG_STR(get_logger(), pubsub_itc_fw::FwLogLevel::Error, "MepThread: failed to decode TopicAck -- dropping");
        return;
    }

    // Fan to every publisher; only the one that owns this connection acts (the ack is the
    // F2 truncation cursor + drives the lag policy). The MEP's WAL truncation itself is a
    // no-op (see topic_truncate_wal).
    if (recorder_backlog_.has_value()) {
        const std::optional<std::string> subscriber = execution_report_publisher_.subscriber_using(connection_id);
        if (subscriber.has_value() && fix_common::is_recorder_subscriber_id(*subscriber)) {
            recorder_backlog_->acknowledged(view.last_seq_no);
            stop_if_the_day_is_done();
        }
    }
    orders_publisher_.on_ack(connection_id, view);
    execution_report_publisher_.on_ack(connection_id, view);
    technical_events_publisher_.on_ack(connection_id, view);
    PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Debug, "MepThread: TopicAck conn={} last_seq_no={}", connection_id.get_value(), view.last_seq_no);
}

void MatchingEnginePublisherThread::check_recorder_backlog() {
    const auto now = std::chrono::steady_clock::now();
    const RecorderBacklogAlarm::Change change = recorder_backlog().check(now);
    // Only the leading publisher is acknowledged, so a publisher that follows would show every record it has written as behind; it
    // shows none. The recorder may also acknowledge past the newest report written here, when it found later ones already stored.
    recorder_records_behind_gauge_.set(recorder_backlog().watching() ? static_cast<double>(std::max<int64_t>(0, recorder_backlog().newest_written() -
                                                                                                                    recorder_backlog().acknowledged_through()))
                                                                     : 0.0);
    recorder_oldest_waiting_age_gauge_.set(std::chrono::duration<double>(recorder_backlog().waiting_age(now)).count());
    recorder_backlog_alarm_raised_gauge_.set(recorder_backlog().raised() ? 1.0 : 0.0);
    if (change == RecorderBacklogAlarm::Change::None) {
        return;
    }
    if (change == RecorderBacklogAlarm::Change::Raised) {
        const bool recorder_subscribed = execution_report_publisher_.has_subscriber(fix_common::is_recorder_subscriber_id);
        const auto waited = std::chrono::duration_cast<std::chrono::milliseconds>(recorder_backlog_->waiting_age(now));
        // Critical, because that is what production monitoring watches for in syslog. Trading is not stopped: the execution
        // reports are kept in this publisher's WAL, and the recorder publishes them when it can.
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Critical,
                   "MepThread: the order activity recorder is behind. The oldest execution report it has not acknowledged has waited at least {} ms, "
                   "longer than the {} ms allowed. The last execution report acknowledged is {}, and the newest written is {}. {}. Trading goes on, "
                   "and the recorder publishes the waiting execution reports when it can, because they are kept in the WAL",
                   waited.count(), config_.recorder_backlog_alarm_after.count(), recorder_backlog_->acknowledged_through(), recorder_backlog_->newest_written(),
                   recorder_subscribed ? "A recorder is subscribed to the execution_reports topic, so it is running, but is not getting events "
                                         "confirmed by the external messaging system as fast as execution reports arrive"
                                       : "No recorder is subscribed to the execution_reports topic, so none is running, or none can reach this publisher");
        report_recorder_backlog_to_test();
        return;
    }
    PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info,
               "MepThread: the order activity recorder has caught up. Every execution report written before the last check has been acknowledged, "
               "up to {}",
               recorder_backlog_->acknowledged_through());
    report_recorder_backlog_to_test();
}

void MatchingEnginePublisherThread::report_role_to_test(pubsub_itc_fw_app::Role old_role) {
    if (!test_events_.has_value()) {
        return;
    }
    const auto as_told_to_a_test = [](pubsub_itc_fw_app::Role role) {
        switch (role) {
            case pubsub_itc_fw_app::Role::leader:
                return pubsub_itc_fw::LeadershipRole::Leader;
            case pubsub_itc_fw_app::Role::follower:
                return pubsub_itc_fw::LeadershipRole::Follower;
            default:
                return pubsub_itc_fw::LeadershipRole::Unknown;
        }
    };
    test_events_->role_changed("MepThread", static_cast<int64_t>(config_.instance_id), as_told_to_a_test(old_role), as_told_to_a_test(role_), epoch_);
}

void MatchingEnginePublisherThread::report_stopping_for_the_end_of_day_to_test(IncompleteDay incomplete_day, int64_t acknowledged_through,
                                                                               int64_t last_report) {
    const bool leads = role_ == pubsub_itc_fw_app::Role::leader;
    if (!test_events_.has_value()) {
        return;
    }
    pubsub_itc_fw_app::PublisherStoppedForTheEndOfDay event{};
    event.leading = leads;
    event.waited_for_the_recorder = leads && end_of_day_stop_.waits_for_the_recorder();
    event.reported_incomplete = incomplete_day == IncompleteDay::Reported;
    event.acknowledged_through = acknowledged_through;
    event.last_execution_report = last_report;
    event.recorder_subscribed = recorder_subscribed_at_the_end_;
    event.milliseconds_after_the_end =
        std::chrono::duration_cast<std::chrono::milliseconds>(end_of_day_stop_.since_the_end(std::chrono::steady_clock::now())).count();
    test_events_->send_event(pubsub_itc_fw_app::PublisherStoppedForTheEndOfDay::message_pdu_id, event);
}

void MatchingEnginePublisherThread::report_recorder_backlog_to_test() {
    if (!test_events_.has_value()) {
        return;
    }
    pubsub_itc_fw_app::RecorderBacklogChanged event{};
    event.behind = recorder_backlog().raised();
    event.leading = role_ == pubsub_itc_fw_app::Role::leader;
    event.waited_milliseconds = std::chrono::duration_cast<std::chrono::milliseconds>(recorder_backlog().waiting_age(std::chrono::steady_clock::now())).count();
    event.acknowledged_through = recorder_backlog().acknowledged_through();
    event.newest_written = recorder_backlog().newest_written();
    event.recorder_subscribed = execution_report_publisher_.has_subscriber(fix_common::is_recorder_subscriber_id);
    test_events_->send_event(pubsub_itc_fw_app::RecorderBacklogChanged::message_pdu_id, event);
}

void MatchingEnginePublisherThread::PublisherTestEventLinks::send_test_event(const pubsub_itc_fw::ConnectionID& connection, int16_t pdu_id,
                                                                             const uint8_t* bytes, size_t size) {
    owner_.send_pdu_payload(connection, pdu_id, 0, bytes, size);
}

void MatchingEnginePublisherThread::set_publisher_role(pubsub_itc_fw_app::Role role) {
    const bool is_leader = (role == pubsub_itc_fw_app::Role::leader);
    orders_publisher_.set_leader(is_leader);
    execution_report_publisher_.set_leader(is_leader);
    technical_events_publisher_.set_leader(is_leader);
}

// TopicPublisherHost -- each publisher decides what to send; this thread does it

void MatchingEnginePublisherThread::topic_send_subscribe_ack(pubsub_itc_fw::ConnectionID connection_id, const pubsub_itc_fw::TopicSubscribeAck& ack) {
    send_pdu(connection_id, pubsub_itc_fw::TopicSubscribeAck::message_pdu_id, 0, ack);
}

void MatchingEnginePublisherThread::topic_send_page(pubsub_itc_fw::ConnectionID connection_id, int64_t seq_no, const pubsub_itc_fw::TopicPage& page) {
    send_pdu(connection_id, pubsub_itc_fw::TopicPage::message_pdu_id, seq_no, page);
}

void MatchingEnginePublisherThread::topic_send_not_leader(pubsub_itc_fw::ConnectionID connection_id, const pubsub_itc_fw::TopicNotLeader& not_leader) {
    send_pdu(connection_id, pubsub_itc_fw::TopicNotLeader::message_pdu_id, 0, not_leader);
}

void MatchingEnginePublisherThread::topic_send_lagged(pubsub_itc_fw::ConnectionID control_connection_id, const pubsub_itc_fw::TopicLagged& lagged) {
    send_pdu(control_connection_id, pubsub_itc_fw::TopicLagged::message_pdu_id, 0, lagged);
}

void MatchingEnginePublisherThread::topic_disconnect(pubsub_itc_fw::ConnectionID connection_id) {
    pubsub_itc_fw::ReactorControlCommand command(pubsub_itc_fw::ReactorControlCommand::CommandTag::Disconnect);
    command.connection_id_ = connection_id;
    get_reactor().enqueue_control_command(command);
}

void MatchingEnginePublisherThread::topic_request_writable_notification(pubsub_itc_fw::ConnectionID connection_id) {
    request_writable_notification(connection_id);
}

void MatchingEnginePublisherThread::topic_truncate_wal(int64_t /*safe_seq_no*/) {
    // No-op. This MEP's WAL is shared by both topics and its retention is governed by the
    // periodic wal_snapshot (durability) policy, not by topic acks. Ack-driven reclamation
    // over a shared multi-topic WAL would have to truncate to the global minimum across BOTH
    // publishers' subscriber sets; that is deferred (see docs/pubsub/mep_rewire_and_oar.md,
    // "Wrinkle A"). on_ack still advances each publisher's cursor for the lag policy.
}

} // namespaces

// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include "RecorderThread.hpp"

#include <algorithm>
#include <cstddef>
#include <tuple>
#include <utility>

#include <fmt/format.h>

#include <external_messaging/DeclaredTopic.hpp>
#include <external_messaging/ExternalMessage.hpp>
#include <pubsub_itc_fw/AllocatorConfiguration.hpp>
#include <pubsub_itc_fw/ApplicationThreadConfiguration.hpp>
#include <pubsub_itc_fw/BumpAllocator.hpp>
#include <pubsub_itc_fw/FwLogLevel.hpp>
#include <pubsub_itc_fw/LoggingMacros.hpp>
#include <pubsub_itc_fw/QueueConfiguration.hpp>
#include <pubsub_itc_fw/TechnicalEventsSubscription.hpp>
#include <pubsub_itc_fw/ThreadID.hpp>
#include <pubsub_itc_fw/TopicAcknowledgeWhen.hpp>
#include <pubsub_itc_fw/WalFollowing.hpp>

#include <leader_follower.hpp>
#include <order_events.hpp>

namespace order_activity_recorder {

namespace {

using external_messaging::ProducerReport;
using external_messaging::PublishOutcome;
using pubsub_itc_fw::FwLogLevel;

constexpr const char* subscriber_id = "order_activity_recorder";

// How often the time limits are looked at. Being a little late with them does no harm.
constexpr auto check_interval = std::chrono::milliseconds{100};

// While events are being confirmed the publisher is told of the progress once in this many records, and at once when everything
// delivered is finished with.
constexpr int acknowledge_interval = 256;

pubsub_itc_fw::QueueConfiguration make_queue_config() {
    pubsub_itc_fw::QueueConfiguration configuration{};
    configuration.low_watermark = 1;
    configuration.high_watermark = 64;
    return configuration;
}

pubsub_itc_fw::AllocatorConfiguration make_allocator_config(const OrderActivityRecorderConfiguration& config, pubsub_itc_fw::QuillLogger& logger) {
    pubsub_itc_fw::AllocatorConfiguration configuration{};
    configuration.pool_name = "RecorderPool";
    configuration.objects_per_pool = config.event_queue_pool_objects_per_slab;
    configuration.initial_pools = config.event_queue_pool_initial_slabs;
    configuration.handler_for_pool_exhausted = [&logger](void* /*context*/, int objects_per_pool) {
        PUBSUB_LOG(logger, FwLogLevel::Error, "RecorderPool exhausted: chaining new pool slab ({} objects)", objects_per_pool);
    };
    return configuration;
}

pubsub_itc_fw::ApplicationThreadConfiguration make_thread_config() {
    pubsub_itc_fw::ApplicationThreadConfiguration configuration;
    configuration.metrics_scope = "recorder_thread";
    return configuration;
}

std::vector<std::string> publisher_services(const OrderActivityRecorderConfiguration& config) {
    std::vector<std::string> services{RecorderThread::publisher_primary_service};
    if (config.ha_enabled) {
        services.emplace_back(RecorderThread::publisher_secondary_service);
    }
    return services;
}

external_messaging::DeclaredTopic order_events_topic() {
    return external_messaging::DeclaredTopic(order_events::ExternalTopic::order_events);
}

} // namespaces

RecorderThread::RecorderThread(ConstructorToken token, pubsub_itc_fw::QuillLogger& logger, pubsub_itc_fw::Reactor& reactor,
                               const OrderActivityRecorderConfiguration& config, ProducerMaker make_producer)
    : TopicSubscriberThread(token, logger, reactor, "RecorderThread", pubsub_itc_fw::ThreadID{1}, make_queue_config(), make_allocator_config(config, logger),
                            make_thread_config(), publisher_services(config), subscriber_id, "execution_reports", 0, acknowledge_interval,
                            pubsub_itc_fw::TopicAcknowledgeWhen::Finished)
    , producer_config_(config.external_messaging.producer.value())
    , technical_event_services_(config.technical_events.publisher_services())
    , make_producer_(std::move(make_producer))
    , encoder_(logger, producer_config_.producer_identity)
    , alarm_(producer_config_.cannot_store_alarm_after)
    , technical_events_(*this, subscriber_id, std::string(pubsub_itc_fw::TechnicalEventsSubscription::topic_name), 0,
                        [this](const pubsub_itc_fw::TopicRecordView& record) { on_technical_event(record); }) {}

// The base class's version connects to the publishers of the execution reports. start_publishing_after() calls it, when it is
// known which record to start after.
void RecorderThread::on_initial_event() {
    for (const std::string& service : technical_event_services_) {
        connect_to_service(service);
    }
    check_timer_ = start_recurring_timer(check_interval);
}

void RecorderThread::on_app_ready_event() {
    alarm_.disconnected(Clock::now(), "no connection to the external messaging system has been made yet");
    producer_ = make_producer_(external_messaging::ProducerReportSender(get_reactor(), get_thread_id()));
    producer_number_ = producer_->producer_number();
    find_position();
}

void RecorderThread::on_termination_event([[maybe_unused]] const std::string& reason) {
    producer_.reset();
}

void RecorderThread::on_connection_established(pubsub_itc_fw::ConnectionID id) {
    limit_messages_waiting(id, most_pages_waiting);
    TopicSubscriberThread::on_connection_established(id);
}

// The only other connections this thread makes are to the publishers' technical_events listeners. One that is lost is made again
// by the reactor, and the channel then asks for the events after the last it has.
void RecorderThread::on_other_connection_established(pubsub_itc_fw::ConnectionID id) {
    technical_events_.on_connected(id);
}

void RecorderThread::on_other_framework_pdu_message(const pubsub_itc_fw::EventMessage& message) {
    const size_t size = static_cast<size_t>(message.payload_size());
    std::vector<uint8_t>& arena_buffer = decode_arena_buffer();
    pubsub_itc_fw::BumpAllocator arena(arena_buffer.data(), arena_buffer.capacity());
    if (message.pdu_id() == pubsub_itc_fw::TopicPage::message_pdu_id) {
        technical_events_.on_page_from(message.connection_id(), message.payload(), size, arena);
    }
    release_pdu_payload(message);
}

void RecorderThread::on_technical_event(const pubsub_itc_fw::TopicRecordView& record) {
    if (trading_day_.has_value() || record.pdu_id != pubsub_itc_fw_app::TechnicalEvent::message_pdu_id) {
        return;
    }
    // A technical event holds no list, so decoding it needs no scratch space.
    pubsub_itc_fw::BumpAllocator arena(nullptr, 0);
    size_t consumed = 0;
    size_t arena_needed = 0;
    pubsub_itc_fw_app::TechnicalEventView event{};
    if (!pubsub_itc_fw_app::decode(event, record.payload.data, record.payload.size, consumed, arena, arena_needed)) {
        PUBSUB_LOG(get_logger(), FwLogLevel::Error, "RecorderThread: record {} is not a technical event that decodes", record.seq_no);
        return;
    }
    trading_day_ = event.trading_day;
    PUBSUB_LOG(get_logger(), FwLogLevel::Info, "RecorderThread: the trading day is {}, from record {}", event.trading_day, record.seq_no);
    start_publishing_when_ready();
}

void RecorderThread::find_position() {
    state_ = State::FindingPosition;
    last_stored_.reset();
    alarm_.position_unknown(Clock::now(), "the external messaging system has not said what the last event stored is");
    producer_->request_last_stored_event(order_events_topic());
}

void RecorderThread::on_last_stored_event(const StoredEvent& stored) {
    last_stored_ = stored;
    position_problem_logged_.clear();
    alarm_.position_known();
    if (stored.trading_day == 0) {
        PUBSUB_LOG_STR(get_logger(), FwLogLevel::Info, "RecorderThread: the external messaging system holds no event");
    } else {
        PUBSUB_LOG(get_logger(), FwLogLevel::Info, "RecorderThread: the last event stored is {} of trading day {}", stored.seq_no, stored.trading_day);
    }
    start_publishing_when_ready();
}

void RecorderThread::on_last_stored_event_unknown(const std::string& reason) {
    alarm_.position_unknown(Clock::now(), "the external messaging system cannot say what the last event stored is: " + reason);
    if (position_problem_logged_ != reason) {
        position_problem_logged_ = reason;
        PUBSUB_LOG(get_logger(), FwLogLevel::Error,
                   "RecorderThread: the external messaging system cannot say what the last event stored is: {} -- nothing is published until it can, and it "
                   "is asked again every {} ms",
                   reason, producer_config_.retry_delay.count());
    }
    try_again_later();
}

void RecorderThread::start_publishing_when_ready() {
    if (state_ != State::FindingPosition || !trading_day_.has_value() || !last_stored_.has_value()) {
        return;
    }
    if (last_stored_->trading_day > *trading_day_) {
        state_ = State::WrongTradingDay;
        const std::string problem = fmt::format("the last event stored is of trading day {}, which is later than the venue's trading day, {}",
                                                last_stored_->trading_day, *trading_day_);
        alarm_.position_unknown(Clock::now(), problem);
        PUBSUB_LOG(get_logger(), FwLogLevel::Error,
                   "RecorderThread: {} -- nothing is published, because consumers would discard it. Either the venue was started for the wrong day, or this "
                   "recorder is configured with another venue's topic",
                   problem);
        return;
    }
    // Sequence numbers start again each day, so the number of an earlier day's event says nothing about this one.
    start_publishing_after(last_stored_->trading_day == *trading_day_ ? last_stored_->seq_no : 0);
}

void RecorderThread::start_publishing_after(int64_t seq_no) {
    if (seq_no < known_stored_seq_no_) {
        PUBSUB_LOG(get_logger(), FwLogLevel::Error,
                   "RecorderThread: the external messaging system said that it had stored event {}, and now the last it has is {} -- the events after that "
                   "are published again",
                   known_stored_seq_no_, seq_no);
    }
    if (seq_no > known_stored_seq_no_) {
        alarm_.event_stored(Clock::now());
    }
    if (seq_no >= last_wanted_seq_no_) {
        alarm_.no_event_waiting();
    }
    known_stored_seq_no_ = seq_no;
    state_ = State::Publishing;
    PUBSUB_LOG(get_logger(), FwLogLevel::Info, "RecorderThread: publishing the events of trading day {} after {}", *trading_day_, seq_no);
    ask_again_after(seq_no);
    resume_topic();
    if (!connecting_to_publishers_) {
        connecting_to_publishers_ = true;
        TopicSubscriberThread::on_initial_event();
    }
}

void RecorderThread::on_topic_record(const pubsub_itc_fw::TopicRecordView& record) {
    if (state_ != State::Publishing) {
        // Read before the producer failed. The publisher is asked for it again when publishing starts again.
        return;
    }
    encoder_.encode(record, *trading_day_, encoded_);
    if (!waiting_.empty()) {
        waiting_.push_back(encoded_);
        return;
    }
    if (hand_over(encoded_) == HandOver::KeepIt) {
        waiting_.push_back(encoded_);
    }
    stop_or_resume_reading();
}

RecorderThread::HandOver RecorderThread::hand_over(const EncodedRecord& record) {
    if (record.contents == EncodedRecord::Contents::NothingToSay) {
        if (unconfirmed_.pass_over(record.seq_no)) {
            finish_through(record.seq_no);
        }
        return HandOver::Finished;
    }
    const Clock::time_point now = Clock::now();
    last_wanted_seq_no_ = std::max(last_wanted_seq_no_, record.seq_no);
    alarm_.event_waiting(now);
    if (record.contents == EncodedRecord::Contents::Unreadable) {
        stuck_ = true;
        PUBSUB_LOG(get_logger(), FwLogLevel::Error,
                   "RecorderThread: record {} of the execution_reports topic is not an execution report that decodes -- publishing stops there, because no "
                   "event may be left out",
                   record.seq_no);
        return HandOver::KeepIt;
    }
    const external_messaging::ExternalMessage message{order_events_topic(),
                                                      record.symbol,
                                                      record.payload.data(),
                                                      record.payload.size(),
                                                      order_events::OrderEvent::schema_name,
                                                      order_events::OrderEvent::schema_version,
                                                      *trading_day_,
                                                      record.seq_no};
    const auto [outcome, reason] = producer_->publish(message);
    if (outcome == PublishOutcome::Accepted) {
        unconfirmed_.add(record.seq_no, now);
        if (refusal_logged_.has_value()) {
            refusal_logged_.reset();
            PUBSUB_LOG(get_logger(), FwLogLevel::Info, "RecorderThread: event {} has been accepted, and publishing goes on", record.seq_no);
        }
        return HandOver::Finished;
    }
    return keep_after(outcome, record, reason);
}

RecorderThread::HandOver RecorderThread::keep_after(PublishOutcome outcome, const EncodedRecord& record, const std::string& reason) {
    if (outcome == PublishOutcome::ProducerBroken) {
        start_again(fmt::format("event {} was refused because the producer is broken: {}", record.seq_no, reason));
        return HandOver::StartedAgain;
    }
    const bool already_logged = refusal_logged_ == outcome;
    refusal_logged_ = outcome;
    if (outcome == PublishOutcome::TooLarge) {
        // Trying again cannot help, and no event may be left out, so this stops here until somebody changes the topic's limit and
        // restarts the recorder.
        stuck_ = true;
        PUBSUB_LOG(get_logger(), FwLogLevel::Error,
                   "RecorderThread: event {}, of {} bytes, is larger than the topic {} accepts: {} -- publishing stops there, because no event may be left "
                   "out",
                   record.seq_no, record.payload.size(), order_events_topic().name(), reason);
        return HandOver::KeepIt;
    }
    if (!already_logged) {
        PUBSUB_LOG(get_logger(), FwLogLevel::Error, "RecorderThread: event {} was refused because {}: {} -- it is tried again every {} ms", record.seq_no,
                   outcome == PublishOutcome::UnknownTopic ? "the topic does not exist" : "the producer holds its limit of unconfirmed events", reason,
                   producer_config_.retry_delay.count());
    }
    try_again_later();
    return HandOver::KeepIt;
}

void RecorderThread::hand_over_waiting() {
    while (!waiting_.empty() && !stuck_) {
        const HandOver result = hand_over(waiting_.front());
        if (result != HandOver::Finished) {
            return;
        }
        waiting_.pop_front();
    }
}

void RecorderThread::stop_or_resume_reading() {
    if (state_ != State::Publishing) {
        return;
    }
    if (topic_is_paused()) {
        if (waiting_.empty() && unconfirmed_.count() < producer_config_.unconfirmed_low_watermark) {
            PUBSUB_LOG(get_logger(), FwLogLevel::Info, "RecorderThread: reading again, with {} events unconfirmed", unconfirmed_.count());
            resume_topic();
        }
    } else if (!waiting_.empty() || unconfirmed_.count() > producer_config_.unconfirmed_high_watermark) {
        PUBSUB_LOG(get_logger(), FwLogLevel::Info, "RecorderThread: reading stops after record {}, with {} events unconfirmed", last_applied_seq_no(),
                   unconfirmed_.count());
        pause_topic();
    }
}

void RecorderThread::on_itc_message(const pubsub_itc_fw::EventMessage& message) {
    const std::unique_ptr<ProducerReport> report = pubsub_itc_fw::take_carried<ProducerReport>(message);
    if (report == nullptr || report->producer_number != producer_number_) {
        // A report from a producer that has been replaced says nothing about the events handed to this one.
        return;
    }
    switch (report->kind) {
        case ProducerReport::Kind::ConfirmedThrough:
            on_confirmed(*report);
            break;
        case ProducerReport::Kind::Failed:
            start_again(fmt::format("event {} was not stored: {}", report->seq_no, report->reason));
            break;
        case ProducerReport::Kind::LastStoredEvent:
            on_last_stored_event({report->trading_day, report->seq_no});
            break;
        case ProducerReport::Kind::NoEventStored:
            on_last_stored_event({});
            break;
        case ProducerReport::Kind::LastStoredEventUnknown:
            on_last_stored_event_unknown(report->reason);
            break;
        case ProducerReport::Kind::Connected:
            alarm_.connected();
            PUBSUB_LOG_STR(get_logger(), FwLogLevel::Info, "RecorderThread: connected to the external messaging system");
            break;
        case ProducerReport::Kind::Disconnected:
            alarm_.disconnected(Clock::now(), report->reason);
            PUBSUB_LOG(get_logger(), FwLogLevel::Warning, "RecorderThread: lost the connection to the external messaging system: {}", report->reason);
            break;
    }
}

void RecorderThread::on_confirmed(const ProducerReport& report) {
    const std::optional<int64_t> finished = unconfirmed_.confirm_through(report.seq_no);
    if (!finished.has_value()) {
        return;
    }
    known_stored_seq_no_ = report.seq_no;
    finish_through(*finished);
    if (unconfirmed_.count() == 0 && waiting_.empty()) {
        alarm_.no_event_waiting();
    } else {
        alarm_.event_stored(Clock::now());
    }
    hand_over_waiting();
    stop_or_resume_reading();
}

void RecorderThread::start_again(const std::string& reason) {
    PUBSUB_LOG(get_logger(), FwLogLevel::Warning,
               "RecorderThread: {} -- {} events had not been confirmed. The producer is replaced, and publishing starts again after the last event stored",
               reason, unconfirmed_.count());
    producer_number_ = producer_->start_again();
    // The new producer makes a connection of its own, and says so.
    alarm_.disconnected(Clock::now(), "the new producer has not connected: the last one was replaced because " + reason);
    unconfirmed_.clear();
    waiting_.clear();
    stuck_ = false;
    refusal_logged_.reset();
    state_ = State::WaitingToStartAgain;
    pause_topic();
    if (retry_timer_.has_value()) {
        cancel_timer(*retry_timer_);
        retry_timer_.reset();
    }
    try_again_later();
}

void RecorderThread::try_again_later() {
    if (!retry_timer_.has_value()) {
        retry_timer_ = start_one_off_timer(producer_config_.retry_delay);
    }
}

void RecorderThread::on_retry_timer() {
    switch (state_) {
        case State::FindingPosition:
        case State::WaitingToStartAgain:
            find_position();
            break;
        case State::Publishing:
            hand_over_waiting();
            stop_or_resume_reading();
            break;
        case State::WrongTradingDay:
            break;
    }
}

void RecorderThread::on_check_timer() {
    const Clock::time_point now = Clock::now();
    const std::optional<Clock::time_point> oldest = unconfirmed_.oldest_handed_over();
    if (oldest.has_value() && now - *oldest > producer_config_.confirmation_timeout) {
        start_again(fmt::format("the oldest unconfirmed event has waited longer than {} ms", producer_config_.confirmation_timeout.count()));
    }
    switch (alarm_.check(now)) {
        case CannotStoreAlarm::Change::None:
            break;
        case CannotStoreAlarm::Change::Raised:
            PUBSUB_LOG(
                get_logger(), FwLogLevel::Critical,
                "RecorderThread: events have not been stored in the external messaging system for {} ms or longer: {}. Systems outside the venue are not "
                "receiving them. The recorder goes on trying",
                producer_config_.cannot_store_alarm_after.count(), alarm_.why());
            break;
        case CannotStoreAlarm::Change::Cleared:
            PUBSUB_LOG_STR(get_logger(), FwLogLevel::Info, "RecorderThread: events can be stored in the external messaging system again");
            break;
    }
}

void RecorderThread::on_timer_event(pubsub_itc_fw::TimerID id) {
    if (id == check_timer_) {
        on_check_timer();
    } else if (retry_timer_.has_value() && id == *retry_timer_) {
        retry_timer_.reset();
        on_retry_timer();
    }
}

} // namespaces

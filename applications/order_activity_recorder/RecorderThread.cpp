// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include "RecorderThread.hpp"
#include "EncodedRecord.hpp"
#include "OrderActivityRecorderConfiguration.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <fmt/format.h>

#include <external_messaging/DeclaredTopic.hpp>
#include <external_messaging/ExternalMessage.hpp>
#include <external_messaging/ProducerReport.hpp>
#include <external_messaging/PublishOutcome.hpp>
#include <pubsub_itc_fw/AllocatorConfiguration.hpp>
#include <pubsub_itc_fw/ApplicationThreadConfiguration.hpp>
#include <pubsub_itc_fw/BumpAllocator.hpp>
#include <pubsub_itc_fw/ConnectionID.hpp>
#include <pubsub_itc_fw/EventMessage.hpp>
#include <pubsub_itc_fw/FwLogLevel.hpp>
#include <pubsub_itc_fw/LeaderStatement.hpp>
#include <pubsub_itc_fw/LoggingMacros.hpp>
#include <pubsub_itc_fw/PeerStatementsFlag.hpp>
#include <pubsub_itc_fw/PrometheusEndpoint.hpp>
#include <pubsub_itc_fw/QueueConfiguration.hpp>
#include <pubsub_itc_fw/QuillLogger.hpp>
#include <pubsub_itc_fw/Reactor.hpp>
#include <pubsub_itc_fw/RequiredValue.hpp>
#include <pubsub_itc_fw/TechnicalEventsSubscription.hpp>
#include <pubsub_itc_fw/TestEventChannel.hpp>
#include <pubsub_itc_fw/ThreadID.hpp>
#include <pubsub_itc_fw/TimerType.hpp>
#include <pubsub_itc_fw/TopicAcknowledgeWhen.hpp>
#include <pubsub_itc_fw/TopicSubscriberThread.hpp>
#include <pubsub_itc_fw/WalFollowing.hpp>
#include <test_events.hpp>
#include <topics.hpp>

#include <LeasePairNumbers.hpp>
#include <RecorderSubscriberId.hpp>
#include <leader_follower.hpp>
#include <lease_messages.hpp>
#include <order_activity_recorder_peer.hpp>
#include <order_activity_recorder_test_events.hpp>
#include <order_events.hpp>

namespace order_activity_recorder {

namespace {

using external_messaging::ProducerReport;
using external_messaging::PublishOutcome;
using pubsub_itc_fw::FwLogLevel;

// What this instance's publishers know it by.
std::string subscriber_id(const OrderActivityRecorderConfiguration& config) {
    return fix_common::recorder_subscriber_id(config.instance_id);
}

// The number by which the arbiters, which have one vote between them, name themselves in lease messages.
constexpr int64_t arbiter_pool_voter_id = 3;

constexpr const char* thread_name = "RecorderThread";

// What a decoding of a lease message needs beside the message itself: none of them holds a list.
template <typename View> bool decode_lease_message(View& view, const pubsub_itc_fw::EventMessage& message) {
    pubsub_itc_fw::BumpAllocator arena(nullptr, 0);
    size_t consumed = 0;
    size_t arena_needed = 0;
    return pubsub_itc_fw::decode(view, message.payload(), static_cast<size_t>(message.payload_size()), consumed, arena, arena_needed) &&
           view.pair_id == fix_common::pair_id_of(pubsub_itc_fw_app::ComponentGroup::order_activity_recorder);
}

// How often the time limits are looked at. Being a little late with them does no harm.
constexpr auto check_interval = std::chrono::milliseconds{100};

// How often each instance tells the other whether it has a connection to the external messaging system, and for how long the
// leader believes a report that the other has one. A report is believed for three times the interval at which they are sent, so
// that one or two reports delayed or lost do not matter, while one from an instance that has since died soon stops counting.
constexpr auto connection_report_interval = std::chrono::milliseconds{1000};
constexpr auto connection_report_believed_for = std::chrono::milliseconds{3000};

// How many lease periods an instance that gave up the lead stays out of the vote, unless the other instance takes the lead first.
// It keeps the pair from being left without a leader for long if the other instance cannot take over after all.
constexpr int lease_periods_staying_out = 3;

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

// The scope of the recording thread's metrics: those of its queue, which the framework registers, and its own.
constexpr const char* metrics_scope = "recorder_thread";

pubsub_itc_fw::ApplicationThreadConfiguration make_thread_config() {
    pubsub_itc_fw::ApplicationThreadConfiguration configuration;
    configuration.metrics_scope = metrics_scope;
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
    : TopicSubscriberThread(token, logger, reactor, thread_name, pubsub_itc_fw::ThreadID{1}, make_queue_config(), make_allocator_config(config, logger),
                            make_thread_config(), publisher_services(config), subscriber_id(config), "execution_reports", 0, acknowledge_interval,
                            pubsub_itc_fw::TopicAcknowledgeWhen::Finished)
    , producer_config_(pubsub_itc_fw::required_value(config.external_messaging.producer, "RecorderThread: the producer settings"))
    , end_of_day_wait_(config.end_of_day_wait)
    , ha_enabled_(config.ha_enabled)
    , replay_(config.replay)
    , instance_id_(config.instance_id)
    , lease_timing_(config.lease)
    , peer_inbound_service_(fmt::format("inbound:{}", config.peer_listen_port))
    , test_events_config_(config.test_events)
    , technical_event_services_(config.technical_events.publisher_services())
    , make_producer_(std::move(make_producer))
    , encoder_(logger, producer_config_.producer_identity)
    , alarm_(producer_config_.cannot_store_alarm_after)
    , technical_events_(*this, subscriber_id(config), std::string(pubsub_itc_fw::TechnicalEventsSubscription::topic_name), 0,
                        [this](const pubsub_itc_fw::TopicRecordView& record) { on_technical_event(record); }) {
    pubsub_itc_fw::PrometheusEndpoint& metrics = get_reactor().metrics();
    events_unconfirmed_gauge_ =
        metrics.register_gauge(metrics_scope, "recorder_events_unconfirmed", "Events handed to the external messaging system and not yet confirmed as stored");
    oldest_unconfirmed_age_gauge_ = metrics.register_gauge(metrics_scope, "recorder_oldest_unconfirmed_event_age_seconds",
                                                           "Seconds the oldest unconfirmed event has waited since it was handed over, 0 when none is waiting");
    if (!config.event_confirmation_buckets.empty()) {
        event_confirmation_histogram_ = metrics.register_histogram(
            metrics_scope, "recorder_event_confirmation_nanoseconds",
            "Nanoseconds from an event being handed to the external messaging system to its being confirmed as stored", config.event_confirmation_buckets);
    }
    publishes_failed_counter_ = metrics.register_counter(
        metrics_scope, "recorder_publishes_failed_total",
        "Times the producer refused an event because it was broken, or said an event it had accepted was not stored; each time it is replaced");
    publishes_timed_out_counter_ =
        metrics.register_counter(metrics_scope, "recorder_publishes_timed_out_total",
                                 "Times the oldest unconfirmed event waited longer than confirmation_timeout, and the producer was replaced");
}

void RecorderThread::LeaseLinks::send_request_to_peer(const pubsub_itc_fw::LeaseRequest& request) {
    const pubsub_itc_fw::ConnectionID& peer = owner_.peer_connection_.is_valid() ? owner_.peer_connection_ : owner_.peer_inbound_connection_;
    if (peer.is_valid()) {
        owner_.send_pdu(peer, pubsub_itc_fw::LeaseRequest::message_pdu_id, 0, request);
    }
}

// Only the active arbiter answers, and which of the two that is may have changed, so both are asked.
void RecorderThread::LeaseLinks::send_request_to_third_voter(const pubsub_itc_fw::LeaseRequest& request) {
    for (const pubsub_itc_fw::ConnectionID& arbiter : {owner_.arbiter_primary_connection_, owner_.arbiter_secondary_connection_}) {
        if (arbiter.is_valid()) {
            owner_.send_pdu(arbiter, pubsub_itc_fw::LeaseRequest::message_pdu_id, 0, request);
        }
    }
}

void RecorderThread::LeaseLinks::send_grant(const pubsub_itc_fw::ConnectionID& connection_id, const pubsub_itc_fw::LeaseGrant& grant) {
    owner_.send_pdu(connection_id, pubsub_itc_fw::LeaseGrant::message_pdu_id, 0, grant);
}

void RecorderThread::LeaseLinks::send_refusal(const pubsub_itc_fw::ConnectionID& connection_id, const pubsub_itc_fw::LeaseRefusal& refusal) {
    owner_.send_pdu(connection_id, pubsub_itc_fw::LeaseRefusal::message_pdu_id, 0, refusal);
}

void RecorderThread::TestEventLinks::send_test_event(const pubsub_itc_fw::ConnectionID& connection, int16_t pdu_id, const uint8_t* bytes, size_t size) {
    owner_.send_pdu_payload(connection, pdu_id, 0, bytes, size);
}

// The base class's version connects to the publishers of the execution reports. start_publishing_after() calls it, when it is
// known which record to start after.
void RecorderThread::on_initial_event() {
    for (const std::string& service : technical_event_services_) {
        connect_to_service(service);
    }
    check_timer_ = create_timer(pubsub_itc_fw::TimerType(pubsub_itc_fw::TimerType::Recurring));
    start_timer(check_timer_, check_interval);
    retry_timer_ = create_timer(pubsub_itc_fw::TimerType(pubsub_itc_fw::TimerType::SingleShot));
    if (test_events_config_.enabled) {
        test_events_.emplace(test_event_links_, test_events_config_.component, instance_id_, thread_name);
    }
    if (ha_enabled_) {
        // Created now, while the thread initialises, and started when the work starts, which may be once the thread is
        // operational: a test's connection is made first.
        lease_tick_timer_ = create_recurring_timer_checked_between_messages();
        connection_report_timer_ = create_timer(pubsub_itc_fw::TimerType(pubsub_itc_fw::TimerType::Recurring));
        // Nothing about leading is kept on disk, so it starts knowing no epoch.
        lease_agent_.emplace(thread_name, get_logger(), lease_links_, fix_common::pair_id_of(pubsub_itc_fw_app::ComponentGroup::order_activity_recorder),
                             instance_id_, instance_id_ == 1 ? 2 : 1, arbiter_pool_voter_id, "the arbiter", lease_timing_, Clock::now(), 0,
                             pubsub_itc_fw::PeerStatementsFlag{pubsub_itc_fw::PeerStatementsFlag::PeerAlwaysMayLead});
        if (test_events_.has_value()) {
            pubsub_itc_fw::required_value(lease_agent_, "RecorderThread: the lease agent").report_test_events_to(*test_events_);
        }
    }
}

void RecorderThread::on_app_ready_event() {
    if (test_events_.has_value()) {
        // A test that asked for test events decides from them, and an event sent before the connection to it is made is lost; so the
        // recorder starts its work once the connection is made.
        connect_to_service(std::string(pubsub_itc_fw::TestEventChannel::service_name));
        return;
    }
    start_work();
}

void RecorderThread::start_work() {
    alarm_.disconnected(Clock::now(), "no connection to the external messaging system has been made yet");
    producer_ = make_producer_(external_messaging::ProducerReportSender(get_reactor(), get_thread_id()));
    if (!ha_enabled_) {
        start_leading();
        return;
    }
    producer_number_ = producer_->only_read(order_events_topic());
    for (const char* service : {peer_service, arbiter_primary_service, arbiter_secondary_service}) {
        connect_to_service(service);
    }
    start_timer(pubsub_itc_fw::required_value(lease_tick_timer_, "RecorderThread: the lease timer"), pubsub_itc_fw::LeaseTiming::tick_interval);
    start_timer(pubsub_itc_fw::required_value(connection_report_timer_, "RecorderThread: the timer for connection reports"), connection_report_interval);
}

void RecorderThread::on_termination_event([[maybe_unused]] const std::string& reason) {
    producer_.reset();
}

void RecorderThread::on_connection_established(pubsub_itc_fw::ConnectionID id) {
    if (test_events_.has_value() && test_events_->on_connection_established(id)) {
        if (producer_ == nullptr) {
            start_work();
        } else if (role_ != pubsub_itc_fw::LeadershipRole::Unknown) {
            // A role taken before the connection was made again, after the test's listener went and came back.
            report_role_to_test(pubsub_itc_fw::LeadershipRole::Unknown);
        }
        return;
    }
    if (pubsub_itc_fw::ConnectionID* voter = voter_connection(id.service_name()); voter != nullptr) {
        *voter = id;
        PUBSUB_LOG(get_logger(), FwLogLevel::Info, "RecorderThread: connection {} established ({})", id.get_value(), id.service_name());
        return;
    }
    limit_messages_waiting(id, most_pages_waiting);
    TopicSubscriberThread::on_connection_established(id);
}

// The reactor makes again every connection this thread made.
void RecorderThread::on_connection_lost(const pubsub_itc_fw::ConnectionID& id, const std::string& reason) {
    if (test_events_.has_value() && test_events_->on_connection_lost(id, reason)) {
        PUBSUB_LOG(get_logger(), departure_level(), "RecorderThread: the connection to the test's event listener is lost ({}) -- no more test events are sent",
                   reason);
        return;
    }
    for (pubsub_itc_fw::ConnectionID* voter : voter_connections()) {
        if (id == *voter) {
            *voter = pubsub_itc_fw::ConnectionID{};
            PUBSUB_LOG(get_logger(), departure_level(), "RecorderThread: connection {} to the other recorder or an arbiter lost: {}", id.get_value(), reason);
            return;
        }
    }
    TopicSubscriberThread::on_connection_lost(id, reason);
}

// The connections this is called for are to the publishers' technical_events listeners. When one is made again, the channel asks for
// the events after the last it has.
void RecorderThread::on_other_connection_established(pubsub_itc_fw::ConnectionID id) {
    technical_events_.on_connected(id);
}

void RecorderThread::on_other_framework_pdu_message(const pubsub_itc_fw::EventMessage& message) {
    if (test_events_.has_value() && test_events_->on_framework_pdu_message(message)) {
        release_pdu_payload(message);
        return;
    }
    if (is_from_voter(message.connection_id())) {
        on_message_from_voter(message);
        release_pdu_payload(message);
        return;
    }
    const auto size = static_cast<size_t>(message.payload_size());
    std::vector<uint8_t>& arena_buffer = decode_arena_buffer();
    pubsub_itc_fw::BumpAllocator arena(arena_buffer.data(), arena_buffer.capacity());
    if (message.pdu_id() == pubsub_itc_fw::TopicPage::message_pdu_id) {
        technical_events_.on_page_from(message.connection_id(), message.payload(), size, arena);
    }
    release_pdu_payload(message);
}

std::array<pubsub_itc_fw::ConnectionID*, 4> RecorderThread::voter_connections() {
    return {&peer_connection_, &peer_inbound_connection_, &arbiter_primary_connection_, &arbiter_secondary_connection_};
}

pubsub_itc_fw::ConnectionID* RecorderThread::voter_connection(std::string_view service) {
    if (service == peer_service) {
        return &peer_connection_;
    }
    if (service == peer_inbound_service_) {
        return &peer_inbound_connection_;
    }
    if (service == arbiter_primary_service) {
        return &arbiter_primary_connection_;
    }
    return service == arbiter_secondary_service ? &arbiter_secondary_connection_ : nullptr;
}

bool RecorderThread::is_from_voter(const pubsub_itc_fw::ConnectionID& id) {
    const std::array<pubsub_itc_fw::ConnectionID*, 4> voters = voter_connections();
    return std::any_of(voters.begin(), voters.end(), [&id](const pubsub_itc_fw::ConnectionID* voter) { return *voter == id; });
}

void RecorderThread::on_message_from_voter(const pubsub_itc_fw::EventMessage& message) {
    const Clock::time_point now = Clock::now();
    if (message.pdu_id() == pubsub_itc_fw_app::RecorderConnectionReport::message_pdu_id) {
        on_connection_report_from_peer(message);
        return;
    }
    if (message.pdu_id() == pubsub_itc_fw::LeaseRequest::message_pdu_id) {
        pubsub_itc_fw::LeaseRequestView request{};
        if (decode_lease_message(request, message)) {
            act_on(pubsub_itc_fw::required_value(lease_agent_, "RecorderThread: the lease agent")
                       .on_request(message.connection_id(), request.candidate_instance_id, request.epoch, request.request_id,
                                   pubsub_itc_fw::LeaderStatement{request.statement_leader_id, request.statement_epoch, request.statement_number,
                                                                  request.peer_may_lead},
                                   now));
            return;
        }
    } else if (message.pdu_id() == pubsub_itc_fw::LeaseGrant::message_pdu_id) {
        pubsub_itc_fw::LeaseGrantView grant{};
        if (decode_lease_message(grant, message)) {
            act_on(pubsub_itc_fw::required_value(lease_agent_, "RecorderThread: the lease agent")
                       .on_grant(grant.voter_instance_id, grant.epoch, grant.request_id, grant.echoed_statement_number, now));
            return;
        }
    } else if (message.pdu_id() == pubsub_itc_fw::LeaseRefusal::message_pdu_id) {
        pubsub_itc_fw::LeaseRefusalView refusal{};
        if (decode_lease_message(refusal, message)) {
            act_on(pubsub_itc_fw::required_value(lease_agent_, "RecorderThread: the lease agent")
                       .on_refusal(refusal.voter_instance_id, refusal.highest_epoch, refusal.request_id, refusal.reason, now));
            return;
        }
    }
    PUBSUB_LOG(get_logger(), FwLogLevel::Warning,
               "RecorderThread: message {} on connection {}, from the other recorder or an arbiter, is not a lease message for the recorders -- dropped",
               message.pdu_id(), message.connection_id().get_value());
}

void RecorderThread::act_on(pubsub_itc_fw::PairLeaseAgent::Change change) {
    if (keeps_the_lead_until_it_stops_ &&
        (change == pubsub_itc_fw::PairLeaseAgent::Change::StoppedLeading || change == pubsub_itc_fw::PairLeaseAgent::Change::AgreedPeerLeads)) {
        if (!said_the_lease_ran_out_after_the_end_) {
            said_the_lease_ran_out_after_the_end_ = true;
            PUBSUB_LOG_STR(get_logger(), FwLogLevel::Info,
                           "RecorderThread: this instance's lease has run out, as it must once the day has ended and the arbiters have stopped. It goes "
                           "on leading until it has finished the day");
        }
        return;
    }
    switch (change) {
        case pubsub_itc_fw::PairLeaseAgent::Change::BecameLeader:
            start_leading();
            break;
        case pubsub_itc_fw::PairLeaseAgent::Change::StoppedLeading:
            // An instance that gave up the lead stopped leading at once, and its lease runs out later.
            if (leading()) {
                stop_leading();
            }
            break;
        case pubsub_itc_fw::PairLeaseAgent::Change::AgreedPeerLeads:
            if (leading()) {
                stop_leading();
            } else if (role_ != pubsub_itc_fw::LeadershipRole::Follower) {
                PUBSUB_LOG_STR(get_logger(), FwLogLevel::Info, "RecorderThread: the other recorder leads, so this instance publishes nothing");
                change_role(pubsub_itc_fw::LeadershipRole::Follower);
            }
            break;
        case pubsub_itc_fw::PairLeaseAgent::Change::Nothing:
            break;
    }
}

void RecorderThread::start_leading() {
    PUBSUB_LOG(get_logger(), FwLogLevel::Info, "RecorderThread: this instance leads{}, and publishes",
               lease_agent_.has_value() ? fmt::format(", at epoch {}", lease_agent_->highest_epoch()) : "");
    producer_number_ = producer_->start_producer();
    alarm_.role_changed();
    alarm_.disconnected(Clock::now(), "the producer has not connected since this instance began to lead");
    find_position();
    change_role(pubsub_itc_fw::LeadershipRole::Leader);
}

void RecorderThread::stop_leading() {
    PUBSUB_LOG(get_logger(), FwLogLevel::Warning,
               "RecorderThread: this instance no longer leads, and publishes nothing more. {} events had not been confirmed, and whichever instance leads "
               "next publishes any of them that were not stored",
               unconfirmed_.count());
    producer_number_ = producer_->only_read(order_events_topic());
    forget_what_is_not_confirmed();
    state_ = State::NotLeading;
    alarm_.role_changed();
    alarm_.disconnected(Clock::now(), "there has been no connection since this instance stopped leading");
    change_role(pubsub_itc_fw::LeadershipRole::Follower);
}

void RecorderThread::change_role(pubsub_itc_fw::LeadershipRole role) {
    if (role == role_) {
        return;
    }
    const pubsub_itc_fw::LeadershipRole from = role_;
    role_ = role;
    report_role_to_test(from);
}

bool RecorderThread::leading() const {
    return role_ == pubsub_itc_fw::LeadershipRole::Leader;
}

// A lease can run out up to one tick before the lease rules are next applied, and until then a grant that arrives late can extend it.
bool RecorderThread::may_publish(Clock::time_point now) const {
    return !lease_agent_.has_value() || keeps_the_lead_until_it_stops_ || lease_agent_->acting(now);
}

void RecorderThread::report_role_to_test(pubsub_itc_fw::LeadershipRole from) {
    if (test_events_.has_value()) {
        test_events_->role_changed(thread_name, instance_id_, from, role_, lease_agent_.has_value() ? lease_agent_->highest_epoch() : 0);
    }
}

void RecorderThread::report_storing_to_test() {
    if (test_events_.has_value()) {
        test_events_->send_event(pubsub_itc_fw_app::StoringChanged::message_pdu_id,
                                 pubsub_itc_fw_app::StoringChanged{!cannot_store_, leading(), cannot_store_ ? alarm_.why() : std::string()});
    }
}

void RecorderThread::on_technical_event(const pubsub_itc_fw::TopicRecordView& record) {
    if (record.pdu_id != pubsub_itc_fw_app::TechnicalEvent::message_pdu_id) {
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
    if (event.phase == pubsub_itc_fw_app::TradingPhase::EndOfDayBegin) {
        last_report_of_the_day_ = event.last_execution_report_seq_no;
        PUBSUB_LOG(get_logger(), FwLogLevel::Info, "RecorderThread: the end-of-day begin, at record {}, says that the day's last execution report is record {}",
                   record.seq_no, event.last_execution_report_seq_no);
    } else if (event.phase == pubsub_itc_fw_app::TradingPhase::EndOfDayEnd) {
        on_end_of_day_end(record.seq_no);
    }
    if (trading_day_.has_value()) {
        return;
    }
    trading_day_ = event.trading_day;
    PUBSUB_LOG(get_logger(), FwLogLevel::Info, "RecorderThread: the trading day is {}, from record {}", event.trading_day, record.seq_no);
    start_publishing_when_ready();
}

void RecorderThread::on_end_of_day_end(int64_t seq_no) {
    if (stopping_for_the_end_of_day_ || day_ended_at_.has_value()) {
        return;
    }
    if (!leading()) {
        // The arbiters stop on the end-of-day end too, so an instance whose role is not yet decided could never have it decided.
        stopping_for_the_end_of_day_ = true;
        report_stopping_for_the_end_of_day_to_test(IncompleteDay::NotReported);
        stop_for_end_of_day(fmt::format("the end-of-day end, at record {}; this instance does not lead, so it has nothing to publish", seq_no));
        return;
    }
    // The arbiters stop on the end-of-day end, so this instance's lease cannot be renewed, and will run out while it finishes the day.
    // It goes on leading regardless (docs/pubsub/oar_external_stream.md, section 13.6): with no arbiter running no other instance can
    // be given the lead, and the other instance stops as soon as the end arrives.
    keeps_the_lead_until_it_stops_ = true;
    day_ended_at_ = Clock::now();
    PUBSUB_LOG(get_logger(), FwLogLevel::Info,
               "RecorderThread: the end-of-day end, at record {}: this instance leads, and goes on leading, although its lease can no longer be "
               "renewed, until every execution report of the day, up to record {}, is finished with, for no longer than {} ms",
               seq_no, last_report_of_the_day_.has_value() ? fmt::format("{}", *last_report_of_the_day_) : std::string("an unknown one"),
               end_of_day_wait_.count());
    finish_the_day_if_done(*day_ended_at_);
}

void RecorderThread::record_finished_through(int64_t seq_no) {
    finish_through(seq_no);
    finished_through_ = std::max(finished_through_, seq_no);
    if (day_ended_at_.has_value()) {
        finish_the_day_if_done(Clock::now());
    }
}

void RecorderThread::report_stopping_for_the_end_of_day_to_test(IncompleteDay incomplete_day) {
    if (!test_events_.has_value()) {
        return;
    }
    pubsub_itc_fw_app::RecorderStoppedForTheEndOfDay event{};
    event.leading = leading();
    event.reported_incomplete = incomplete_day == IncompleteDay::Reported;
    event.confirmed_through = known_stored_seq_no_;
    event.last_execution_report = last_report_of_the_day_.value_or(-1);
    event.lease_ran_out = said_the_lease_ran_out_after_the_end_;
    test_events_->send_event(pubsub_itc_fw_app::RecorderStoppedForTheEndOfDay::message_pdu_id, event);
}

void RecorderThread::finish_the_day_if_done(Clock::time_point now) {
    if (!day_ended_at_.has_value()) {
        return;
    }
    const int32_t day = trading_day_.value_or(0);
    if (last_report_of_the_day_.has_value() && finished_through_ >= *last_report_of_the_day_) {
        day_ended_at_.reset();
        report_stopping_for_the_end_of_day_to_test(IncompleteDay::NotReported);
        stop_for_end_of_day(
            fmt::format("every event of trading day {} is stored, up to the day's last execution report, record {}", day, *last_report_of_the_day_));
        return;
    }
    if (now - *day_ended_at_ < end_of_day_wait_) {
        return;
    }
    day_ended_at_.reset();
    PUBSUB_LOG(get_logger(), FwLogLevel::Critical,
               "RecorderThread: the external record of trading day {} is incomplete: the day ended, and {} ms later the external messaging system had "
               "confirmed its events only up to record {}, while the day's last execution report is record {}. The day's archived WALs must be kept "
               "until the record has been completed from them",
               day, end_of_day_wait_.count(), known_stored_seq_no_,
               last_report_of_the_day_.has_value() ? fmt::format("{}", *last_report_of_the_day_) : std::string("not known"));
    report_stopping_for_the_end_of_day_to_test(IncompleteDay::Reported);
    stop_for_end_of_day(fmt::format("the end-of-day end of trading day {}, with the day's external record incomplete", day));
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
        report_to_test(pubsub_itc_fw_app::LastStoredEventFound{pubsub_itc_fw_app::LastStoredEvent::NoEventStored, 0, 0});
    } else {
        PUBSUB_LOG(get_logger(), FwLogLevel::Info, "RecorderThread: the last event stored is {} of trading day {}", stored.seq_no, stored.trading_day);
        report_to_test(pubsub_itc_fw_app::LastStoredEventFound{pubsub_itc_fw_app::LastStoredEvent::EventStored, stored.trading_day, stored.seq_no});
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
        report_to_test(pubsub_itc_fw_app::LastStoredEventFound{pubsub_itc_fw_app::LastStoredEvent::CannotSay, 0, 0});
    }
    try_again_later();
}

void RecorderThread::start_publishing_when_ready() {
    if (state_ != State::FindingPosition || !trading_day_.has_value() || !last_stored_.has_value()) {
        return;
    }
    // On a replay topic a later trading day is no mistake: Kafka keeps its events for some days, and days are found incomplete
    // in no particular order. The day is published from its first record, as after an earlier day.
    if (last_stored_->trading_day > *trading_day_ && !replay_) {
        state_ = State::WrongTradingDay;
        const std::string problem = fmt::format("the last event stored is of trading day {}, which is later than the venue's trading day, {}",
                                                last_stored_->trading_day, *trading_day_);
        alarm_.position_unknown(Clock::now(), problem);
        PUBSUB_LOG(get_logger(), FwLogLevel::Error,
                   "RecorderThread: {} -- nothing is published, because consumers would discard it. Either the venue was started for the wrong day, or this "
                   "recorder is configured with another venue's topic",
                   problem);
        report_to_test(pubsub_itc_fw_app::PublishingStopped{pubsub_itc_fw_app::PublishingStoppedBecause::LaterTradingDay, last_stored_->seq_no,
                                                            last_stored_->trading_day});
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
    // Everything up to the last event stored is in the external messaging system already.
    finished_through_ = std::max(finished_through_, seq_no);
    state_ = State::Publishing;
    PUBSUB_LOG(get_logger(), FwLogLevel::Info, "RecorderThread: publishing the events of trading day {} after {}",
               pubsub_itc_fw::required_value(trading_day_, "RecorderThread: the trading day"), seq_no);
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
    encoder_.encode(record, pubsub_itc_fw::required_value(trading_day_, "RecorderThread: the trading day"), encoded_);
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
            record_finished_through(record.seq_no);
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
        report_to_test(pubsub_itc_fw_app::PublishingStopped{pubsub_itc_fw_app::PublishingStoppedBecause::NotAnExecutionReport, record.seq_no, *trading_day_});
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
    if (!may_publish(now)) {
        try_again_later();
        return HandOver::KeepIt;
    }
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
        start_again(pubsub_itc_fw_app::ProducerReplacedBecause::ProducerBroken, record.seq_no,
                    fmt::format("event {} was refused because the producer is broken: {}", record.seq_no, reason));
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
        report_to_test(pubsub_itc_fw_app::PublishingStopped{pubsub_itc_fw_app::PublishingStoppedBecause::TooLarge, record.seq_no, *trading_day_});
        return HandOver::KeepIt;
    }
    if (!already_logged) {
        PUBSUB_LOG(get_logger(), FwLogLevel::Error, "RecorderThread: event {} was refused because {}: {} -- it is tried again every {} ms", record.seq_no,
                   outcome == PublishOutcome::UnknownTopic ? "the topic does not exist" : "the producer holds its limit of unconfirmed events", reason,
                   producer_config_.retry_delay.count());
        report_to_test(pubsub_itc_fw_app::EventRefused{outcome == PublishOutcome::UnknownTopic ? pubsub_itc_fw_app::EventRefusedBecause::UnknownTopic
                                                                                               : pubsub_itc_fw_app::EventRefusedBecause::ProducerFull,
                                                       record.seq_no});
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
            report_to_test(pubsub_itc_fw_app::ReadingChanged{true, last_applied_seq_no(), unconfirmed_.count()});
            resume_topic();
        }
    } else if (!waiting_.empty() || unconfirmed_.count() > producer_config_.unconfirmed_high_watermark) {
        PUBSUB_LOG(get_logger(), FwLogLevel::Info, "RecorderThread: reading stops after record {}, with {} events unconfirmed", last_applied_seq_no(),
                   unconfirmed_.count());
        report_to_test(pubsub_itc_fw_app::ReadingChanged{false, last_applied_seq_no(), unconfirmed_.count()});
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
            start_again(pubsub_itc_fw_app::ProducerReplacedBecause::EventNotStored, report->seq_no,
                        fmt::format("event {} was not stored: {}", report->seq_no, report->reason));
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
            report_to_test(pubsub_itc_fw_app::ExternalConnectionChanged{true});
            break;
        case ProducerReport::Kind::Disconnected:
            alarm_.disconnected(Clock::now(), report->reason);
            PUBSUB_LOG(get_logger(), FwLogLevel::Warning, "RecorderThread: lost the connection to the external messaging system: {}", report->reason);
            report_to_test(pubsub_itc_fw_app::ExternalConnectionChanged{false});
            break;
    }
}

void RecorderThread::on_confirmed(const ProducerReport& report) {
    const Clock::time_point now = Clock::now();
    const std::optional<int64_t> finished = unconfirmed_.confirm_through(report.seq_no, [this, now](Clock::time_point handed_over) {
        event_confirmation_histogram_.observe(static_cast<double>(std::chrono::duration_cast<std::chrono::nanoseconds>(now - handed_over).count()));
    });
    if (!finished.has_value()) {
        return;
    }
    known_stored_seq_no_ = report.seq_no;
    record_finished_through(*finished);
    if (unconfirmed_.count() == 0 && waiting_.empty()) {
        alarm_.no_event_waiting();
    } else {
        alarm_.event_stored(Clock::now());
    }
    hand_over_waiting();
    stop_or_resume_reading();
}

void RecorderThread::start_again(pubsub_itc_fw_app::ProducerReplacedBecause because, int64_t seq_no, const std::string& reason) {
    PUBSUB_LOG(get_logger(), FwLogLevel::Warning,
               "RecorderThread: {} -- {} events had not been confirmed. The producer is replaced, and publishing starts again after the last event stored",
               reason, unconfirmed_.count());
    report_to_test(pubsub_itc_fw_app::ProducerReplaced{because, seq_no, unconfirmed_.count()});
    if (because == pubsub_itc_fw_app::ProducerReplacedBecause::ConfirmationTooSlow) {
        publishes_timed_out_counter_.increment();
    } else {
        publishes_failed_counter_.increment();
    }
    producer_number_ = producer_->start_producer();
    // The new producer makes a connection of its own, and says so.
    alarm_.disconnected(Clock::now(), "the new producer has not connected: the last one was replaced because " + reason);
    forget_what_is_not_confirmed();
    state_ = State::WaitingToStartAgain;
    try_again_later();
}

void RecorderThread::forget_what_is_not_confirmed() {
    unconfirmed_.clear();
    waiting_.clear();
    stuck_ = false;
    refusal_logged_.reset();
    pause_topic();
    stop_timer(retry_timer_);
}

void RecorderThread::try_again_later() {
    if (!timer_is_running(retry_timer_)) {
        start_timer(retry_timer_, producer_config_.retry_delay);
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
        case State::NotLeading:
            break;
    }
}

void RecorderThread::on_check_timer() {
    const Clock::time_point now = Clock::now();
    const std::optional<Clock::time_point> oldest = unconfirmed_.oldest_handed_over();
    events_unconfirmed_gauge_.set(static_cast<double>(unconfirmed_.count()));
    oldest_unconfirmed_age_gauge_.set(oldest.has_value() ? std::chrono::duration<double>(now - *oldest).count() : 0.0);
    if (oldest.has_value() && now - *oldest > producer_config_.confirmation_timeout) {
        start_again(pubsub_itc_fw_app::ProducerReplacedBecause::ConfirmationTooSlow, -1,
                    fmt::format("the oldest unconfirmed event has waited longer than {} ms", producer_config_.confirmation_timeout.count()));
    }
    switch (alarm_.check(now)) {
        case CannotStoreAlarm::Change::None:
            break;
        case CannotStoreAlarm::Change::Raised:
            cannot_store_ = true;
            if (leading()) {
                PUBSUB_LOG(
                    get_logger(), FwLogLevel::Critical,
                    "RecorderThread: events have not been stored in the external messaging system for {} ms or longer: {}. Systems outside the venue are not "
                    "receiving them. The recorder goes on trying",
                    producer_config_.cannot_store_alarm_after.count(), alarm_.why());
            } else {
                PUBSUB_LOG(get_logger(), FwLogLevel::Critical,
                           "RecorderThread: this recorder has had no connection to the external messaging system for {} ms or longer: {}. It is not the "
                           "leader, so events are still published by the recorder that is, but this one could not take over. It goes on trying to connect",
                           producer_config_.cannot_store_alarm_after.count(), alarm_.why());
            }
            report_storing_to_test();
            break;
        case CannotStoreAlarm::Change::Cleared:
            cannot_store_ = false;
            if (leading()) {
                PUBSUB_LOG_STR(get_logger(), FwLogLevel::Info, "RecorderThread: events can be stored in the external messaging system again");
            } else {
                PUBSUB_LOG_STR(
                    get_logger(), FwLogLevel::Info,
                    "RecorderThread: this recorder, which is not the leader, is connected to the external messaging system again, and could take over");
            }
            report_storing_to_test();
            break;
    }
    // After the alarm, so that a person is told the leader cannot store events before being told that it gives up the lead.
    give_way_if_the_peer_can_store(now);
    finish_the_day_if_done(now);
}

void RecorderThread::send_connection_report_to_peer() {
    const pubsub_itc_fw::ConnectionID& peer = peer_connection_.is_valid() ? peer_connection_ : peer_inbound_connection_;
    if (!peer.is_valid()) {
        return;
    }
    pubsub_itc_fw_app::RecorderConnectionReport report{};
    report.instance_id = instance_id_;
    report.connected = !alarm_.disconnected_since().has_value();
    send_pdu(peer, pubsub_itc_fw_app::RecorderConnectionReport::message_pdu_id, 0, report);
}

void RecorderThread::on_connection_report_from_peer(const pubsub_itc_fw::EventMessage& message) {
    pubsub_itc_fw_app::RecorderConnectionReportView report{};
    pubsub_itc_fw::BumpAllocator arena(nullptr, 0);
    size_t consumed = 0;
    size_t arena_needed = 0;
    const int64_t peer_id = instance_id_ == 1 ? 2 : 1;
    if (!pubsub_itc_fw_app::decode(report, message.payload(), static_cast<size_t>(message.payload_size()), consumed, arena, arena_needed) ||
        report.instance_id != peer_id) {
        PUBSUB_LOG(get_logger(), FwLogLevel::Warning,
                   "RecorderThread: a report of the other recorder's connection to the external messaging system, on connection {}, could not be read or "
                   "came from an instance other than {} -- dropped",
                   message.connection_id().get_value(), peer_id);
        return;
    }
    const bool was_connected = peer_said_connected_at_.has_value();
    if (report.connected) {
        peer_said_connected_at_ = Clock::now();
    } else {
        peer_said_connected_at_.reset();
    }
    if (was_connected != report.connected) {
        PUBSUB_LOG(get_logger(), FwLogLevel::Info,
                   "RecorderThread: the other recorder, instance {}, says that it {} a connection to the external messaging system", peer_id,
                   report.connected ? "has" : "does not have");
    }
}

void RecorderThread::give_way_if_the_peer_can_store(Clock::time_point now) {
    // Once the day has ended the other instance has stopped, so there is nobody to give the lead to.
    if (!lease_agent_.has_value() || !leading() || lease_agent_->giving_up_lead() || keeps_the_lead_until_it_stops_) {
        return;
    }
    const std::optional<Clock::time_point> disconnected_since = alarm_.disconnected_since();
    if (!disconnected_since.has_value() || now - *disconnected_since <= producer_config_.cannot_store_alarm_after) {
        return;
    }
    if (!peer_said_connected_at_.has_value() || now - *peer_said_connected_at_ > connection_report_believed_for) {
        return;
    }
    const auto milliseconds_without = std::chrono::duration_cast<std::chrono::milliseconds>(now - *disconnected_since).count();
    if (!lease_agent_->give_up_leading(now, lease_periods_staying_out * lease_timing_.period)) {
        return;
    }
    PUBSUB_LOG(get_logger(), FwLogLevel::Warning,
               "RecorderThread: this instance leads, and has had no connection to the external messaging system for {} ms: {}. The other recorder says "
               "that it has one, so this instance gives up the lead and the other takes over when this instance's lease runs out",
               milliseconds_without, alarm_.why());
    stop_leading();
}

void RecorderThread::on_timer_event(pubsub_itc_fw::TimerID id) {
    if (id == check_timer_) {
        on_check_timer();
    } else if (id == lease_tick_timer_) {
        act_on(pubsub_itc_fw::required_value(lease_agent_, "RecorderThread: the lease agent").on_tick(Clock::now()));
    } else if (id == connection_report_timer_) {
        send_connection_report_to_peer();
    } else if (id == retry_timer_) {
        on_retry_timer();
    }
}

} // namespaces

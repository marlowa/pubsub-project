// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include "ArbiterThread.hpp"
#include "ArbiterConfiguration.hpp"

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <utility>

#include <fmt/format.h>

#include <lease_messages.hpp>
#include <pubsub_itc_fw/AllocatorConfiguration.hpp>
#include <pubsub_itc_fw/ApplicationThread.hpp>
#include <pubsub_itc_fw/ApplicationThreadConfiguration.hpp>
#include <pubsub_itc_fw/BumpAllocator.hpp>
#include <pubsub_itc_fw/ConnectionID.hpp>
#include <pubsub_itc_fw/EventMessage.hpp>
#include <pubsub_itc_fw/FwLogLevel.hpp>
#include <pubsub_itc_fw/HeldStatementFromAnotherPair.hpp>
#include <pubsub_itc_fw/InstancesBarredFromLeading.hpp>
#include <pubsub_itc_fw/LeaderEpoch.hpp>
#include <pubsub_itc_fw/LeaderStatement.hpp>
#include <pubsub_itc_fw/LeaseVoter.hpp>
#include <pubsub_itc_fw/LoggingMacros.hpp>
#include <pubsub_itc_fw/PeerStatementsFlag.hpp>
#include <pubsub_itc_fw/PrometheusEndpoint.hpp>
#include <pubsub_itc_fw/PubSubItcException.hpp>
#include <pubsub_itc_fw/QueueConfiguration.hpp>
#include <pubsub_itc_fw/QuillLogger.hpp>
#include <pubsub_itc_fw/Reactor.hpp>
#include <pubsub_itc_fw/RequiredValue.hpp>
#include <pubsub_itc_fw/TechnicalEventsSubscription.hpp>
#include <pubsub_itc_fw/TestEventChannel.hpp>
#include <pubsub_itc_fw/ThreadID.hpp>
#include <pubsub_itc_fw/TopicSubscriberThread.hpp>
#include <test_events.hpp>

namespace arbiter {

namespace {

// The witness's identity as a voter in deciding which arbiter is active. The arbiters are 1 and 2.
constexpr int64_t witness_voter_id = 3;

// The arbiter pool's identity as a voter in deciding which instance of a component pair leads. The
// instances are 1 and 2. Both arbiters answer as 3: the pool votes through whichever is active.
constexpr int64_t arbiter_pool_voter_id = 3;

// The scope label of the metrics this thread records.
constexpr const char* metrics_scope = "arbiter_thread";

// An arbiter's role as a test event names it.
pubsub_itc_fw::LeadershipRole leadership_role(ArbiterRole role) {
    switch (role) {
        case ArbiterRole::leader:
            return pubsub_itc_fw::LeadershipRole::Leader;
        case ArbiterRole::follower:
            return pubsub_itc_fw::LeadershipRole::Follower;
        case ArbiterRole::unknown:
            break;
    }
    return pubsub_itc_fw::LeadershipRole::Unknown;
}

pubsub_itc_fw::LeaseRefusalReason refusal_reason_for(pubsub_itc_fw::LeaseVoter::Verdict verdict) {
    switch (verdict) {
        case pubsub_itc_fw::LeaseVoter::Verdict::RefusedWhileRestarting:
            return pubsub_itc_fw::LeaseRefusalReason::restarting;
        case pubsub_itc_fw::LeaseVoter::Verdict::RefusedPromisedElsewhere:
            return pubsub_itc_fw::LeaseRefusalReason::promised_elsewhere;
        case pubsub_itc_fw::LeaseVoter::Verdict::RefusedEpochBehind:
            return pubsub_itc_fw::LeaseRefusalReason::epoch_behind;
        case pubsub_itc_fw::LeaseVoter::Verdict::RefusedMayNotLead:
            return pubsub_itc_fw::LeaseRefusalReason::may_not_lead;
        case pubsub_itc_fw::LeaseVoter::Verdict::Granted:
            break;
    }
    return pubsub_itc_fw::LeaseRefusalReason::unknown;
}

pubsub_itc_fw::QueueConfiguration make_queue_config() {
    pubsub_itc_fw::QueueConfiguration queue_configuration{};
    queue_configuration.low_watermark = 1;
    queue_configuration.high_watermark = 64;
    return queue_configuration;
}

pubsub_itc_fw::AllocatorConfiguration make_allocator_config(const ArbiterConfiguration& config, pubsub_itc_fw::QuillLogger& logger) {
    pubsub_itc_fw::AllocatorConfiguration allocator_configuration{};
    allocator_configuration.pool_name = "ArbiterPool";
    allocator_configuration.objects_per_pool = config.event_queue_pool_objects_per_slab;
    allocator_configuration.initial_pools = config.event_queue_pool_initial_slabs;
    allocator_configuration.handler_for_pool_exhausted = [&logger](void* /*context*/, int objects_per_pool) {
        PUBSUB_LOG(logger, pubsub_itc_fw::FwLogLevel::Error, "ArbiterPool exhausted: chaining new pool slab ({} objects)", objects_per_pool);
    };
    return allocator_configuration;
}

} // un-named namespace

std::string_view to_string(ArbiterRole role) {
    switch (role) {
        case ArbiterRole::unknown:
            return "unknown";
        case ArbiterRole::leader:
            return "leader";
        case ArbiterRole::follower:
            return "follower";
    }
    return "unknown";
}

ArbiterThread::ArbiterThread(pubsub_itc_fw::ApplicationThread::ConstructorToken token, pubsub_itc_fw::QuillLogger& logger, pubsub_itc_fw::Reactor& reactor,
                             const ArbiterConfiguration& config)
    : TopicSubscriberThread(token, logger, reactor, "ArbiterThread", pubsub_itc_fw::ThreadID{1}, make_queue_config(), make_allocator_config(config, logger),
                            pubsub_itc_fw::ApplicationThreadConfiguration{}, config.technical_events.publisher_services(),
                            "arbiter_" + std::to_string(config.instance_id), std::string(pubsub_itc_fw::TechnicalEventsSubscription::topic_name), 0)
    , config_(config)
    , peer_instance_id_{static_cast<int64_t>(config.peer_instance_id)}
    , component_voters_(config.lease.period)
    , lease_promise_store_(config.lease_promise_file, pubsub_itc_fw::LeasePromiseStore::current_boot_id(), config.trading_day)
    , component_statement_store_(config.lease_promise_file.empty() ? std::string{} : config.lease_promise_file + ".component_statements", config.trading_day) {}

void ArbiterThread::register_metrics() {
    pubsub_itc_fw::PrometheusEndpoint& metrics = get_reactor().metrics();
    active_gauge_ = metrics.register_gauge(metrics_scope, "arbiter_active",
                                           "1 while this arbiter is the active one, whose vote decides which sequencer and which matching engine lead. "
                                           "Expected to be 1 on one arbiter and 0 on the other");
    other_voters_connected_gauge_ = metrics.register_gauge(
        metrics_scope, "arbiter_other_voters_connected",
        "How many of the other arbiter and the witness this arbiter is connected to. Expected to be 2. With 1 the venue has lost resilience; an arbiter "
        "at 0 cannot be active");
    may_be_behind_gauge_ = metrics.register_gauge(
        metrics_scope, "arbiter_may_be_behind",
        "1 while this arbiter is active and answers no lease request, because the other arbiter may have confirmed a statement this one lacks. "
        "Expected to be 0");
    leases_granted_counter_ =
        metrics.register_counter(metrics_scope, "arbiter_leases_granted_total",
                                 "Leases granted to sequencers and matching engines, renewals included. Rises only on the active arbiter");
    leases_refused_counter_ =
        metrics.register_counter(metrics_scope, "arbiter_leases_refused_total", "Requests for a lease from sequencers and matching engines that were refused");
    leader_changes_counter_ = metrics.register_counter(
        metrics_scope, "arbiter_leader_changes_total",
        "Leases granted to an instance other than the one this arbiter last granted to in the same pair, its first grant in each pair included");
    statement_writes_failed_counter_ =
        metrics.register_counter(metrics_scope, "arbiter_statement_writes_failed_total",
                                 "Failures to write to disk what the leaders have said about whether their peers may lead. Expected to be 0");
}

void ArbiterThread::report_other_voters_connected() {
    const int voters_connected = (peer_active_connection().is_valid() ? 1 : 0) + (witness_connection_id_.is_valid() ? 1 : 0);
    other_voters_connected_gauge_.set(voters_connected);
}

void ArbiterThread::on_started() {
    register_metrics();
    // Only when a test started this arbiter (docs/availability/test_events.md). Made before the lease agent, which is given it.
    if (config_.test_events.enabled) {
        test_events_.emplace(test_event_links_, config_.test_events.component, static_cast<int64_t>(config_.instance_id), "ArbiterThread");
    }
    // An arbiter keeps no epoch on disk, so it starts knowing none. It does keep its promise in
    // deciding which arbiter is active, so that a restart by its supervisor does not forget it.
    pool_lease_.emplace("ArbiterThread", get_logger(), pool_links_, config_.own_pair.pair_id, static_cast<int64_t>(config_.instance_id), peer_instance_id_,
                        witness_voter_id, "the witness", config_.lease, std::chrono::steady_clock::now(), 0,
                        pubsub_itc_fw::PeerStatementsFlag{pubsub_itc_fw::PeerStatementsFlag::PeerAlwaysMayLead});
    if (test_events_.has_value()) {
        pool_lease_->report_test_events_to(*test_events_);
    }
    background_promise_recorder_.emplace(lease_promise_store_);
    pool_lease_->keep_promises_in(*background_promise_recorder_, lease_promise_store_.load(), lease_promise_store_.load_statement(),
                                  std::chrono::steady_clock::now());
    for (const auto& [pair_id, statement] : component_statement_store_.load()) {
        // A statement for a pair this arbiter is no longer configured to vote in is of no use to it.
        if (!votes_in(pair_id)) {
            continue;
        }
        component_voters_.learn_statement(pair_id, statement);
        if (statement.instance_that_may_not_lead() != 0) {
            statements_found_at_start_.emplace_back(pair_id, statement);
            PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info,
                       "ArbiterThread: group={} -- the recorded statement from instance {} at epoch {} says instance {} may not lead; no lease is granted "
                       "to it until its leader says otherwise",
                       pair_name(pair_id), statement.leader_id, statement.epoch, statement.instance_that_may_not_lead());
        }
    }
    statements_written_ = component_voters_.statements();
    if (config_.voting_pairs.size() > most_pairs_voted_in) {
        throw pubsub_itc_fw::PubSubItcException(fmt::format("ArbiterThread: configured to vote in {} pairs, more than the {} its record of statements holds",
                                                            config_.voting_pairs.size(), most_pairs_voted_in));
    }
    const std::chrono::milliseconds write_delay{config_.test_events.delay_statement_writes_ms};
    statement_writer_.emplace(
        [store = &component_statement_store_, write_delay](const StatementsRecord& record) {
            if (write_delay.count() > 0) {
                // A test setting that makes the disk as slow as one that stalled.
                std::this_thread::sleep_for(write_delay);
            }
            pubsub_itc_fw::ComponentStatementStore::Statements statements;
            for (size_t index = 0; index < record.count; ++index) {
                statements.emplace(record.entries[index].first, record.entries[index].second);
            }
            return store->save(statements);
        },
        "StatementWriter");
    peer_contact_.emplace(config_.lease, std::chrono::steady_clock::now());
    lease_tick_timer_id_ = create_recurring_timer_checked_between_messages();
    start_timer(lease_tick_timer_id_, pubsub_itc_fw::LeaseTiming::tick_interval);
    PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info,
               "ArbiterThread: deciding the active arbiter by leases (period={} ms, drift allowance={} ms, renewal every {} ms); no vote is granted or asked "
               "for during the first period",
               config_.lease.period.count(), config_.lease.drift_allowance.count(), config_.lease.renewal_interval.count());
}

void ArbiterThread::on_app_ready_event() {
    if (test_events_.has_value()) {
        connect_to_service(std::string(pubsub_itc_fw::TestEventChannel::service_name));
    }
    connect_to_service("peer");
    connect_to_service("witness");
}

void ArbiterThread::on_other_connection_established(pubsub_itc_fw::ConnectionID id) {
    if (test_events_.has_value() && test_events_->on_connection_established(id)) {
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info, "ArbiterThread: connection {} to the test's event listener established", id.get_value());
        // The statements read from disk at start, and a role taken, before the connection was made are reported now, so that
        // the test learns them whenever it connects.
        for (const auto& [pair_id, statement] : statements_found_at_start_) {
            test_events_->send_event(pubsub_itc_fw::StatementRecorded::message_pdu_id,
                                     pubsub_itc_fw::StatementRecorded{pair_id, statement.leader_id, statement.epoch, statement.instance_that_may_not_lead()});
        }
        if (role_ != ArbiterRole::unknown) {
            test_events_->role_changed("ArbiterThread", static_cast<int64_t>(config_.instance_id), pubsub_itc_fw::LeadershipRole::Unknown,
                                       leadership_role(role_), epoch_);
        }
        return;
    }
    const std::string_view service = id.service_name();
    const std::string peer_inbound_service = "inbound:" + std::to_string(config_.peer_listen_port);

    if (service == "peer" || service == peer_inbound_service) {
        (service == "peer" ? peer_connection_id_ : peer_inbound_connection_id_) = id;
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info, "ArbiterThread: {} peer connection {} established",
                   service == "peer" ? "outbound" : "inbound", id.get_value());
        // A peer that has just restarted knows no epochs at all. Telling it the highest granted in
        // each group means it will not grant a lower one if it becomes active; telling it each
        // statement means it will not grant a lease to an instance a leader has said may not lead.
        send_whole_state_to_peer(id);
    } else if (service == "witness") {
        witness_connection_id_ = id;
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info, "ArbiterThread: witness connection {} established", id.get_value());
    } else {
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info, "ArbiterThread: component connection {} established ({})", id.get_value(), service);
    }
    report_other_voters_connected();
}

void ArbiterThread::on_other_connection_lost(const pubsub_itc_fw::ConnectionID& id, const std::string& reason) {
    if (test_events_.has_value() && test_events_->on_connection_lost(id, reason)) {
        PUBSUB_LOG(get_logger(), departure_level(), "ArbiterThread: the connection to the test's event listener is lost ({}) -- no more test events are sent",
                   reason);
        return;
    }
    if (id == peer_connection_id_) {
        peer_connection_id_ = pubsub_itc_fw::ConnectionID{};
        PUBSUB_LOG(get_logger(), departure_level(), "ArbiterThread: outbound peer connection {} lost: {}", id.get_value(), reason);
    } else if (id == peer_inbound_connection_id_) {
        peer_inbound_connection_id_ = pubsub_itc_fw::ConnectionID{};
        PUBSUB_LOG(get_logger(), departure_level(), "ArbiterThread: inbound peer connection {} lost: {}", id.get_value(), reason);
    } else if (id == witness_connection_id_) {
        witness_connection_id_ = pubsub_itc_fw::ConnectionID{};
        PUBSUB_LOG(get_logger(), departure_level(), "ArbiterThread: witness connection {} lost: {}", id.get_value(), reason);
    } else {
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info, "ArbiterThread: component connection {} lost: {}", id.get_value(), reason);
    }
    report_other_voters_connected();
}

void ArbiterThread::on_other_framework_pdu_message(const pubsub_itc_fw::EventMessage& message) {
    if (test_events_.has_value() && test_events_->on_framework_pdu_message(message)) {
        release_pdu_payload(message);
        return;
    }
    const pubsub_itc_fw::ConnectionID& connection_id = message.connection_id();
    const auto pdu_id = message.pdu_id();

    if (connection_id == peer_connection_id_ || connection_id == peer_inbound_connection_id_) {
        handle_peer_pdu(connection_id, message);
    } else if (connection_id == witness_connection_id_) {
        if (pdu_id == pubsub_itc_fw::LeaseGrant::message_pdu_id) {
            handle_lease_grant(message);
        } else if (pdu_id == pubsub_itc_fw::LeaseRefusal::message_pdu_id) {
            handle_lease_refusal(message);
        } else {
            PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Warning, "ArbiterThread: unexpected PDU pdu_id={} from witness -- dropping", pdu_id);
        }
    } else if (pdu_id == pubsub_itc_fw::LeaseRequest::message_pdu_id) {
        handle_component_lease_request(connection_id, message);
    } else if (pdu_id == pubsub_itc_fw::StatementFromAnotherPair::message_pdu_id) {
        handle_statement_from_another_pair(message);
    } else {
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Warning, "ArbiterThread: unexpected PDU pdu_id={} from component on connection {} -- dropping",
                   pdu_id, connection_id.get_value());
    }
    release_pdu_payload(message);
}

void ArbiterThread::on_timer_event(pubsub_itc_fw::TimerID id) {
    if (id == lease_tick_timer_id_) {
        const auto now = std::chrono::steady_clock::now();
        act_on(pubsub_itc_fw::required_value(pool_lease_, "ArbiterThread: the lease of the arbiter pool").on_tick(now));
        send_heartbeats_to_peer(now);
        check_statement_writing();
        drop_statements_of_ended_leaderships();
    }
}

void ArbiterThread::handle_statement_from_another_pair(const pubsub_itc_fw::EventMessage& message) {
    auto& arena_buffer = decode_arena_buffer();
    pubsub_itc_fw::BumpAllocator arena(arena_buffer.data(), arena_buffer.size());
    arena.reset();
    size_t arena_bytes_needed = 0;
    size_t bytes_consumed = 0;
    pubsub_itc_fw::StatementFromAnotherPairView view{};
    if (!pubsub_itc_fw::decode(view, message.payload(), static_cast<size_t>(message.payload_size()), bytes_consumed, arena, arena_bytes_needed)) {
        PUBSUB_LOG_STR(get_logger(), pubsub_itc_fw::FwLogLevel::Error, "ArbiterThread: failed to decode a StatementFromAnotherPair -- dropping");
        return;
    }
    if (!votes_in(view.pair_id) || !votes_in(view.maker_pair_id)) {
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Warning,
                   "ArbiterThread: a statement by pair {} about pair {}, which this arbiter does not vote in both of -- dropping", view.maker_pair_id,
                   view.pair_id);
        return;
    }
    StatementFromAnotherPairHeld& held = statements_from_another_pair_[view.pair_id];
    held.maker_pair_id = view.maker_pair_id;
    // Only the leadership at the highest epoch this arbiter knows the maker's pair to have been granted may speak.
    static_cast<void>(held.statement.maker_epoch_known(component_voters_.highest_epoch(view.maker_pair_id)));
    if (held.statement.offer(pubsub_itc_fw::HeldStatementFromAnotherPair::Statement{
            view.maker_epoch, view.number, pubsub_itc_fw::InstancesBarredFromLeading{view.first_may_not_lead, view.second_may_not_lead}})) {
        apply_statement_from_another_pair(view.pair_id);
    }
}

void ArbiterThread::drop_statements_of_ended_leaderships() {
    for (auto& [pair_id, held] : statements_from_another_pair_) {
        if (held.statement.maker_epoch_known(component_voters_.highest_epoch(held.maker_pair_id))) {
            apply_statement_from_another_pair(pair_id);
        }
    }
}

void ArbiterThread::apply_statement_from_another_pair(int32_t pair_id) {
    const pubsub_itc_fw::InstancesBarredFromLeading barred = statements_from_another_pair_[pair_id].statement.barred_instances();
    component_voters_.set_instances_said_may_not_lead(pair_id, barred);
    if (barred.empty()) {
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info, "ArbiterThread: no instance of group={} is barred from leading any longer",
                   pair_name(pair_id));
    } else if (barred.first && barred.second) {
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info,
                   "ArbiterThread: told that neither instance of group={} may lead -- refusing both every lease request", pair_name(pair_id));
    } else {
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info,
                   "ArbiterThread: told that instance {} of group={} may not lead -- refusing it every lease request", barred.first ? 1 : 2,
                   pair_name(pair_id));
    }
}

void ArbiterThread::on_itc_message([[maybe_unused]] const pubsub_itc_fw::EventMessage& message) {}

bool ArbiterThread::votes_in(int32_t pair_id) const {
    return std::any_of(config_.voting_pairs.begin(), config_.voting_pairs.end(),
                       [&](const pubsub_itc_fw::VotingPair& pair) { return pair.pair_id == pair_id; });
}

std::string ArbiterThread::pair_name(int32_t pair_id) const {
    for (const pubsub_itc_fw::VotingPair& pair : config_.voting_pairs) {
        if (pair.pair_id == pair_id) {
            return pair.name;
        }
    }
    return pair_id == config_.own_pair.pair_id ? config_.own_pair.name : std::string{"unknown"};
}

pubsub_itc_fw::ConnectionID ArbiterThread::peer_active_connection() const {
    if (peer_connection_id_.is_valid()) {
        return peer_connection_id_;
    }
    return peer_inbound_connection_id_;
}

void ArbiterThread::adopt_role(ArbiterRole new_role) {
    if (new_role == role_) {
        return;
    }
    const auto transition_level = (role_ == ArbiterRole::unknown) ? pubsub_itc_fw::FwLogLevel::Info : pubsub_itc_fw::FwLogLevel::Warning;
    PUBSUB_LOG(get_logger(), transition_level, "ArbiterThread: role transition {} -> {} (epoch={})", to_string(role_), to_string(new_role), epoch_);
    if (test_events_.has_value()) {
        test_events_->role_changed("ArbiterThread", static_cast<int64_t>(config_.instance_id), leadership_role(role_), leadership_role(new_role), epoch_);
    }
    role_ = new_role;
    active_gauge_.set(role_ == ArbiterRole::leader ? 1 : 0);

    if (new_role == ArbiterRole::leader) {
        const auto now = std::chrono::steady_clock::now();
        component_voters_.became_active(now);
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info,
                   "ArbiterThread: now ACTIVE -- granting no component a lease for {} ms, because what the previously active arbiter promised is not known",
                   config_.lease.period.count());
        may_be_behind_ = peer_contact_->may_be_behind(now);
        if (may_be_behind_) {
            PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Warning,
                       "ArbiterThread: now ACTIVE, but no heartbeat this arbiter sent in the last {} ms has been echoed by the other arbiter, which may "
                       "since have confirmed alone a statement this one lacks -- granting no component a lease until the other arbiter is heard from "
                       "again. Until then each pair can elect a leader only with both of its instances' votes",
                       std::chrono::duration_cast<std::chrono::milliseconds>(peer_contact_->may_be_behind_after()).count());
        }
    } else {
        component_voters_.became_passive();
        may_be_behind_ = false;
    }
    may_be_behind_gauge_.set(may_be_behind_ ? 1 : 0);
}

void ArbiterThread::act_on(pubsub_itc_fw::PairLeaseAgent::Change change) {
    switch (change) {
        case pubsub_itc_fw::PairLeaseAgent::Change::BecameLeader:
            epoch_ = pubsub_itc_fw::required_value(pool_lease_, "ArbiterThread: the lease of the arbiter pool").epoch();
            adopt_role(ArbiterRole::leader);
            break;
        case pubsub_itc_fw::PairLeaseAgent::Change::StoppedLeading:
        case pubsub_itc_fw::PairLeaseAgent::Change::AgreedPeerLeads:
            epoch_ = pubsub_itc_fw::required_value(pool_lease_, "ArbiterThread: the lease of the arbiter pool").highest_epoch();
            adopt_role(ArbiterRole::follower);
            break;
        case pubsub_itc_fw::PairLeaseAgent::Change::Nothing:
            break;
    }
}

void ArbiterThread::ArbiterTestEventLinks::send_test_event(const pubsub_itc_fw::ConnectionID& connection, int16_t pdu_id, const uint8_t* bytes, size_t size) {
    owner_.send_pdu_payload(connection, pdu_id, 0, bytes, size);
}

void ArbiterThread::PoolLinks::send_request_to_peer(const pubsub_itc_fw::LeaseRequest& request) {
    const pubsub_itc_fw::ConnectionID peer = owner_.peer_active_connection();
    if (peer.is_valid()) {
        owner_.send_pdu(peer, pubsub_itc_fw::LeaseRequest::message_pdu_id, 0, request);
    }
}

void ArbiterThread::PoolLinks::send_request_to_third_voter(const pubsub_itc_fw::LeaseRequest& request) {
    if (owner_.witness_connection_id_.is_valid()) {
        owner_.send_pdu(owner_.witness_connection_id_, pubsub_itc_fw::LeaseRequest::message_pdu_id, 0, request);
    }
}

void ArbiterThread::PoolLinks::send_grant(const pubsub_itc_fw::ConnectionID& connection_id, const pubsub_itc_fw::LeaseGrant& grant) {
    owner_.send_pdu(connection_id, pubsub_itc_fw::LeaseGrant::message_pdu_id, 0, grant);
}

void ArbiterThread::PoolLinks::send_refusal(const pubsub_itc_fw::ConnectionID& connection_id, const pubsub_itc_fw::LeaseRefusal& refusal) {
    owner_.send_pdu(connection_id, pubsub_itc_fw::LeaseRefusal::message_pdu_id, 0, refusal);
}

void ArbiterThread::handle_lease_request(const pubsub_itc_fw::ConnectionID& connection_id, const pubsub_itc_fw::EventMessage& message) {
    auto& arena_buffer = decode_arena_buffer();
    pubsub_itc_fw::BumpAllocator arena(arena_buffer.data(), arena_buffer.size());
    arena.reset();
    size_t arena_bytes_needed = 0;
    size_t bytes_consumed = 0;
    pubsub_itc_fw::LeaseRequestView request{};
    if (!pubsub_itc_fw::decode(request, message.payload(), static_cast<size_t>(message.payload_size()), bytes_consumed, arena, arena_bytes_needed)) {
        PUBSUB_LOG_STR(get_logger(), pubsub_itc_fw::FwLogLevel::Error, "ArbiterThread: failed to decode LeaseRequest from peer -- dropping");
        return;
    }
    if (request.pair_id != config_.own_pair.pair_id) {
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Warning, "ArbiterThread: LeaseRequest for pair {} on the peer link -- dropping", request.pair_id);
        return;
    }
    act_on(
        pubsub_itc_fw::required_value(pool_lease_, "ArbiterThread: the lease of the arbiter pool")
            .on_request(connection_id, request.candidate_instance_id, request.epoch, request.request_id,
                        pubsub_itc_fw::LeaderStatement{request.statement_leader_id, request.statement_epoch, request.statement_number, request.peer_may_lead},
                        std::chrono::steady_clock::now()));
}

void ArbiterThread::handle_lease_grant(const pubsub_itc_fw::EventMessage& message) {
    auto& arena_buffer = decode_arena_buffer();
    pubsub_itc_fw::BumpAllocator arena(arena_buffer.data(), arena_buffer.size());
    arena.reset();
    size_t arena_bytes_needed = 0;
    size_t bytes_consumed = 0;
    pubsub_itc_fw::LeaseGrantView grant{};
    if (!pubsub_itc_fw::decode(grant, message.payload(), static_cast<size_t>(message.payload_size()), bytes_consumed, arena, arena_bytes_needed)) {
        PUBSUB_LOG_STR(get_logger(), pubsub_itc_fw::FwLogLevel::Error, "ArbiterThread: failed to decode LeaseGrant -- dropping");
        return;
    }
    act_on(pubsub_itc_fw::required_value(pool_lease_, "ArbiterThread: the lease of the arbiter pool")
               .on_grant(grant.voter_instance_id, grant.epoch, grant.request_id, grant.echoed_statement_number, std::chrono::steady_clock::now()));
}

void ArbiterThread::handle_lease_refusal(const pubsub_itc_fw::EventMessage& message) {
    auto& arena_buffer = decode_arena_buffer();
    pubsub_itc_fw::BumpAllocator arena(arena_buffer.data(), arena_buffer.size());
    arena.reset();
    size_t arena_bytes_needed = 0;
    size_t bytes_consumed = 0;
    pubsub_itc_fw::LeaseRefusalView refusal{};
    if (!pubsub_itc_fw::decode(refusal, message.payload(), static_cast<size_t>(message.payload_size()), bytes_consumed, arena, arena_bytes_needed)) {
        PUBSUB_LOG_STR(get_logger(), pubsub_itc_fw::FwLogLevel::Error, "ArbiterThread: failed to decode LeaseRefusal -- dropping");
        return;
    }
    act_on(pubsub_itc_fw::required_value(pool_lease_, "ArbiterThread: the lease of the arbiter pool")
               .on_refusal(refusal.voter_instance_id, refusal.highest_epoch, refusal.request_id, refusal.reason, std::chrono::steady_clock::now()));
}

void ArbiterThread::handle_component_lease_request(const pubsub_itc_fw::ConnectionID& connection_id, const pubsub_itc_fw::EventMessage& message) {
    auto& arena_buffer = decode_arena_buffer();
    pubsub_itc_fw::BumpAllocator arena(arena_buffer.data(), arena_buffer.size());
    arena.reset();
    size_t arena_bytes_needed = 0;
    size_t bytes_consumed = 0;
    pubsub_itc_fw::LeaseRequestView request{};
    if (!pubsub_itc_fw::decode(request, message.payload(), static_cast<size_t>(message.payload_size()), bytes_consumed, arena, arena_bytes_needed)) {
        PUBSUB_LOG_STR(get_logger(), pubsub_itc_fw::FwLogLevel::Error, "ArbiterThread: failed to decode a component's LeaseRequest -- dropping");
        return;
    }
    if (!votes_in(request.pair_id)) {
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Warning,
                   "ArbiterThread: component LeaseRequest for pair {}, which this arbiter is not configured to vote in -- dropping", request.pair_id);
        return;
    }

    // Both arbiters, active and passive, record a leader's statement from its request, write it to disk,
    // and tell the leader they hold it. The leader acts on a command its peer lacks only once its peer or
    // both arbiters hold the statement, so that a change of active arbiter cannot lose it.
    const bool statement_changed = record_component_statement(connection_id, request);

    // A passive arbiter grants and refuses nothing. The component sent the same request to the active
    // arbiter, with the same id, and a refusal from here would cancel it.
    if (!component_voters_.active()) {
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Debug,
                   "ArbiterThread: not active -- leaving group={} instance {}'s LeaseRequest to the active arbiter", pair_name(request.pair_id),
                   request.candidate_instance_id);
        return;
    }

    // An arbiter that became active while it may lack a statement the other confirmed alone answers nothing until a fresh echo
    // of its own heartbeat shows the other has since sent it its whole state.
    if (may_be_behind_) {
        if (pubsub_itc_fw::required_value(peer_contact_, "ArbiterThread: the contact with the peer arbiter").may_be_behind(std::chrono::steady_clock::now())) {
            PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Debug,
                       "ArbiterThread: may lack a statement the other arbiter confirmed alone -- not answering group={} instance {}'s LeaseRequest",
                       pair_name(request.pair_id), request.candidate_instance_id);
            return;
        }
        may_be_behind_ = false;
        may_be_behind_gauge_.set(0);
        PUBSUB_LOG_STR(get_logger(), pubsub_itc_fw::FwLogLevel::Info,
                       "ArbiterThread: the other arbiter has echoed a recent heartbeat, after sending its whole state -- granting leases again");
    }

    const int32_t highest_before = component_voters_.highest_epoch(request.pair_id);
    const pubsub_itc_fw::LeaseVoter::Answer answer =
        component_voters_.consider(request.pair_id, request.candidate_instance_id, request.epoch, std::chrono::steady_clock::now());

    if (answer.verdict == pubsub_itc_fw::LeaseVoter::Verdict::Granted) {
        // The grant echoes no statement: the arbiter confirms one with StatementHeld instead, as the
        // passive arbiter does, and the leader counts the two arbiters' confirmations separately.
        pubsub_itc_fw::LeaseGrant grant{};
        grant.voter_instance_id = arbiter_pool_voter_id;
        grant.pair_id = request.pair_id;
        grant.epoch = request.epoch;
        grant.request_id = request.request_id;
        grant.echoed_statement_number = 0;
        send_pdu(connection_id, pubsub_itc_fw::LeaseGrant::message_pdu_id, 0, grant);
        leases_granted_counter_.increment();

        int64_t& last = last_granted_to_[request.pair_id];
        if (last != request.candidate_instance_id) {
            PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info, "ArbiterThread: group={} lease granted to instance {} at epoch {}",
                       pair_name(request.pair_id), request.candidate_instance_id, request.epoch);
            if (test_events_.has_value()) {
                test_events_->lease_granted_to(request.pair_id, request.candidate_instance_id, request.epoch);
            }
            leader_changes_counter_.increment();
            last = request.candidate_instance_id;
        }
        if (answer.highest_epoch > highest_before || statement_changed) {
            const pubsub_itc_fw::ConnectionID peer = peer_active_connection();
            if (peer.is_valid()) {
                send_group_state_to_peer(peer, request.pair_id);
            }
        }
        return;
    }

    pubsub_itc_fw::LeaseRefusal refusal{};
    refusal.voter_instance_id = arbiter_pool_voter_id;
    refusal.pair_id = request.pair_id;
    refusal.highest_epoch = answer.highest_epoch;
    refusal.request_id = request.request_id;
    refusal.reason = refusal_reason_for(answer.verdict);
    send_pdu(connection_id, pubsub_itc_fw::LeaseRefusal::message_pdu_id, 0, refusal);
    leases_refused_counter_.increment();
    PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Debug, "ArbiterThread: group={} refused instance {} at epoch {} ({})", pair_name(request.pair_id),
               request.candidate_instance_id, request.epoch, pubsub_itc_fw::to_string(refusal.reason));
    if (test_events_.has_value()) {
        const std::pair<int64_t, pubsub_itc_fw::LeaseRefusalReason> refused{request.candidate_instance_id, refusal.reason};
        const auto [last, first_refusal] = last_refused_to_.try_emplace(request.pair_id, refused);
        if (first_refusal || last->second != refused) {
            last->second = refused;
            test_events_->lease_refused_to(request.pair_id, request.candidate_instance_id, request.epoch, pubsub_itc_fw::to_string(refusal.reason));
        }
    }
}

bool ArbiterThread::record_component_statement(const pubsub_itc_fw::ConnectionID& connection_id, const pubsub_itc_fw::LeaseRequestView& request) {
    const pubsub_itc_fw::LeaderStatement statement{request.statement_leader_id, request.statement_epoch, request.statement_number, request.peer_may_lead};
    if (statement.leader_id == 0) {
        return false;
    }
    const pubsub_itc_fw::LeaderStatement before = component_voters_.statement(request.pair_id);
    const int64_t held = component_voters_.record_statement(request.pair_id, statement);
    const bool changed = !component_voters_.statement(request.pair_id).same_as(before);
    if (changed) {
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info, "ArbiterThread: group={} instance {} says at epoch {} (statement {}) that its peer {}",
                   pair_name(request.pair_id), statement.leader_id, statement.epoch, statement.number, statement.peer_may_lead ? "may lead" : "may not lead");
    }
    if (changed) {
        statements_changed();
    }
    if (held == 0) {
        // This arbiter holds a newer statement than the one on the request, so it does not confirm it.
        return changed;
    }
    if (statement_written(request.pair_id, statement)) {
        confirm_statement(connection_id, request.pair_id, statement);
        confirmation_owed_.erase(request.pair_id);
    } else {
        // Held in memory only, so not yet confirmed: it is confirmed on this connection once a write puts it on disk.
        confirmation_owed_[request.pair_id] = connection_id;
    }
    return changed;
}

void ArbiterThread::confirm_statement(const pubsub_itc_fw::ConnectionID& connection_id, int32_t pair_id, const pubsub_itc_fw::LeaderStatement& statement) {
    // The active arbiter confirms alone once it has heard nothing from the other arbiter for long enough that the other, if it
    // becomes active, knows it may lack this statement. It then owes the other its whole state before its next echo.
    const bool alone =
        component_voters_.active() &&
        pubsub_itc_fw::required_value(peer_contact_, "ArbiterThread: the contact with the peer arbiter").may_confirm_alone(std::chrono::steady_clock::now());
    if (alone) {
        owe_whole_state_on_outbound_ = true;
        owe_whole_state_on_inbound_ = true;
    }
    pubsub_itc_fw::StatementHeld confirmation{};
    confirmation.alone = alone;
    confirmation.arbiter_instance_id = static_cast<int64_t>(config_.instance_id);
    confirmation.pair_id = pair_id;
    confirmation.statement_leader_id = statement.leader_id;
    confirmation.statement_epoch = statement.epoch;
    confirmation.statement_number = statement.number;
    send_pdu(connection_id, pubsub_itc_fw::StatementHeld::message_pdu_id, 0, confirmation);
}

bool ArbiterThread::statement_written(int32_t pair_id, const pubsub_itc_fw::LeaderStatement& statement) const {
    const auto found = statements_written_.find(pair_id);
    return found != statements_written_.end() && found->second.same_as(statement);
}

void ArbiterThread::statements_changed() {
    statements_unwritten_ = true;
    start_writing_statements();
}

void ArbiterThread::start_writing_statements() {
    if (!statement_writer_.has_value() || statement_writer_->in_progress()) {
        // The write in progress is followed by another, with the statements as they are then, when it finishes.
        return;
    }
    StatementsRecord record;
    for (const auto& [pair_id, statement] : component_voters_.statements()) {
        if (record.count == most_pairs_voted_in) {
            break;
        }
        record.entries[record.count++] = {pair_id, statement};
    }
    if (statement_writer_->start(record)) {
        statements_being_written_ = record;
        statements_unwritten_ = false;
    }
}

void ArbiterThread::check_statement_writing() {
    if (!statement_writer_.has_value()) {
        return;
    }
    if (const std::optional<bool> written = statement_writer_->result(); written.has_value()) {
        if (*written) {
            statements_written_.clear();
            for (size_t index = 0; index < statements_being_written_.count; ++index) {
                statements_written_.emplace(statements_being_written_.entries[index].first, statements_being_written_.entries[index].second);
            }
            for (auto owed = confirmation_owed_.begin(); owed != confirmation_owed_.end();) {
                const pubsub_itc_fw::LeaderStatement held = component_voters_.statement(owed->first);
                if (statement_written(owed->first, held)) {
                    confirm_statement(owed->second, owed->first, held);
                    owed = confirmation_owed_.erase(owed);
                } else {
                    ++owed;
                }
            }
        } else {
            PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Error,
                       "ArbiterThread: could not write the component statements to '{}' -- the newest statements are held in memory only, and are "
                       "not confirmed; the write is tried again",
                       component_statement_store_.path());
            statement_writes_failed_counter_.increment();
            statements_unwritten_ = true;
        }
    }
    if (statements_unwritten_) {
        start_writing_statements();
    }
}

void ArbiterThread::send_whole_state_to_peer(const pubsub_itc_fw::ConnectionID& connection_id) {
    std::map<int32_t, bool> groups;
    for (const auto& entry : component_voters_.highest_epochs()) {
        groups[entry.first] = true;
    }
    for (const auto& entry : component_voters_.statements()) {
        groups[entry.first] = true;
    }
    for (const auto& entry : groups) {
        send_group_state_to_peer(connection_id, entry.first);
    }
    (connection_id == peer_connection_id_ ? owe_whole_state_on_outbound_ : owe_whole_state_on_inbound_) = false;
}

void ArbiterThread::send_heartbeats_to_peer(std::chrono::steady_clock::time_point now) {
    pubsub_itc_fw::ArbiterHeartbeat heartbeat{};
    heartbeat.sent_at_nanoseconds = pubsub_itc_fw::VoterPeerContact::sent_at(now);
    heartbeat.echoed_nanoseconds = pubsub_itc_fw::required_value(peer_contact_, "ArbiterThread: the contact with the peer arbiter").echo();
    for (const pubsub_itc_fw::ConnectionID& connection_id : {peer_connection_id_, peer_inbound_connection_id_}) {
        if (!connection_id.is_valid()) {
            continue;
        }
        // Every statement this arbiter confirmed alone goes ahead of the echo on the same connection, which delivers in order.
        if (connection_id == peer_connection_id_ ? owe_whole_state_on_outbound_ : owe_whole_state_on_inbound_) {
            send_whole_state_to_peer(connection_id);
        }
        send_pdu(connection_id, pubsub_itc_fw::ArbiterHeartbeat::message_pdu_id, 0, heartbeat);
    }
}

void ArbiterThread::handle_arbiter_heartbeat(const pubsub_itc_fw::EventMessage& message) {
    auto& arena_buffer = decode_arena_buffer();
    pubsub_itc_fw::BumpAllocator arena(arena_buffer.data(), arena_buffer.size());
    arena.reset();
    size_t arena_bytes_needed = 0;
    size_t bytes_consumed = 0;
    pubsub_itc_fw::ArbiterHeartbeatView heartbeat{};
    if (!pubsub_itc_fw::decode(heartbeat, message.payload(), static_cast<size_t>(message.payload_size()), bytes_consumed, arena, arena_bytes_needed)) {
        PUBSUB_LOG_STR(get_logger(), pubsub_itc_fw::FwLogLevel::Error, "ArbiterThread: failed to decode ArbiterHeartbeat -- dropping");
        return;
    }
    pubsub_itc_fw::required_value(peer_contact_, "ArbiterThread: the contact with the peer arbiter")
        .on_heartbeat(heartbeat.sent_at_nanoseconds, heartbeat.echoed_nanoseconds, std::chrono::steady_clock::now());
}

void ArbiterThread::send_group_state_to_peer(const pubsub_itc_fw::ConnectionID& connection_id, int32_t pair_id) {
    pubsub_itc_fw::ArbiterStateRecord record{};
    record.pair_id = pair_id;
    record.epoch = component_voters_.highest_epoch(pair_id);
    // The epoch records which instance leads in it: its remainder on division by 4 is that instance's id.
    record.leader_instance_id = record.epoch % pubsub_itc_fw::LeaderEpoch::epoch_stride;
    record.component_instance_id = record.leader_instance_id;
    const pubsub_itc_fw::LeaderStatement statement = component_voters_.statement(pair_id);
    record.statement_leader_id = statement.leader_id;
    record.statement_epoch = statement.epoch;
    record.statement_number = statement.number;
    record.peer_may_lead = statement.peer_may_lead;
    send_pdu(connection_id, pubsub_itc_fw::ArbiterStateRecord::message_pdu_id, 0, record);
}

void ArbiterThread::handle_peer_pdu(const pubsub_itc_fw::ConnectionID& connection_id, const pubsub_itc_fw::EventMessage& message) {
    const auto pdu_id = message.pdu_id();
    pubsub_itc_fw::required_value(peer_contact_, "ArbiterThread: the contact with the peer arbiter").heard(std::chrono::steady_clock::now());
    if (pdu_id == pubsub_itc_fw::ArbiterHeartbeat::message_pdu_id) {
        handle_arbiter_heartbeat(message);
    } else if (pdu_id == pubsub_itc_fw::LeaseRequest::message_pdu_id) {
        handle_lease_request(connection_id, message);
    } else if (pdu_id == pubsub_itc_fw::LeaseGrant::message_pdu_id) {
        handle_lease_grant(message);
    } else if (pdu_id == pubsub_itc_fw::LeaseRefusal::message_pdu_id) {
        handle_lease_refusal(message);
    } else if (pdu_id == pubsub_itc_fw::ArbiterStateRecord::message_pdu_id) {
        handle_arbiter_state_record(message);
    } else {
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Warning, "ArbiterThread: unknown peer PDU id {} -- dropping", pdu_id);
    }
}

void ArbiterThread::handle_arbiter_state_record(const pubsub_itc_fw::EventMessage& message) {
    auto& arena_buffer = decode_arena_buffer();
    pubsub_itc_fw::BumpAllocator arena(arena_buffer.data(), arena_buffer.size());
    arena.reset();
    size_t arena_bytes_needed = 0;
    size_t bytes_consumed = 0;
    pubsub_itc_fw::ArbiterStateRecordView record{};
    if (!pubsub_itc_fw::decode(record, message.payload(), static_cast<size_t>(message.payload_size()), bytes_consumed, arena, arena_bytes_needed)) {
        PUBSUB_LOG_STR(get_logger(), pubsub_itc_fw::FwLogLevel::Error, "ArbiterThread: failed to decode ArbiterStateRecord -- dropping");
        return;
    }
    component_voters_.learn_epoch(record.pair_id, record.epoch);
    const pubsub_itc_fw::LeaderStatement statement{record.statement_leader_id, record.statement_epoch, record.statement_number, record.peer_may_lead};
    if (statement.leader_id != 0 && component_voters_.learn_statement(record.pair_id, statement)) {
        statements_changed();
        PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info, "ArbiterThread: peer reports group={} instance {} said at epoch {} that its peer {}",
                   pair_name(record.pair_id), statement.leader_id, statement.epoch, statement.peer_may_lead ? "may lead" : "may not lead");
    }
    PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Debug, "ArbiterThread: peer reports group={} has been granted epoch {}", pair_name(record.pair_id),
               record.epoch);
}

void ArbiterThread::on_pubsub_message(const pubsub_itc_fw::EventMessage& message) {
    if (!pubsub_itc_fw::TechnicalEventsSubscription::is_end_of_day_end(message, config_.trading_day)) {
        return;
    }
    pubsub_itc_fw::TechnicalEventsSubscription::record_the_end(config_.last_state_file, config_.trading_day);
    PUBSUB_LOG(get_logger(), pubsub_itc_fw::FwLogLevel::Info,
               "ArbiterThread: the end-of-day end of trading day {} at seq={} arrived on the technical_events topic -- stopping for the end of day",
               config_.trading_day, message.seq_no());
    stop_for_end_of_day(fmt::format("the end-of-day end of trading day {} at seq={}, from the technical_events topic", config_.trading_day, message.seq_no()));
}

} // namespaces

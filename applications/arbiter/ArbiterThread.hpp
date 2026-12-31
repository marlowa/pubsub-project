#pragma once

// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <array>
#include <chrono>
#include <cstdint> // IWYU pragma: keep
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <pubsub_itc_fw/ApplicationThread.hpp>
#include <pubsub_itc_fw/ConnectionID.hpp>
#include <pubsub_itc_fw/CounterHandle.hpp>
#include <pubsub_itc_fw/EventMessage.hpp>
#include <pubsub_itc_fw/GaugeHandle.hpp>
#include <pubsub_itc_fw/QuillLogger.hpp>
#include <pubsub_itc_fw/Reactor.hpp>
#include <pubsub_itc_fw/TopicSubscriberThread.hpp>

#include <lease_messages.hpp>
#include <pubsub_itc_fw/BackgroundPromiseRecorder.hpp>
#include <pubsub_itc_fw/BackgroundRecorder.hpp>
#include <pubsub_itc_fw/LeaseLinksInterface.hpp>
#include <pubsub_itc_fw/LeasePromiseStore.hpp>
#include <pubsub_itc_fw/PairLeaseAgent.hpp>
#include <pubsub_itc_fw/TestEventChannel.hpp>

#include "ArbiterConfiguration.hpp"
#include <pubsub_itc_fw/ComponentLeaseVoters.hpp>
#include <pubsub_itc_fw/ComponentStatementStore.hpp>
#include <pubsub_itc_fw/HeldStatementFromAnotherPair.hpp>
#include <pubsub_itc_fw/LeaderStatement.hpp>
#include <pubsub_itc_fw/VoterPeerContact.hpp>

namespace arbiter {

/**
 * @brief Whether an arbiter is active (leader) or passive (follower), or has not yet been decided (unknown).
 *
 * to_string() gives these three names, which the Quill log prints on every change of role.
 */
enum class ArbiterRole : uint8_t { unknown, leader, follower };

/// The name of @p role as the Quill log prints it: "unknown", "leader" or "follower".
[[nodiscard]] std::string_view to_string(ArbiterRole role);

/**
 * @brief ApplicationThread subclass implementing the arbiter.
 *
 * The arbiter pool is the third voter in deciding which instance of each pair leads, for every pair
 * the configuration lists in ArbiterConfiguration::voting_pairs. An instance leads only while a
 * majority of three voters -- itself, its peer and the arbiter pool -- has granted it a lease that has
 * not run out. See docs/availability/majority_leases.md.
 *
 * Two arbiters form the pool, and it votes through whichever of them is active. An arbiter is active
 * only while a majority of three other voters -- the two arbiters and the witness -- has granted it a
 * lease in turn. Its own vote is one of the three, so it needs a grant from its peer or the witness.
 * An active arbiter that can reach neither stops being active when its lease runs out, so at most one
 * arbiter is ever active.
 *
 * Components connect to both arbiters and send each request for a lease to both. The active arbiter
 * answers; the passive one stays silent (see ComponentLeaseVoters). An arbiter that becomes active
 * grants nothing to any component for one lease period, because it does not know what the previously
 * active arbiter promised.
 *
 * Threading: ThreadID 1.
 */
class ArbiterThread : public pubsub_itc_fw::TopicSubscriberThread {
  public:
    ArbiterThread(pubsub_itc_fw::ApplicationThread::ConstructorToken token, pubsub_itc_fw::QuillLogger& logger, pubsub_itc_fw::Reactor& reactor,
                  const ArbiterConfiguration& config);

  protected:
    void on_started() override;
    void on_app_ready_event() override;
    void on_other_connection_established(pubsub_itc_fw::ConnectionID id) override;
    void on_other_connection_lost(const pubsub_itc_fw::ConnectionID& id, const std::string& reason) override;
    void on_other_framework_pdu_message(const pubsub_itc_fw::EventMessage& message) override;
    // A record of the technical_events topic: on the end-of-day end of this component's trading day, it stops for the end of
    // day (docs/venue/start_and_end_of_day.md, section 4.4, decision 10c).
    void on_pubsub_message(const pubsub_itc_fw::EventMessage& message) override;
    void on_timer_event(pubsub_itc_fw::TimerID id) override;
    void on_itc_message(const pubsub_itc_fw::EventMessage& message) override;

  private:
    // How the lease rules reach the other two voters in deciding which arbiter is active: the peer
    // arbiter and the witness.
    class PoolLinks : public pubsub_itc_fw::LeaseLinksInterface {
      public:
        explicit PoolLinks(ArbiterThread& owner) : owner_(owner) {}
        void send_request_to_peer(const pubsub_itc_fw::LeaseRequest& request) override;
        void send_request_to_third_voter(const pubsub_itc_fw::LeaseRequest& request) override;
        void send_grant(const pubsub_itc_fw::ConnectionID& connection_id, const pubsub_itc_fw::LeaseGrant& grant) override;
        void send_refusal(const pubsub_itc_fw::ConnectionID& connection_id, const pubsub_itc_fw::LeaseRefusal& refusal) override;

      private:
        ArbiterThread& owner_;
    };

    // How the test event channel sends its messages, when a test started this arbiter (docs/availability/test_events.md).
    class ArbiterTestEventLinks : public pubsub_itc_fw::TestEventLinksInterface {
      public:
        explicit ArbiterTestEventLinks(ArbiterThread& owner) : owner_(owner) {}
        void send_test_event(const pubsub_itc_fw::ConnectionID& connection, int16_t pdu_id, const uint8_t* bytes, size_t size) override;

      private:
        ArbiterThread& owner_;
    };

    const ArbiterConfiguration& config_;

    // Whether this arbiter is active, as last decided by the lease rules, and the epoch it is active in.
    ArbiterRole role_{ArbiterRole::unknown};
    int32_t epoch_{0};

    // Drives the lease rules. Recurring, every LeaseTiming::tick_interval.
    pubsub_itc_fw::TimerID lease_tick_timer_id_{};

    // Peer arbiter connections (outbound + inbound).
    pubsub_itc_fw::ConnectionID peer_connection_id_;
    pubsub_itc_fw::ConnectionID peer_inbound_connection_id_;

    // The peer's instance_id, from configuration.
    int64_t peer_instance_id_{0};

    // Witness connection (outbound).
    pubsub_itc_fw::ConnectionID witness_connection_id_;

    PoolLinks pool_links_{*this};

    // This arbiter's side of the lease rules for deciding which arbiter is active. Constructed at
    // the initial event, because it needs the moment this arbiter started.
    std::optional<pubsub_itc_fw::PairLeaseAgent> pool_lease_;

    // The test events this thread sends, when a test started this arbiter. Constructed at the initial event, before
    // pool_lease_, so that the lease agent can be given it.
    ArbiterTestEventLinks test_event_links_{*this};
    std::optional<pubsub_itc_fw::TestEventChannel> test_events_;

    // The pool's vote on which instance of each component pair leads, held while this arbiter is active.
    pubsub_itc_fw::ComponentLeaseVoters component_voters_;

    // Where this arbiter's promise in deciding which arbiter is active outlives the process, until the
    // machine reboots.
    pubsub_itc_fw::LeasePromiseStore lease_promise_store_;
    // Writes promise records on a thread of its own, so that refreshing one does not stop this
    // instance answering lease requests while the disk is written (BUG-0107). Declared after the
    // store it writes to, so it is destroyed first. Constructed only when there is a lease agent.
    std::optional<pubsub_itc_fw::BackgroundPromiseRecorder> background_promise_recorder_;

    // The newest statement from each component pair's leader about whether its peer may lead,
    // kept on disk beside the promise record, so that a restart does not forget it.
    pubsub_itc_fw::ComponentStatementStore component_statement_store_;

    // The statements held, as handed to the writer thread: fixed in size, so that handing them over allocates nothing.
    // An arbiter votes in a few pairs, one for each kind of component that leads (docs/availability/recording_statements_in_the_background.md).
    static constexpr size_t most_pairs_voted_in = 8;
    struct StatementsRecord {
        std::array<std::pair<int32_t, pubsub_itc_fw::LeaderStatement>, most_pairs_voted_in> entries{};
        size_t count{0};
    };
    // Writes the statement file on a thread of its own, so that this thread never waits for the disk to answer a lease
    // request (BUG-0142). Declared after the store it writes to, so it is destroyed first.
    std::optional<pubsub_itc_fw::BackgroundRecorder<StatementsRecord>> statement_writer_;
    // Whether the statements held differ from those last written or being written, so that another write is owed.
    bool statements_unwritten_{false};
    // The statements in the write in progress, and those the last successful write put on disk.
    StatementsRecord statements_being_written_{};
    std::map<int32_t, pubsub_itc_fw::LeaderStatement> statements_written_;
    // For each pair, the connection of the latest request whose statement is held but not yet on disk, to be confirmed on
    // with StatementHeld once it is.
    std::map<int32_t, pubsub_itc_fw::ConnectionID> confirmation_owed_;

    // When this arbiter last heard from the other, and the echoes of its heartbeats: whether it may confirm statements alone,
    // and whether, on becoming active, it may lack a statement the other confirmed alone. Constructed at the initial event.
    std::optional<pubsub_itc_fw::VoterPeerContact> peer_contact_;
    // Whether this arbiter must send the other its whole state on each peer connection before the next heartbeat on it, because
    // it has confirmed a statement alone since it last did, or has started. A connection delivers in order, so the other
    // arbiter receives every such statement before an echo that shows it is not behind.
    bool owe_whole_state_on_outbound_{true};
    bool owe_whole_state_on_inbound_{true};
    // Whether this arbiter became active while it may lack a statement the other confirmed alone. It then answers no
    // component's lease request until a fresh echo of its own heartbeat arrives.
    bool may_be_behind_{false};

    // The statements found on disk at start that say an instance may not lead, by pair, reported to the test when its
    // connection is made, since they are read before it can be (docs/availability/test_events.md).
    std::vector<std::pair<int32_t, pubsub_itc_fw::LeaderStatement>> statements_found_at_start_;

    // The instance last granted a lease in each pair, so that a change of leader is logged and a
    // renewal is not.
    std::map<int32_t, int64_t> last_granted_to_;
    // The instance last refused a lease in each pair, and why, so that the test is told once of an instance that goes on
    // asking.
    std::map<int32_t, std::pair<int64_t, pubsub_itc_fw::LeaseRefusalReason>> last_refused_to_;

    // What this arbiter reports on its metrics port (docs/operations/metrics.md). Each does nothing when metrics are disabled.
    pubsub_itc_fw::GaugeHandle active_gauge_;
    pubsub_itc_fw::GaugeHandle other_voters_connected_gauge_;
    pubsub_itc_fw::GaugeHandle may_be_behind_gauge_;
    pubsub_itc_fw::CounterHandle leases_granted_counter_;
    pubsub_itc_fw::CounterHandle leases_refused_counter_;
    pubsub_itc_fw::CounterHandle leader_changes_counter_;
    pubsub_itc_fw::CounterHandle statement_writes_failed_counter_;

    void register_metrics();
    /// Sets the gauge of how many of the two other voters, the other arbiter and the witness, this arbiter is connected to.
    void report_other_voters_connected();

    pubsub_itc_fw::ConnectionID peer_active_connection() const;
    void adopt_role(ArbiterRole new_role);

    /// Whether @p pair_id is one of the pairs this arbiter votes in, from configuration.
    [[nodiscard]] bool votes_in(int32_t pair_id) const;

    /// The configured name of @p pair_id, as the Quill log prints it; "unknown" for a pair not configured.
    [[nodiscard]] std::string pair_name(int32_t pair_id) const;

    /// Changes this arbiter's role to follow what the lease rules have just decided.
    void act_on(pubsub_itc_fw::PairLeaseAgent::Change change);

    void handle_lease_request(const pubsub_itc_fw::ConnectionID& connection_id, const pubsub_itc_fw::EventMessage& message);
    void handle_lease_grant(const pubsub_itc_fw::EventMessage& message);
    void handle_lease_refusal(const pubsub_itc_fw::EventMessage& message);

    /// A component instance asks the arbiter pool for a lease.
    void handle_component_lease_request(const pubsub_itc_fw::ConnectionID& connection_id, const pubsub_itc_fw::EventMessage& message);

    // The leader of another pair says an instance of a pair this arbiter votes in may not lead, or may again: in the venue,
    // the leading sequencer about a matching engine it has judged to have stopped working. The arbiter judges nothing; it
    // records the statement and refuses that instance, active or passive alike, so that whichever arbiter is active holds
    // it (docs/availability/a_matching_engine_that_stops_working.md, section 4.2).
    void handle_statement_from_another_pair(const pubsub_itc_fw::EventMessage& message);
    // Drops each statement whose maker's pair has since granted a higher epoch: that leadership is over.
    void drop_statements_of_ended_leaderships();
    // Applies what the statement held for @p pair_id says to the voters, and logs a change.
    void apply_statement_from_another_pair(int32_t pair_id);
    struct StatementFromAnotherPairHeld {
        int32_t maker_pair_id{0};
        pubsub_itc_fw::HeldStatementFromAnotherPair statement;
    };
    // By the pair the statement is about.
    std::map<int32_t, StatementFromAnotherPairHeld> statements_from_another_pair_;

    /// Tells the peer arbiter the highest epoch granted in @p pair_id, and the newest statement held from its leader, so that
    /// neither is forgotten if the peer becomes active.
    void send_group_state_to_peer(const pubsub_itc_fw::ConnectionID& connection_id, int32_t pair_id);

    /// The statements held have changed: write them, now or once the write in progress has finished.
    void statements_changed();
    /// Starts a write of every statement held, unless one is in progress.
    void start_writing_statements();
    /// Reads the outcome of the write in progress, confirms the statements it put on disk, and starts another if one is owed.
    /// Called on each lease tick.
    void check_statement_writing();
    /// Whether @p statement, held for @p pair_id, is on disk.
    [[nodiscard]] bool statement_written(int32_t pair_id, const pubsub_itc_fw::LeaderStatement& statement) const;
    /// Tells the leader on @p connection_id that this arbiter holds @p statement for @p pair_id, which is on disk.
    void confirm_statement(const pubsub_itc_fw::ConnectionID& connection_id, int32_t pair_id, const pubsub_itc_fw::LeaderStatement& statement);

    /// Sends the other arbiter, on @p connection_id, the highest epoch granted and the newest statement held for every pair.
    void send_whole_state_to_peer(const pubsub_itc_fw::ConnectionID& connection_id);

    /// Sends a heartbeat on each connection to the other arbiter, preceded by the whole state on any connection that is owed it.
    void send_heartbeats_to_peer(std::chrono::steady_clock::time_point now);

    void handle_arbiter_heartbeat(const pubsub_itc_fw::EventMessage& message);

    /**
     * @brief Records the statement a component's leader carries on @p request, has it written to disk if it is new, and tells
     *        the leader this arbiter holds it once it is on disk: at once if it already is, otherwise on the lease tick after
     *        the write that puts it there.
     *
     * Done by the active and the passive arbiter alike, so that a statement the leader relies on survives a change of
     * active arbiter. Nothing is confirmed that is not on disk, or when this arbiter already holds a newer statement from
     * the pair. Nothing here waits for the disk (BUG-0142).
     *
     * @return Whether the statement this arbiter holds for the pair changed.
     */
    bool record_component_statement(const pubsub_itc_fw::ConnectionID& connection_id, const pubsub_itc_fw::LeaseRequestView& request);

    void handle_peer_pdu(const pubsub_itc_fw::ConnectionID& connection_id, const pubsub_itc_fw::EventMessage& message);
    void handle_arbiter_state_record(const pubsub_itc_fw::EventMessage& message);
};

} // namespaces

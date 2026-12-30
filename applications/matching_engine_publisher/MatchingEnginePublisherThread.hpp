#pragma once

// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>

#include <pubsub_itc_fw/ApplicationThread.hpp>
#include <pubsub_itc_fw/ConnectionID.hpp>
#include <pubsub_itc_fw/EventMessage.hpp>
#include <pubsub_itc_fw/GaugeHandle.hpp>
#include <pubsub_itc_fw/LastStateFile.hpp>
#include <pubsub_itc_fw/LastStateRecorder.hpp>
#include <pubsub_itc_fw/QuillLogger.hpp>
#include <pubsub_itc_fw/Reactor.hpp>
#include <pubsub_itc_fw/RequiredValue.hpp>
#include <pubsub_itc_fw/TestEventChannel.hpp>
#include <pubsub_itc_fw/TopicPublisher.hpp>
#include <pubsub_itc_fw/Wal.hpp>
#include <pubsub_itc_fw/WalCursor.hpp>
#include <pubsub_itc_fw/WalFollowerClient.hpp>

#include <pubsub_itc_fw/LeaseLinksInterface.hpp>
#include <pubsub_itc_fw/PairLeaseAgent.hpp>
#include <replication_messages.hpp>
#include <topics.hpp>
#include <topics_registry.hpp>
#include <venue_messages.hpp>

#include "EndOfDayStop.hpp"
#include "MatchingEnginePublisherConfiguration.hpp"
#include "RecorderBacklogAlarm.hpp"
#include "ReplayPace.hpp"
#include "ReplayStop.hpp"

namespace matching_engine_publisher {

/**
 * @brief ApplicationThread implementing the Matching Engine Publisher logic.
 *
 * MEP has two roles:
 *
 * Follower of the sequencers' WAL:
 *   Connects to both sequencers and asks each to be sent the records after the last it holds
 *   (WalFollowRequest, through the library's WalFollowerClient), since it cannot tell which leads. The
 *   leading sequencer sends it every record after that position, up to the last committed, and then each
 *   record as it is committed; the other declines, and says so if it later takes the lead, when the
 *   publisher asks it again. Each record that follows the last one held is appended to this publisher's
 *   own WAL, and the topic publishers are told. A record already held is dropped, and a record beyond the
 *   next is a gap, which makes the client ask again (docs/availability/following_the_wal.md, section 4.3).
 *
 * Topic publisher (inbound from topic subscribers):
 *   Listens on three ports -- one for the "orders" topic (NOS/OCR), one
 *   for "execution_reports" (ER), and one for "technical_events"
 *   (TechnicalEvent: the venue's phase, trading day, and halt). The reusable pubsub_itc_fw::TopicPublisher
 *   does the work per topic: it owns the subscribe handshake, socket-paced
 *   streaming straight from the WAL (batched TopicPages, one per writable),
 *   the optional control channel, and the slow-consumer policy. This thread
 *   is the TopicPublisherHost: it decodes inbound PDUs, routes them to the
 *   matching publisher, and performs the actual sends. All three publishers
 *   share this MEP's single WAL.
 *
 * HA:
 *   Same arbiter-mediated leader-follower state machine as the sequencer.
 *   Only the leader publishes: on loss of leadership every publisher is set
 *   non-leader (new TopicSubscribeRequests get TopicNotLeader) and all current
 *   subscribers are dropped so they rediscover the new leader.
 *
 *   A publisher that takes the lead accepts subscriptions only once it has
 *   caught up: it asks the leading sequencer again for every record after
 *   its last, and waits for that request to be answered in full. Its WAL
 *   then holds every record the other publisher can have published, so the
 *   newest record it names in TopicSubscribeAck is never older than one a
 *   subscriber has already been sent (docs/venue/drop_copy.md, section 4.3).
 *   Until then a subscriber is answered with TopicNotLeader, and its request
 *   is kept.
 */
class MatchingEnginePublisherThread : public pubsub_itc_fw::ApplicationThread, public pubsub_itc_fw::TopicPublisherHost {
  public:
    /// The scratch space each topic publisher has for decoding the sequencer's envelope around each record it sends.
    static constexpr size_t envelope_arena_bytes = 64UL * 1024UL;

    MatchingEnginePublisherThread(pubsub_itc_fw::ApplicationThread::ConstructorToken token, pubsub_itc_fw::QuillLogger& logger, pubsub_itc_fw::Reactor& reactor,
                                  const MatchingEnginePublisherConfiguration& config);

    // TopicPublisherHost -- each publisher decides what to send and to
    // whom; this thread performs the send/disconnect/pace on the reactor.
    void topic_send_subscribe_ack(pubsub_itc_fw::ConnectionID connection_id, const pubsub_itc_fw::TopicSubscribeAck& ack) override;
    void topic_send_page(pubsub_itc_fw::ConnectionID connection_id, int64_t seq_no, const pubsub_itc_fw::TopicPage& page) override;
    void topic_send_not_leader(pubsub_itc_fw::ConnectionID connection_id, const pubsub_itc_fw::TopicNotLeader& not_leader) override;
    void topic_send_lagged(pubsub_itc_fw::ConnectionID control_connection_id, const pubsub_itc_fw::TopicLagged& lagged) override;
    void topic_disconnect(pubsub_itc_fw::ConnectionID connection_id) override;
    void topic_request_writable_notification(pubsub_itc_fw::ConnectionID connection_id) override;
    void topic_truncate_wal(int64_t safe_seq_no) override;

  protected:
    void on_initial_event() override;
    void on_app_ready_event() override;
    void on_connection_established(pubsub_itc_fw::ConnectionID id) override;
    void on_connection_lost(const pubsub_itc_fw::ConnectionID& id, const std::string& reason) override;
    void on_connection_writable(pubsub_itc_fw::ConnectionID id) override;
    void on_framework_pdu_message(const pubsub_itc_fw::EventMessage& message) override;
    void on_timer_event(pubsub_itc_fw::TimerID id) override;
    void on_itc_message(const pubsub_itc_fw::EventMessage& message) override;

  private:
    // Refuses to start, by throwing ConfigurationException, when the WAL's first record belongs to a trading day other than
    // the one this instance was started for, or says none (docs/venue/start_and_end_of_day.md, section 5).
    void refuse_a_wal_of_another_day() const;
    const MatchingEnginePublisherConfiguration& config_;

    // Precomputed strings.
    const std::string follower_name_;
    const std::string orders_inbound_service_;
    const std::string execution_report_inbound_service_;
    const std::string technical_events_inbound_service_;
    const std::string peer_inbound_service_;

    // MEP's own WAL.
    pubsub_itc_fw::Wal wal_;

    // The connections to the two sequencers, whose WAL this publisher follows.
    pubsub_itc_fw::ConnectionID sequencer_connection_id_;
    pubsub_itc_fw::ConnectionID sequencer_secondary_connection_id_;

    // How the follower client's requests reach the sequencers.
    class PublisherFollowLinks : public pubsub_itc_fw::WalFollowerClientLinksInterface {
      public:
        explicit PublisherFollowLinks(MatchingEnginePublisherThread& owner) : owner_(owner) {}
        void send_follow_request(const pubsub_itc_fw::ConnectionID& to, const pubsub_itc_fw::WalFollowRequest& request) override;

      private:
        MatchingEnginePublisherThread& owner_;
    };
    PublisherFollowLinks follow_links_{*this};
    // Holds the last record this publisher's WAL holds, asks the sequencers for the rest, and checks what
    // they send. Constructed at the initial event, once the WAL has been opened and its last record is known.
    std::optional<pubsub_itc_fw::WalFollowerClient> follower_client_;
    /// The follower client, which exists from the initial event on.
    [[nodiscard]] pubsub_itc_fw::WalFollowerClient& follower_client() {
        return pubsub_itc_fw::required_value(follower_client_, "MatchingEnginePublisherThread: the follower client");
    }

    // HA state machine (same structure as the sequencer).
    pubsub_itc_fw_app::Role role_{pubsub_itc_fw_app::Role::unknown};
    int32_t epoch_{0};
    // This publisher leads, but does not accept subscriptions yet, because it has not caught up since it took the lead.
    bool accepts_subscriptions_once_caught_up_{false};

    // Timer ids, each created at the initial event; on_timer_event compares a timer's id against these to identify it.
    pubsub_itc_fw::TimerID wal_snapshot_timer_id_{};
    pubsub_itc_fw::TimerID lease_tick_timer_id_{};

    // End of day (docs/venue/start_and_end_of_day.md, section 4.4). The phase of each TechnicalEvent written to the copy
    // of the WAL is recorded in the last-state file; once the end-of-day end has been written, the publisher stays up for
    // the configured time, so that a subscriber reconnecting meanwhile still receives the end, and then stops.
    // Writes the last-state file on a thread of its own, whose Linux name this is; a name can hold at most 15 characters.
    static constexpr const char* last_state_thread_name = "mepLastState";
    pubsub_itc_fw::LastStateRecorder<pubsub_itc_fw_app::TradingPhase> last_state_{
        get_logger(), pubsub_itc_fw::LastStateFile(config_.last_state_file, config_.trading_day), last_state_thread_name};
    std::optional<pubsub_itc_fw_app::TradingPhase> last_phase_recorded_;
    pubsub_itc_fw::TimerID end_of_day_timer_id_{};
    int64_t end_of_day_seq_no_{0};
    // When to stop after the end-of-day end: once the time to stay up has passed and, in the leading publisher of an environment
    // that runs the order activity recorder, once the recorder has acknowledged the day's last execution report, or has not in
    // the time allowed (docs/pubsub/oar_external_stream.md, section 13.6).
    EndOfDayStop end_of_day_stop_{std::chrono::seconds(config_.stay_up_after_the_end_seconds),
                                  config_.recorder_backlog_enabled ? std::optional<std::chrono::milliseconds>(config_.recorder_end_of_day_wait) : std::nullopt};
    // Asks end_of_day_stop_ whether to stop now, and stops, reporting at Critical first if the day's external record is
    // incomplete. Called when the time to stay up passes, at each check of the recorder's backlog, and on each acknowledgement.
    void stop_if_the_day_is_done();
    // Set when the end-of-day end is written while this publisher leads. From then on it goes on leading until it stops, whatever
    // becomes of its lease, which cannot be renewed once the arbiters have stopped for the end of the day.
    bool keeps_the_lead_until_it_stops_{false};
    // Whether it has logged that its lease ran out after the end of the day; said once.
    bool said_the_lease_ran_out_after_the_end_{false};
    // Whether a recorder was subscribed to the execution_reports topic when the end-of-day end was written.
    bool recorder_subscribed_at_the_end_{false};
    // Whether a person was told at Critical that the day's external record is incomplete.
    enum class IncompleteDay : uint8_t { NotReported, Reported };
    // Sends the test event PublisherStoppedForTheEndOfDay, when a test asked for test events.
    void report_stopping_for_the_end_of_day_to_test(IncompleteDay incomplete_day, int64_t acknowledged_through, int64_t last_report);
    // Opens the copy of an archived WAL that a replay publishes again, reading every record, so that the day's last execution
    // report is known; refuses one with no records. Returns the last record's sequence number.
    int64_t open_the_day_to_replay();
    // In a replay, once the order activity recorder has subscribed and then stopped, stops this publisher, reporting at Critical
    // first if the recorder had not acknowledged the day's last execution report. Called at each check of the recorder's backlog.
    void stop_when_the_replay_is_done();
    // In a replay at a rate: checks the copy holds a day, opens the new WAL the records are written into, which must be empty, and
    // opens the copy for reading. The records are written once the recorder subscribes.
    int64_t open_the_day_to_replay_at_a_rate();
    // In a replay at a rate, starts writing the copy's records into the WAL, if that has not started yet.
    void start_writing_the_replay();
    // Writes the copy's records into the WAL, as many as the rate allows for the time since writing started, counting only
    // execution reports, and stops when the copy has no more.
    void write_the_replay_at_its_rate();
    // After a record is in the WAL: counts an execution report as written for the backlog, and wakes each topic, so that it
    // streams the record to any subscriber that has caught up.
    void publish_the_appended_record(int64_t seq_no, int16_t pdu_id);
    // In a replay at a rate: the copy, read in order, and how far writing it has gone.
    pubsub_itc_fw::WalCursor replay_source_;
    // Created at the initial event when there is a replay to write, and running while it is written.
    std::optional<pubsub_itc_fw::TimerID> replay_writing_timer_id_;
    std::optional<ReplayPace> replay_pace_;
    int64_t replay_reports_written_{0};
    bool replay_writing_finished_{false};
    // In a replay, when to stop: once the recorder has subscribed and then stopped.
    ReplayStop replay_stop_;
    // Records the phase of the TechnicalEvent at @p seq_no, just written to the copy of the WAL, and on the end-of-day end
    // starts the wait before stopping.
    void note_technical_event(int64_t seq_no, const uint8_t* bytes, size_t size);

    // How the lease rules reach the other two voters in deciding which publisher leads: the peer
    // publisher, and the arbiter pool on both arbiter connections.
    class PublisherLeaseLinks : public pubsub_itc_fw::LeaseLinksInterface {
      public:
        explicit PublisherLeaseLinks(MatchingEnginePublisherThread& owner) : owner_(owner) {}
        void send_request_to_peer(const pubsub_itc_fw::LeaseRequest& request) override;
        void send_request_to_third_voter(const pubsub_itc_fw::LeaseRequest& request) override;
        void send_grant(const pubsub_itc_fw::ConnectionID& connection_id, const pubsub_itc_fw::LeaseGrant& grant) override;
        void send_refusal(const pubsub_itc_fw::ConnectionID& connection_id, const pubsub_itc_fw::LeaseRefusal& refusal) override;

      private:
        MatchingEnginePublisherThread& owner_;
    };
    PublisherLeaseLinks lease_links_{*this};

    // Decides whether this publisher leads: it does only while a majority of three voters -- itself,
    // its peer and the arbiter pool -- has granted it a lease that has not run out. Constructed at the
    // initial event when high availability is on. See pubsub_itc_fw/PairLeaseAgent.hpp.
    std::optional<pubsub_itc_fw::PairLeaseAgent> lease_agent_;

    pubsub_itc_fw::ConnectionID peer_connection_id_;
    pubsub_itc_fw::ConnectionID peer_inbound_connection_id_;
    pubsub_itc_fw::ConnectionID arbiter_primary_connection_id_;
    pubsub_itc_fw::ConnectionID arbiter_secondary_connection_id_;

    // Reusable publisher per topic, all streaming from this MEP's shared WAL.
    pubsub_itc_fw::TopicPublisher orders_publisher_;
    pubsub_itc_fw::TopicPublisher execution_report_publisher_;
    pubsub_itc_fw::TopicPublisher technical_events_publisher_;

    // HA helpers (same state machine as the sequencer)
    pubsub_itc_fw::ConnectionID peer_active_connection() const;
    void adopt_role(pubsub_itc_fw_app::Role new_role);
    /// Accepts subscriptions, if this publisher leads and was waiting until it had caught up.
    void accept_subscriptions_if_waiting();
    /// Tells a test, if one is listening, that this publisher's role has changed from @p old_role.
    void report_role_to_test(pubsub_itc_fw_app::Role old_role);
    /// Changes this publisher's role to follow what the lease rules have just decided.
    void act_on(pubsub_itc_fw::PairLeaseAgent::Change change);
    void handle_peer_pdu(const pubsub_itc_fw::ConnectionID& connection_id, const pubsub_itc_fw::EventMessage& message);
    void handle_lease_request(const pubsub_itc_fw::ConnectionID& connection_id, const pubsub_itc_fw::EventMessage& message);
    void handle_lease_grant(const pubsub_itc_fw::EventMessage& message);
    void handle_lease_refusal(const pubsub_itc_fw::EventMessage& message);

    void handle_follow_started(const pubsub_itc_fw::ConnectionID& connection_id, const pubsub_itc_fw::EventMessage& message);
    void handle_follow_caught_up(const pubsub_itc_fw::ConnectionID& connection_id, const pubsub_itc_fw::EventMessage& message);
    void handle_leader_changed(const pubsub_itc_fw::ConnectionID& connection_id, const pubsub_itc_fw::EventMessage& message);
    // The leading sequencer asks how far this publisher's copy of the WAL goes (WalHeldRequest), so that it writes the
    // end-of-day end only once the copy is complete; answered on the same connection with the last record held.
    void handle_held_request(const pubsub_itc_fw::ConnectionID& connection_id, const pubsub_itc_fw::EventMessage& message);
    void handle_wal_record_from_sequencer(const pubsub_itc_fw::ConnectionID& connection_id, const pubsub_itc_fw::EventMessage& message);

    // How far behind the order activity recorder is (docs/pubsub/oar_external_stream.md, section 13.2). The recorder
    // acknowledges each execution report once the external messaging system holds the event made from it. Once a second the
    // leading publisher works out how long the oldest execution report not yet acknowledged has been waiting. When that is
    // longer than [recorder_backlog] alarm_after it logs at Critical, once, and when the recorder has caught up it logs at
    // Info. Trading is not affected. Present only when [recorder_backlog] enabled is true, which it is in an environment that
    // runs the recorder.
    std::optional<RecorderBacklogAlarm> recorder_backlog_;
    /// The recorder backlog alarm, which exists when [recorder_backlog] enabled is true.
    [[nodiscard]] RecorderBacklogAlarm& recorder_backlog() {
        return pubsub_itc_fw::required_value(recorder_backlog_, "MatchingEnginePublisherThread: the recorder backlog alarm");
    }
    // The publisher's view of how far the order activity recorder is behind, set at each check of the backlog
    // (docs/pubsub/oar_external_stream.md, section 13.3). Each records nothing when metrics are off.
    pubsub_itc_fw::GaugeHandle recorder_records_behind_gauge_;
    pubsub_itc_fw::GaugeHandle recorder_oldest_waiting_age_gauge_;
    pubsub_itc_fw::GaugeHandle recorder_backlog_alarm_after_gauge_;
    pubsub_itc_fw::GaugeHandle recorder_backlog_alarm_raised_gauge_;
    pubsub_itc_fw::TimerID recorder_backlog_timer_id_{};
    // Asks recorder_backlog_ whether there is anything to tell a person, and tells them.
    void check_recorder_backlog();
    void register_recorder_backlog_metrics();
    // Sends the test event that says what a person has just been told about the recorder's backlog, when a test started this
    // publisher: that the recorder is behind, if the alarm is now raised, or otherwise that it has caught up or that this
    // publisher no longer reports on it.
    void report_recorder_backlog_to_test();

    // How test events are sent, when a test started this publisher with a [test_events] section
    // (docs/availability/test_events.md).
    class PublisherTestEventLinks : public pubsub_itc_fw::TestEventLinksInterface {
      public:
        explicit PublisherTestEventLinks(MatchingEnginePublisherThread& owner) : owner_(owner) {}
        void send_test_event(const pubsub_itc_fw::ConnectionID& connection, int16_t pdu_id, const uint8_t* bytes, size_t size) override;

      private:
        MatchingEnginePublisherThread& owner_;
    };
    PublisherTestEventLinks test_event_links_{*this};
    std::optional<pubsub_itc_fw::TestEventChannel> test_events_;

    // Topic publisher helpers -- decode + route to the owning publisher
    void handle_topic_subscribe_request(const pubsub_itc_fw::ConnectionID& connection_id, const pubsub_itc_fw::EventMessage& message);
    void handle_topic_ack(const pubsub_itc_fw::ConnectionID& connection_id, const pubsub_itc_fw::EventMessage& message);
    void set_publisher_role(pubsub_itc_fw_app::Role role);
};

} // namespaces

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
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include <pubsub_itc_fw/ApplicationThread.hpp>
#include <pubsub_itc_fw/BackgroundPromiseRecorder.hpp>
#include <pubsub_itc_fw/ConnectionID.hpp>
#include <pubsub_itc_fw/CounterHandle.hpp>
#include <pubsub_itc_fw/EventMessage.hpp>
#include <pubsub_itc_fw/FixedCapacityRingBuffer.hpp>
#include <pubsub_itc_fw/GaugeHandle.hpp>
#include <pubsub_itc_fw/HistogramHandle.hpp>
#include <pubsub_itc_fw/InstancesBarredFromLeading.hpp>
#include <pubsub_itc_fw/LastStateFile.hpp>
#include <pubsub_itc_fw/LastStateRecorder.hpp>
#include <pubsub_itc_fw/LeasePromiseStore.hpp>
#include <pubsub_itc_fw/QuillLogger.hpp>
#include <pubsub_itc_fw/Reactor.hpp>

#include <fix_orders.hpp>
#include <replication_messages.hpp>
#include <sequencer_test_events.hpp>
#include <venue_messages.hpp>

#include <pubsub_itc_fw/ReplicatedWal.hpp>
#include <pubsub_itc_fw/RequiredValue.hpp>
#include <pubsub_itc_fw/TestEventChannel.hpp>
#include <pubsub_itc_fw/Wal.hpp>
#include <pubsub_itc_fw/WalFollowerService.hpp>
#include <pubsub_itc_fw/WalFollowing.hpp>
#include <pubsub_itc_fw/WalHandedOverFollowers.hpp>

#include "CommandChecks.hpp"
#include "EngineOrderRouting.hpp"
#include "EnginePresence.hpp"
#include "EngineRecordFromWal.hpp"
#include "EngineReportPosition.hpp"
#include "FirmShares.hpp"
#include "GatewayIds.hpp"
#include "GatewayOutageRule.hpp"
#include "HaltAndVoidRequests.hpp"
#include "KeptReports.hpp"
#include "MemberSessions.hpp"
#include "OrderRelease.hpp"
#include "ReportAnsweringCommand.hpp"
#include "ReportForwarding.hpp"
#include "ReportsFromEngines.hpp"
#include "ReportsHeldForUnknownSessions.hpp"
#include "SeqNumRanges.hpp"
#include "SequencerCommandIdentity.hpp"
#include "SequencerConfiguration.hpp"
#include "ServingWalFollowers.hpp"
#include "SessionIdentity.hpp"
#include "StalledEngineRule.hpp"
#include "TradingHaltState.hpp"
#include "TradingPhaseRequests.hpp"
#include "VenueStateFromTheWal.hpp"
#include "VoidFromWal.hpp"
#include "VoidedCommandList.hpp"
#include "WalDiskRoom.hpp"
#include <pubsub_itc_fw/LeaseLinksInterface.hpp>
#include <pubsub_itc_fw/WalPosition.hpp>

namespace sequencer {

/**
 * @brief ApplicationThread subclass implementing the sequencer business logic.
 *
 * The sequencer is the sole writer to the matching engine's input stream. It
 * imposes a total order on all inbound order PDUs by stamping a monotonically
 * increasing sequence number and wrapping each PDU in a SequencedMessage
 * envelope before forwarding to the ME.
 *
 * Only the leader forwards to the ME. The follower receives PDUs from the
 * gateway (staying in sync) but does not forward. On promotion the follower
 * begins forwarding from the next sequence number with no gaps.
 *
 * The sequencer is the sole chokepoint for all traffic in both directions.
 * Order PDUs from gateways are sequenced and forwarded to the ME. ER PDUs
 * from the ME are forwarded back to the originating gateway. This matches
 * the Aeron cluster ingress/egress pattern exactly.
 *
 * Threading: ThreadID 1.
 */
class SequencerThread : public pubsub_itc_fw::ApplicationThread {
  public:
    /**
     * @param[in] token    Constructor token to force use of factory.
     * @param[in] logger   Logger. Must outlive this object.
     * @param[in] reactor  Owning Reactor. Must outlive this object.
     * @param[in] config   Sequencer configuration.
     * @param[in] wal_positions The positions this thread publishes for the WAL's reading thread. Must
     *                          outlive this object.
     */
    SequencerThread(pubsub_itc_fw::ApplicationThread::ConstructorToken token, pubsub_itc_fw::QuillLogger& logger, pubsub_itc_fw::Reactor& reactor,
                    const SequencerConfiguration& config, pubsub_itc_fw::WalFollowingPositions& wal_positions);

    /// The thread that reads the WAL for its followers (docs/availability/following_the_wal.md).
    static constexpr pubsub_itc_fw::ThreadID wal_reading_thread_id{2};
    /// The reading thread's converter for the follower sequencer: each record as a ReplicatedRecord.
    static constexpr int peer_converter = 0;
    /// The reading thread's converter for a matching engine: each order and cancel as the WalRecord
    /// engine_record_from_wal builds, and nothing else.
    static constexpr int engine_converter = 1;
    /// The reading thread's converter for a matching engine publisher: every record, as the WalRecord envelope
    /// the WAL holds (publisher_record_from_wal).
    static constexpr int publisher_converter = 2;

  protected:
    void on_initial_event() override;
    void on_app_ready_event() override;
    void on_connection_established(pubsub_itc_fw::ConnectionID id) override;
    void on_connection_lost(const pubsub_itc_fw::ConnectionID& id, const std::string& reason) override;
    void on_framework_pdu_message(const pubsub_itc_fw::EventMessage& message) override;
    // The bytes of the listener for operators, which is TLS: each whole OperatorHaltRequest is dealt with as it arrives.
    void on_raw_socket_message(const pubsub_itc_fw::EventMessage& message) override;
    void on_timer_event(pubsub_itc_fw::TimerID id) override;
    void on_itc_message(const pubsub_itc_fw::EventMessage& message) override;
    bool prioritise_data_over_timers() const override {
        return true;
    }

  private:
    /// Logs how much memory this instance will lock, for the record of command identifiers, against its limit on locked
    /// memory, and refuses to start at Critical, by throwing, if the limit is too low.
    void check_limit_on_locked_memory();
    // Reads each firm's share and each comp id's firm, and refuses to start if the file cannot be read or the shares do not
    // fit the record of command identifiers (docs/availability/the_record_of_commands_never_stops_trading.md, section 5).
    void load_firm_shares();
    // Logs, and reports by test event, a firm reaching three quarters, nine tenths or all of its share.
    void report_firm_share(const FirmShares::Noted& firm);
    // After a record this instance wrote as leader: logs, and reports by test event, the record of command identifiers
    // reaching three quarters and nine tenths of its entries, and marks the halt due when the room left falls to the
    // open-order capacity (docs/availability/the_record_of_commands_never_stops_trading.md, section 6).
    void check_command_record();
    // Whether the record of command identifiers has room left only for a cancel of every order that can be resting.
    [[nodiscard]] bool command_record_nearly_full() const;

    // Whether @p report, the matching engine's answer to the command numbered @p command_seq_no from @p session, refuses a
    // cancel and leaves its order able to be sent another (docs/availability/another_cancel_after_a_refusal.md).
    [[nodiscard]] bool order_takes_another_cancel_after(const pubsub_itc_fw_app::ExecutionReportView& report, int64_t command_seq_no,
                                                        const fix_common::SessionIdentity& session);
    // Writes the halt check_command_record() marked due: after the member's command that made it due is held for the
    // matching engine, or on the timer that checks the WAL, never from within the write of another record.
    void write_command_record_halt();

    const SequencerConfiguration& config_;

    // Precomputed inbound service name strings derived from config ports.
    // Used in on_framework_pdu_message to classify inbound PDUs without
    // constructing strings on every call.
    const std::string order_inbound_service_;
    const std::string execution_report_inbound_service_;
    const std::string wal_subscriber_inbound_service_;

    // How ReportForwarding sends reports, reaches the member sessions, and tells the test.
    class ReportLinks : public ReportForwardingLinksInterface {
      public:
        explicit ReportLinks(SequencerThread& owner) : owner_(owner) {}
        void send_report(const pubsub_itc_fw::ConnectionID& connection, int64_t execution_report_seq_no, const pubsub_itc_fw_app::WalRecord& envelope) override;
        void send_encoded_report(const pubsub_itc_fw::ConnectionID& connection, int64_t execution_report_seq_no, const uint8_t* bytes, size_t size) override;
        void acknowledgement_sent(const pubsub_itc_fw_app::WalRecord& envelope) override;
        [[nodiscard]] bool leading() const override;
        [[nodiscard]] bool expects_no_session_for(std::string_view comp_id) const override;
        [[nodiscard]] bool session_has_ended(const fix_common::SessionIdentity& identity) const override;
        [[nodiscard]] const fix_common::SessionDestination* destination(const fix_common::SessionIdentity& identity) const override;
        void report_forwarded(const fix_common::SessionIdentity& identity) override;
        void command_answered(const fix_common::SessionIdentity& identity, std::string_view cl_ord_id) override;
        void report_dropped_unbound(const fix_common::SessionIdentity& identity, int64_t execution_report_seq_no) override;
        void reports_held(const fix_common::SessionIdentity& identity, int32_t gateways_not_announced) override;
        void held_reports_released(std::string_view comp_id, int16_t protocol, int64_t sent, int64_t dropped) override;
        void report_dropped_gateway_not_connected(int16_t protocol, int16_t instance, int64_t execution_report_seq_no) override;
        void reports_held_for_gateway(int16_t protocol, int16_t instance, int64_t execution_report_seq_no) override;
        void reports_sent_to_gateway(int16_t protocol, int16_t instance, int64_t sent, int64_t dropped) override;
        void held_reports_dropped(int64_t total) override;
        void release_report_chunk(pubsub_itc_fw::SlabHandle slab, const uint8_t* chunk) override;

      private:
        SequencerThread& owner_;
    };
    ReportLinks report_links_{*this};
    // The configured gateway instances, as protocol and instance.
    static std::vector<std::pair<int16_t, int16_t>> configured_gateways(const SequencerConfiguration& config);
    // Getting each report from the matching engine to its member's gateway: the reports waiting for their record to be
    // committed, held for unannounced sessions, or held for gateways with no connection for reports, the gateway
    // connections, and how far reports have been forwarded (section 6.11 of
    // docs/venue/dividing_the_sequencer_and_matching_engine.md).
    ReportForwarding reports_{configured_gateways(config_), report_links_, get_logger()};
    // The count of reports held for unannounced sessions that were dropped to make room, which ReportForwarding keeps.
    pubsub_itc_fw::GaugeHandle held_reports_dropped_gauge_;

    // Which of this sequencer's order connections to the matching engines carries orders: the one to
    // the instance that leads, as the engines' announcements and requests to catch up establish. It
    // keeps the order connection to each instance while that connection is open, so a request to
    // catch up from either engine is always recognised (BUG-0108). See EngineOrderRouting.hpp.
    EngineOrderRouting engine_routing_;

    // How often the absence of a matching engine is checked (EnginePresence::check_absence).
    static constexpr std::chrono::seconds engine_absence_check_interval{1};

    // ConnectionIDs of the outbound peer and arbiter connections.
    pubsub_itc_fw::ConnectionID peer_connection_id_;
    pubsub_itc_fw::ConnectionID peer_inbound_connection_id_; // inbound: peer connected to us
    pubsub_itc_fw::ConnectionID arbiter_primary_connection_id_;
    pubsub_itc_fw::ConnectionID arbiter_secondary_connection_id_;

    // How long committing one record to the log takes. On the order path, which is why it is
    // worth measuring: a commit that blocks is a sequencer that has stopped sequencing, and until
    // this existed the only sign of it was the reactor's stall watchdog saying a callback had not
    // finished -- a log line, correlated by hand.
    pubsub_itc_fw::HistogramHandle wal_append_histogram_;
    pubsub_itc_fw::GaugeHandle wal_segments_filled_inline_gauge_;

    // Four points on the order's journey, each recording how much of the round trip had
    // already elapsed when it got here. The sequencer contributes four of the family's
    // checkpoints because the order passes through it twice: once outbound to the matching
    // engine and once more as the report coming back.
    //
    // The pairs are what the numbers are for. order_in against order_out is what this
    // component costs an order, which includes the write-ahead log commit; er_in against
    // er_out is what it costs the report. order_out against the matching engine's order_in
    // is the hop between the two processes, which nothing else measures at all.
    //
    // See OrderPathMetrics.hpp for why they share one metric name and differ only by scope.
    pubsub_itc_fw::HistogramHandle order_in_elapsed_histogram_;
    pubsub_itc_fw::HistogramHandle order_out_elapsed_histogram_;
    pubsub_itc_fw::HistogramHandle execution_report_in_elapsed_histogram_;
    pubsub_itc_fw::HistogramHandle execution_report_out_elapsed_histogram_;

    // How a record is sent to a matching engine publisher, or to a matching engine that follows the WAL, once it has been
    // caught up and handed over (ServingWalFollowers).
    class SequencerPublisherLinks : public pubsub_itc_fw::WalHandedOverFollowersLinksInterface {
      public:
        explicit SequencerPublisherLinks(SequencerThread& owner) : owner_(owner) {}
        void send_record(const pubsub_itc_fw::ConnectionID& follower, int16_t pdu_id, int64_t seq_no, const uint8_t* bytes, size_t size) override;

      private:
        SequencerThread& owner_;
    };
    SequencerPublisherLinks publisher_links_{*this};

    // The test events this thread sends, when a test started this instance (docs/availability/test_events.md).
    class SequencerTestEventLinks : public pubsub_itc_fw::TestEventLinksInterface {
      public:
        explicit SequencerTestEventLinks(SequencerThread& owner) : owner_(owner) {}
        void send_test_event(const pubsub_itc_fw::ConnectionID& connection, int16_t pdu_id, const uint8_t* bytes, size_t size) override;

      private:
        SequencerThread& owner_;
    };
    SequencerTestEventLinks test_event_links_{*this};
    std::optional<pubsub_itc_fw::TestEventChannel> test_events_;

    // Sends one of the sequencer's own test events (sequencer_test_events.dsl), if a test started this instance.
    template <typename Message> void report(const Message& message) {
        if (test_events_.has_value()) {
            test_events_->send_event(Message::message_pdu_id, message);
        }
    }

    // This instance's role, as the replicated WAL last said it changed.
    pubsub_itc_fw_app::Role role_{pubsub_itc_fw_app::Role::unknown};
    // The epoch role_ is held under, for the role this instance announces to the matching engines.
    int32_t role_epoch_{0};
    // The connections on which the matching engines send this instance their reports. This instance announces its role
    // on each, so that an engine knows which of its connections for reports goes to the leading sequencer and paces its
    // reports by that one (docs/availability/pacing_the_engines_reports.md, BUG-0234).
    std::vector<pubsub_itc_fw::ConnectionID> report_connections_;
    // Sends this instance's role and epoch on @p connection, a connection from a matching engine for reports.
    void announce_role_to_engine(const pubsub_itc_fw::ConnectionID& connection);

    // How many of a connection's reports may wait in this thread's queue, read but not yet taken. The leader pauses its
    // reading of the engines' reports while the room for reports waiting for a commit has no more than this many places
    // left for each connection for reports, so that every report already read has a place
    // (docs/venue/sequencer_order_path_without_the_heap.md, section 3).
    static constexpr int64_t report_messages_waiting_limit = 1024;
    // Whether reading the engines' connections for reports is paused for want of room for waiting reports.
    bool report_reading_paused_{false};
    // Pauses or resumes reading the engines' connections for reports, as the room for waiting reports and the role need.
    // Called whenever either changes.
    void update_report_reading();

    // How the lease rules reach the other two voters in deciding which sequencer leads: the peer
    // sequencer, and the arbiter pool on both arbiter connections.
    class SequencerLeaseLinks : public pubsub_itc_fw::LeaseLinksInterface {
      public:
        explicit SequencerLeaseLinks(SequencerThread& owner) : owner_(owner) {}
        void send_request_to_peer(const pubsub_itc_fw::LeaseRequest& request) override;
        void send_request_to_third_voter(const pubsub_itc_fw::LeaseRequest& request) override;
        void send_grant(const pubsub_itc_fw::ConnectionID& connection_id, const pubsub_itc_fw::LeaseGrant& grant) override;
        void send_refusal(const pubsub_itc_fw::ConnectionID& connection_id, const pubsub_itc_fw::LeaseRefusal& refusal) override;

      private:
        SequencerThread& owner_;
    };
    SequencerLeaseLinks lease_links_{*this};

    // How the replicated WAL sends to the peer sequencer: on whichever peer connection is open.
    class SequencerReplicationLinks : public pubsub_itc_fw::ReplicationLinksInterface {
      public:
        explicit SequencerReplicationLinks(SequencerThread& owner) : owner_(owner) {}
        [[nodiscard]] bool peer_connected() const override;
        void send_record_to_peer(const pubsub_itc_fw::ReplicatedRecord& record) override;
        void send_ack_to_peer(const pubsub_itc_fw::ConnectionID& on, const pubsub_itc_fw::WalAck& ack) override;
        void send_position_request_to_peer(const pubsub_itc_fw::LogPositionRequest& request) override;
        void send_position_reply_to_peer(const pubsub_itc_fw::LogPositionReply& reply) override;

      private:
        SequencerThread& owner_;
    };
    SequencerReplicationLinks replication_links_{*this};

    // What the replicated WAL tells this sequencer.
    class SequencerReplicatedWalEvents : public pubsub_itc_fw::ReplicatedWalEventsInterface {
      public:
        explicit SequencerReplicatedWalEvents(SequencerThread& owner) : owner_(owner) {}
        void role_changed(pubsub_itc_fw::ReplicaRole from, pubsub_itc_fw::ReplicaRole to, int32_t epoch) override;
        void committed_through(int64_t seq_no) override;
        void written_as_follower(int64_t seq_no, const pubsub_itc_fw::WalEntryContents& entry) override;
        void discarded_after(int64_t seq_no) override;
        void granted_lease_to_peer(std::chrono::steady_clock::time_point at) override;
        void read_at_open(int64_t seq_no, const pubsub_itc_fw::WalEntryContents& entry) override;
        void checking_for_commands_already_held(int64_t last_seq_no) override;
        void identifiers_not_held_in_memory(int error, size_t bytes) override;

      private:
        SequencerThread& owner_;
    };
    SequencerReplicatedWalEvents replicated_wal_events_{*this};

    // How the replicated WAL reads a command's identity from a record, so that it keeps a record of the commands it
    // holds (docs/availability/one_check_against_sequencing_twice.md). Declared before the WAL, which uses it.
    SequencerCommandIdentity command_identity_;

    // The writer is started before the Reactor pins this thread, so it inherits the background-core mask.
    // The WAL is declared after these members and is therefore destroyed before the writer and its store.
    std::optional<pubsub_itc_fw::LeasePromiseStore> lease_promise_store_;
    std::optional<pubsub_itc_fw::BackgroundPromiseRecorder> background_promise_recorder_;

    // The sequencer's write-ahead log, kept on both instances of the pair, and the deciding of which
    // instance leads: the library's replicated WAL (docs/availability/replicated_wal_in_the_library.md).
    // Constructed at the initial event.
    std::optional<pubsub_itc_fw::ReplicatedWal> replicated_wal_;
    /// The replicated WAL, which exists from the initial event on.
    [[nodiscard]] pubsub_itc_fw::ReplicatedWal& replicated_wal() {
        return pubsub_itc_fw::required_value(replicated_wal_, "SequencerThread: the replicated WAL");
    }
    /// The same as the version above, for a thread that may not be changed.
    [[nodiscard]] const pubsub_itc_fw::ReplicatedWal& replicated_wal() const {
        return pubsub_itc_fw::required_value(replicated_wal_, "SequencerThread: the replicated WAL");
    }

    // The component's background cores, from the CPU layout, for the helper threads this thread starts;
    // empty when no layout was read.
    std::vector<pubsub_itc_fw::CpuId> background_cores_;
    // Publishes the last order released (released_through) as the limit a matching engine is served up to.
    void publish_released_position();

    // The number of a record in the WAL the reading thread could not read, which stops a follower being caught up past it,
    // while it stands; 0 when there is none (ServingWalFollowers).
    pubsub_itc_fw::GaugeHandle damaged_record_gauge_;
    pubsub_itc_fw::WalFollowingPositions& wal_positions_;

    class ServingLinks : public ServingWalFollowersLinksInterface {
      public:
        explicit ServingLinks(SequencerThread& owner) : owner_(owner) {}
        void send_to_reading_thread(std::unique_ptr<pubsub_itc_fw::WalReadingCommand> command) override;
        void send_declined(const pubsub_itc_fw::ConnectionID& to, const pubsub_itc_fw::WalFollowDeclined& declined) override;
        void send_caught_up(const pubsub_itc_fw::ConnectionID& to, const pubsub_itc_fw::WalFollowCaughtUp& caught_up) override;
        void send_leader_changed(const pubsub_itc_fw::ConnectionID& to, const pubsub_itc_fw::WalLeaderChanged& changed) override;
        [[nodiscard]] pubsub_itc_fw::ConnectionID peer_connection() const override;
        [[nodiscard]] bool is_publisher_connection(const pubsub_itc_fw::ConnectionID& connection) const override;
        [[nodiscard]] int64_t first_seq_no_held() const override;
        void publish_released_position() override;
        void pause_for_hand_over() override;
        void end_pause_for_hand_over() override;
        void peer_caught_up(int64_t through) override;
        void peer_catch_up_stopped() override;
        void engine_catch_up_progress(const pubsub_itc_fw::ConnectionID& connection, int64_t sent_through) override;
        void engine_catch_up_ended(const pubsub_itc_fw::ConnectionID& connection) override;
        void engine_handed_over(const pubsub_itc_fw::ConnectionID& connection, int64_t through, int64_t records_sent, bool answers_catch_up_request) override;
        void engine_caught_up_to_lead(const pubsub_itc_fw::ConnectionID& connection) override;
        void set_damaged_record_gauge(int64_t seq_no) override;
        void record_cannot_be_served(int64_t seq_no, bool said_as_error) override;
        void request_answered(const pubsub_itc_fw::ConnectionID& connection, uint64_t answer_id, int64_t records_sent, int64_t last_seq_no) override;

      private:
        SequencerThread& owner_;
    };
    ServingLinks serving_links_{*this};
    // What this instance does for those that follow its WAL: the follower sequencer's catch-up, the publishers, and the
    // matching engines being caught up or following the WAL (section 6.15 of
    // docs/venue/dividing_the_sequencer_and_matching_engine.md).
    ServingWalFollowers serving_{ServingWalFollowers::Converters{peer_converter, engine_converter, publisher_converter}, serving_links_, get_logger()};

    // The epoch the sequencer stamps on what it sends: the replicated WAL's, or 1 before it is made.
    [[nodiscard]] int32_t current_epoch() const {
        return replicated_wal_.has_value() ? replicated_wal_->epoch() : 1;
    }

    // Timer ids (default-constructed = not scheduled); on_timer_event compares
    // a fired timer's id against these to identify it.
    pubsub_itc_fw::TimerID wal_check_timer_id_{};
    pubsub_itc_fw::TimerID lease_tick_timer_id_{};
    pubsub_itc_fw::TimerID acknowledgement_watch_timer_id_{};
    pubsub_itc_fw::TimerID engine_absence_timer_id_{};

    // A gateway instance has announced its sessions on its present link to this instance (SessionsAnnounced): given to
    // ReportForwarding.
    void handle_sessions_announced(const pubsub_itc_fw::ConnectionID& connection_id, const pubsub_itc_fw::EventMessage& message);

    // Whether the disk holding this instance's WAL has room for the rest of the trading day, judged on the WAL check timer
    // and logged when the answer changes (WalDiskRoom; docs/bug_list.md, BUG-0048).
    WalDiskRoom wal_disk_room_;
    void check_wal_disk_room(const pubsub_itc_fw::Wal& wal);
    // The same figures on the metrics port, so that they can be seen before the disk is short.
    pubsub_itc_fw::GaugeHandle wal_bytes_gauge_;
    pubsub_itc_fw::GaugeHandle wal_disk_free_bytes_gauge_;
    pubsub_itc_fw::GaugeHandle wal_disk_needed_bytes_gauge_;
    // Once, at start-up: whether the disk holding the WAL has room for the busiest day configured. Logs either way, at
    // Warning when it is short, and the sequencer starts regardless (docs/bug_list.md, BUG-0048).
    void check_wal_disk_room_at_start_up(const pubsub_itc_fw::Wal& wal);

    // Reusable scratch buffer for encoding the WalRecord envelope before appending it
    // to the WAL (append_envelope_to_wal). Grown to the largest envelope seen and
    // reused -- no fixed cap that could silently fail to persist, no per-record alloc.
    std::vector<uint8_t> wal_encode_buffer_;

    // Leader-follower helpers.
    pubsub_itc_fw::ConnectionID peer_active_connection() const;
    /// Does what this sequencer must on a change of role, after the replicated WAL has done its part.
    void on_role_changed(pubsub_itc_fw_app::Role new_role, int32_t epoch);
    void handle_peer_pdu(const pubsub_itc_fw::ConnectionID& connection_id, const pubsub_itc_fw::EventMessage& message);

    // WalRecord doubles as the pipeline envelope (Option B): the WAL, the follower's copy of it and the
    // external-subscriber stream all carry the stamped WalRecord, so leader and follower WALs stay
    // byte-identical and every reader decodes envelope-then-payload. See docs/fix/pdu_generation.md.
    //
    // Writes a record through the replicated WAL, which numbers it, sends it to the follower and
    // commits it. The envelope must already carry the number the replicated WAL gives next.
    void append_envelope_to_wal(const pubsub_itc_fw_app::WalRecord& envelope);

    // How OrderRelease reads the WAL's positions, sends orders, and pauses reading from the gateways.
    class OrderLinks : public OrderReleaseLinksInterface {
      public:
        explicit OrderLinks(SequencerThread& owner) : owner_(owner) {}
        [[nodiscard]] int64_t committed_through() const override;
        [[nodiscard]] int64_t last_seq_no() const override;
        [[nodiscard]] bool waits_for_confirmation() const override;
        [[nodiscard]] bool waits_for_follower() const override;
        [[nodiscard]] bool leading() const override;
        [[nodiscard]] bool an_engine_takes_orders() const override;
        [[nodiscard]] pubsub_itc_fw::ConnectionID leading_engine_connection() const override;
        void send_to_leading_engine(const HeldOrder& held) override;
        void send_orders_that_waited_in_the_wal(int64_t first) override;
        void release_through(int64_t committed_through) override;
        void send_engine_orders_after(int64_t after) override;
        void release_message(pubsub_itc_fw::SlabHandle slab_id, const uint8_t* buffer) override;
        void pause_reading(const pubsub_itc_fw::ConnectionID& connection) override;
        void resume_reading(const pubsub_itc_fw::ConnectionID& connection) override;
        void released_position_moved(int64_t released_through) override;
        void ask_engine_position(const pubsub_itc_fw::ConnectionID& connection, int64_t request_id) override;
        void held_orders_full(int64_t first_seq_no) override;

      private:
        SequencerThread& owner_;
    };
    OrderLinks order_links_{*this};

    // The file of this instance's last trading state, written as each phase is noted (docs/venue/start_and_end_of_day.md,
    // section 4.2, decision 5).
    // Writes the last-state file on a thread of its own, whose Linux name this is; a name can hold at most 15 characters.
    static constexpr const char* last_state_thread_name = "seqLastState";
    pubsub_itc_fw::LastStateRecorder<pubsub_itc_fw_app::TradingPhase> last_state_{
        get_logger(), pubsub_itc_fw::LastStateFile(config_.last_state_file, config_.trading_day), last_state_thread_name};
    // After a record has been noted in the venue's state: records a change of phase in the last-state file, and, for the
    // end-of-day end held as a follower, stops this instance for the end of day. A leader stops
    // once its follower holds the end (TradingPhaseRequests).
    void after_noting(const VenueStateFromTheWal::Noted& noted, VenueStateFromTheWal::How how, int64_t seq_no);
    // Holding each order until it may be sent to the leading matching engine, and sending it; reading from the gateways,
    // paused while too many orders wait or while a follower is handed over; and the wait after taking the lead for the
    // engine's position (section 6.8 of docs/venue/dividing_the_sequencer_and_matching_engine.md). The storage for the
    // orders held, SequencerConfiguration::orders_held_at_most of them, is allocated once.
    OrderRelease orders_{config_.orders_held_at_most, order_links_, get_logger()};

    // 1 while this sequencer leads and commits orders without waiting for its follower, for any reason.
    // Registered here and set by the replicated WAL.
    pubsub_itc_fw::GaugeHandle running_alone_gauge_;
    // How changes of leader go when the disk is slow (BUG-0228): recording the epoch, the lease left on acting, the lease
    // promise record's background writes, and the leases that ran out. Registered here and recorded by the replicated WAL.
    pubsub_itc_fw::HistogramHandle epoch_record_histogram_;
    pubsub_itc_fw::HistogramHandle lease_left_when_leading_histogram_;
    pubsub_itc_fw::HistogramHandle promise_record_histogram_;
    pubsub_itc_fw::CounterHandle leases_run_out_counter_;
    pubsub_itc_fw::CounterHandle wal_syncs_without_follower_counter_;
    pubsub_itc_fw::GaugeHandle disk_check_gauge_;

    /**
     * @brief Whether an engine leads that orders can be sent to: the order connection goes to an engine that neither
     *        follows the WAL nor is being caught up.
     *
     * While none can, every order stays held, so that no engine applies an order before the engine that leads is sent
     * it (docs/availability/voided_commands.md, section 5.1).
     */
    [[nodiscard]] bool an_engine_takes_orders() const;
    /// Sends @p held to the leading engine, unless the reading thread is sending the engine what it lacks.
    void send_held_order_to_matching_engine(const HeldOrder& held);
    /// Sends the leading engine every held order whose record is committed through @p acknowledged_seq_no, and then sends
    /// the engines that follow the WAL every record up to the position released.
    void release_held_orders_through(int64_t acknowledged_seq_no);

    // How KeptReports forwards a kept report and tells the test.
    class KeptReportLinks : public KeptReportsLinksInterface {
      public:
        explicit KeptReportLinks(SequencerThread& owner) : owner_(owner) {}
        void forward_kept_report(int64_t execution_report_seq_no, const uint8_t* bytes, size_t size) override;
        void kept_reports_lost(int64_t total) override;
        void kept_reports_forwarded(int64_t discarded_as_forwarded, int64_t count, int64_t bytes) override;

      private:
        SequencerThread& owner_;
    };
    KeptReportLinks kept_report_links_{*this};
    // The reports from the matching engine kept while this instance does not lead, so that it can forward them if it
    // takes the lead, and the discarding of those no longer needed (section 6.16 of
    // docs/venue/dividing_the_sequencer_and_matching_engine.md).
    KeptReports kept_reports_{config_.lease.period, config_.lease.drift_allowance, kept_report_links_, get_logger()};
    // Which of the engines' reports arrived last, whether this instance leads or not, and on which connections they come.
    ReportsFromEngines reports_from_engines_{config_.ha_enabled};
    // The count of kept reports lost because the store was full, which KeptReports keeps.
    pubsub_itc_fw::GaugeHandle kept_reports_lost_gauge_;
    // Keeps a copy of a report from the matching engine, received while this instance is not leading.
    void keep_report_from_engine(const pubsub_itc_fw::EventMessage& message);

    // The leading matching engine's answer to a new leader's question of the highest order it has acted on
    // (EnginePosition): given to OrderRelease.
    void handle_engine_position(const pubsub_itc_fw::ConnectionID& connection_id, const pubsub_itc_fw::EventMessage& message);
    // The orders held while no engine took them, or while the engine's position was awaited, go now if their records are
    // committed.
    void release_orders_that_waited_for_the_engine();

    // The facts read from the WAL, which every instance keeps whether it leads or follows: the trading day and the phase,
    // whether trading is halted, the voided commands, and the highest command a report answers (section 6.10 of
    // docs/venue/dividing_the_sequencer_and_matching_engine.md).
    // Each firm's share and its count of new orders today, once read at start; before venue_state_, which counts into it.
    std::optional<FirmShares> firm_shares_;
    VenueStateFromTheWal venue_state_{get_logger()};
    // How full the record of command identifiers has been reported to be: 0, 75 or 90 percent of its entries.
    int command_record_percent_reported_{0};
    // Whether the halt for a record nearly full is to be written once the record being written is done, and whether it
    // has been written or tried, so that it is written once.
    bool command_record_halt_due_{false};
    bool command_record_halt_tried_{false};
    // The entries the record of command identifiers holds, and the most it can hold, published on the timer that checks
    // the WAL.
    pubsub_itc_fw::GaugeHandle command_record_entries_gauge_;
    pubsub_itc_fw::GaugeHandle command_record_capacity_gauge_;

    // The trading day, phase and halt as the gateways are told them. A leader tells them of a change only once the
    // record that made it is committed, so that a change of leader never takes back what a member has been told
    // (docs/bug_list.md, BUG-0249). venue_state_ follows the WAL at once, and is what the sequencer itself acts on.
    struct VenueStateTold {
        bool day_started{false};
        int32_t trading_day{0};
        pubsub_itc_fw_app::TradingPhase phase{pubsub_itc_fw_app::TradingPhase::StartOfDay};
        bool halted{false};
        bool halted_for_a_recovery_too_long{false};
    };
    VenueStateTold venue_state_told_{};
    // The record whose commitment lets the gateways be told the venue state as the WAL now has it; none while the
    // gateways have been told everything written.
    std::optional<int64_t> tell_venue_state_once_committed_through_;

    // The trading day, phase and halt as the WAL this instance holds has them.
    [[nodiscard]] VenueStateTold venue_state_in_the_wal() const;
    // Takes the venue state in the WAL as what the gateways are told, and tells every gateway if that changes whether
    // orders are accepted or what the gateways are told.
    void tell_gateways_the_venue_state();
    // The trading date to write on a record: the trading day of the start of day in the WAL; or, for the start of day
    // itself, which is written before the WAL holds one, the day this sequencer was started for. The matching engine
    // makes its identifiers with keys derived from it (docs/availability/deterministic_matching_engine.md, section 3.3).
    [[nodiscard]] int32_t trading_date_to_write() const;
    // Why the venue refuses every member's command in the phase it is in, or nothing when it accepts them: in pre-open and
    // open. Before the WAL holds a start of day the reason is TradingDayNotStarted; in the start of day, MarketNotOpen; once
    // closed, MarketClosed; in the end of day, TradingDayEnded. Refusing members' commands in the start of day means every
    // record before pre-open is one this sequencer wrote itself, which the rule for entering pre-open depends on
    // (TradingPhaseRequests).
    [[nodiscard]] std::optional<pubsub_itc_fw_app::CommandRefusedReason> refusal_by_phase() const;
    // Whether the venue accepts members' orders and cancels in the phase it is in: in pre-open and open only.
    [[nodiscard]] bool the_venue_accepts_members_commands() const;
    // Refuses a member's command, which arrived on @p came_by, for @p reason, which refusal_by_phase gave: CommandRefused,
    // so that the gateway answers the member and does not send it again.
    void refuse_by_phase(const pubsub_itc_fw::ConnectionID& came_by, const pubsub_itc_fw_app::WalRecordView& inbound,
                         pubsub_itc_fw_app::CommandRefusedReason reason);
    // Sends CommandRefused for @p inbound on @p came_by with @p reason; @p first_seq_no is the record that already holds its
    // ClOrdID, or zero.
    void send_command_refused(const pubsub_itc_fw::ConnectionID& came_by, const pubsub_itc_fw_app::WalRecordView& inbound,
                              pubsub_itc_fw_app::CommandRefusedReason reason, int64_t first_seq_no);

    // Sends one matching engine connection every void whose record is committed, if there are any.
    void send_voided_commands(const pubsub_itc_fw::ConnectionID& engine);
    // Sends the voids to every engine connected, once the record of the latest is committed through @p seq_no. Called
    // before anything committed with it is released to an engine, so that every engine knows of a void before it is sent
    // a command the void names.
    void send_voids_committed_through(int64_t seq_no);

    /**
     * @brief Writes a command of this sequencer's own into the WAL and sends it to the matching engine once released, as
     * an order is: a decision that changes the book, which every engine is to apply at the same position
     * (docs/availability/deterministic_matching_engine.md, section 4). Only while leading.
     * @param[in] inner_pdu_id The command's message type, carried in the envelope as an order's is.
     * @param[in] bytes        The command, encoded; at most HeldOrder::own_payload_capacity bytes.
     * @param[in] size         How many bytes.
     * @return Whether it was written. Until the WAL holds a start of day, nothing is written but the TechnicalEvent that
     *         enters it, because the start of day is the first record of the trading day's WAL.
     */
    bool write_own_command(int16_t inner_pdu_id, const uint8_t* bytes, size_t size);
    // The absence check of EnginePresence: called on engine_absence_timer_id_, and when this instance takes the lead.
    void check_engine_absence();

    // Halts trading because no engine could be trading within the longest recovery the venue does by itself
    // (HaltAndVoidRequests::recovery_halt), then tells the gateways the venue is not accepting orders, with the reason.
    // Called by EnginePresence, which decides when.
    void write_recovery_halt();
    // Encodes @p command and writes it with write_own_command. @return false, having logged why, if it cannot be encoded.
    template <typename Command> bool write_own_encoded_command(const Command& command, const char* name);

    // ---- Cancel on disconnect, carried out where the orders are -------------------------------------------------------
    // docs/availability/cancel_on_disconnect_where_the_orders_are.md. Only the leader writes; every instance keeps what is
    // pending from the WAL (VenueStateFromTheWal::session_cancels).

    /**
     * @brief Writes a record of this sequencer's own into the WAL that is not a command: no engine applies it, so it is not
     *        sent to the matching engine as an order is, and only the engines following the WAL, and a catch-up, are sent
     *        it. Only while leading.
     */
    template <typename Record> bool write_own_encoded_record(const Record& record, const char* name);
    // The member's session has ended: its gateway unbound it, or the gateway was lost. If the member's instruction is to
    // cancel its resting orders, the end is written into the WAL with the grace period that applies, none after a clean
    // Logout. Only while leading, and not for a session already waiting.
    void session_ended(const fix_common::SessionIdentity& identity, LoggedOutFlag logged_out);
    // The member's session has bound again; if its orders were waiting to be cancelled, they are not to be now.
    void session_bound_again(const fix_common::SessionIdentity& identity);
    // Writes CancelSessionOrders for every session whose grace period has run out. Called on engine_absence_timer_id_.
    void carry_out_due_session_cancels();
    // Writes the next CancelSessionOrders for every session whose last one cancelled as many orders as one command may, once
    // the WAL holds the reports of them all. Called for each report from the matching engine, and on engine_absence_timer_id_.
    void write_next_session_cancels();
    // Enters the next phase of the trading day if the time the day's schedule gives it has come by this sequencer's clock and
    // its conditions hold (TradingPhaseRequests::scheduled_check). Called on engine_absence_timer_id_, and on taking the lead.
    void carry_out_due_phase_change();
    // An operator asking, over the listener for operators, for trading to be halted or the halt lifted
    // (docs/availability/voided_commands.md, section 6.2): decoded, and handed to HaltAndVoidRequests.
    void handle_operator_halt_request(const pubsub_itc_fw::ConnectionID& connection_id, const uint8_t* payload, size_t size);
    // An operator, or the procedure that starts the trading day, asking over the listener for operators for the venue to
    // enter a phase (docs/venue/trading_day_plan.md): decoded, and handed to TradingPhaseRequests.
    void handle_trading_phase_request(const pubsub_itc_fw::ConnectionID& connection_id, const uint8_t* payload, size_t size);
    // An operator asking over the listener for operators for the times that remain in the day's schedule to be replaced
    // (docs/venue/trading_day_plan.md, section 3.2): decoded, and handed to TradingPhaseRequests.
    void handle_trading_schedule_request(const pubsub_itc_fw::ConnectionID& connection_id, const uint8_t* payload, size_t size);
    // An operator, or the procedure that ends the trading day, asking over the listener for operators for the trading
    // state (docs/venue/start_and_end_of_day.md, section 4): decoded, and handed to TradingPhaseRequests, which writes nothing.
    void handle_trading_state_query(const pubsub_itc_fw::ConnectionID& connection_id, const uint8_t* payload, size_t size);
    // An operator's change of one firm's share for the day (docs/availability/the_record_of_commands_never_stops_trading.md,
    // section 5.1).
    void handle_firm_share_change_request(const pubsub_itc_fw::ConnectionID& connection_id, const uint8_t* payload, size_t size);
    void answer_firm_share_change(const pubsub_itc_fw::ConnectionID& connection_id, pubsub_itc_fw_app::FirmShareChangeOutcome outcome, int64_t seq_no,
                                  const std::string& explanation);
    // The most the firms' shares may add up to: 90% of the daily capacity for new orders less the room kept for a cancel
    // of each order that can be resting.
    [[nodiscard]] int64_t room_for_firm_shares() const;
    // Sends @p answer, named @p name for the Quill log, to the operator on @p connection_id, framed as the listener for operators
    // expects.
    template <typename Answer> void send_operator_answer(const pubsub_itc_fw::ConnectionID& connection_id, const Answer& answer, const char* name);
    // A matching engine that died applying a command, and whose peer has not applied it, asking for it to be voided
    // (docs/availability/voided_commands.md, section 4.3): decoded, and handed to HaltAndVoidRequests.
    void handle_void_request(const pubsub_itc_fw::ConnectionID& connection_id, const pubsub_itc_fw::EventMessage& message);
    // What the WAL holds at @p seq_no: a member's command, something else, or nothing (@p found false). Reads the WAL on
    // this thread, from the start of the segment holding the record; done only for a VoidRequest, which comes after an
    // engine has died.
    [[nodiscard]] CommandInRecord command_in_wal_at(int64_t seq_no, bool& found);

    class HaltLinks : public HaltAndVoidRequestsLinksInterface {
      public:
        explicit HaltLinks(SequencerThread& owner) : owner_(owner) {}
        [[nodiscard]] bool leading() const override;
        [[nodiscard]] bool an_engine_takes_orders() const override;
        [[nodiscard]] bool another_engine_leads(int64_t instance_id) const override;
        [[nodiscard]] bool command_record_nearly_full() const override;
        [[nodiscard]] const TradingHaltState& trading_halt() const override;
        [[nodiscard]] int64_t highest_command_answered() const override;
        [[nodiscard]] int64_t released_through() const override;
        [[nodiscard]] int64_t last_seq_no() const override;
        [[nodiscard]] int64_t next_seq_no() const override;
        [[nodiscard]] const TradingPhaseState& trading_phase() const override;
        [[nodiscard]] bool voided_already(int64_t seq_no) const override;
        [[nodiscard]] CommandInRecord command_in_wal_at(int64_t seq_no, bool& found) override;
        bool write_technical_event(const pubsub_itc_fw_app::TechnicalEvent& event) override;
        bool write_void_commands(const pubsub_itc_fw_app::VoidCommands& command) override;
        bool write_cancel_book(const pubsub_itc_fw_app::CancelBook& command) override;
        void send_voids(const pubsub_itc_fw::ConnectionID& connection) override;
        void decline_void(const pubsub_itc_fw::ConnectionID& connection, int64_t seq_no, pubsub_itc_fw_app::VoidDeclinedReason reason) override;
        void answer_operator(const pubsub_itc_fw::ConnectionID& connection, pubsub_itc_fw_app::OperatorHaltOutcome outcome, int64_t technical_event_seq_no,
                             const std::string& explanation) override;

      private:
        SequencerThread& owner_;
    };
    HaltLinks halt_links_{*this};
    // The requests to halt trading or void commands, and the halt written when the venue cannot recover by itself
    // (section 6.14 of docs/venue/dividing_the_sequencer_and_matching_engine.md).
    HaltAndVoidRequests halts_{halt_links_, get_logger()};

    class PhaseLinks : public TradingPhaseRequestsLinksInterface {
      public:
        explicit PhaseLinks(SequencerThread& owner) : owner_(owner) {}
        [[nodiscard]] bool leading() const override;
        [[nodiscard]] int32_t trading_day_started_for() const override;
        [[nodiscard]] const TradingPhaseState& trading_phase() const override;
        [[nodiscard]] const TradingScheduleState& trading_schedule() const override;
        [[nodiscard]] const TradingHaltState& trading_halt() const override;
        [[nodiscard]] int64_t last_seq_no() const override;
        [[nodiscard]] int64_t next_seq_no() const override;
        [[nodiscard]] std::optional<EngineReportPosition> latest_engine_report_in_wal() const override;
        [[nodiscard]] std::optional<int64_t> last_execution_report_seq_no() const override;
        [[nodiscard]] bool an_engine_takes_orders() const override;
        void ask_engine_position() override;
        [[nodiscard]] std::optional<int64_t> follower_sequencer_holds_through() const override;
        void ask_publishers_what_they_hold(int64_t wanted_through) override;
        bool write_technical_event(const pubsub_itc_fw_app::TechnicalEvent& event) override;
        bool write_trading_schedule(const pubsub_itc_fw_app::TradingSchedule& schedule) override;
        int64_t write_firm_shares_for_the_day(int32_t trading_day) override;
        void answer(const pubsub_itc_fw::ConnectionID& connection, const pubsub_itc_fw_app::TradingPhaseAnswer& answer) override;
        void answer(const pubsub_itc_fw::ConnectionID& connection, const pubsub_itc_fw_app::TradingScheduleAnswer& answer) override;
        void stop_for_end_of_day(int64_t end_seq_no) override;

      private:
        SequencerThread& owner_;
        // Each question asked of the engine for a phase request is numbered from here, far above the numbers OrderRelease
        // gives its own, so that each answer goes back to whichever asked.
        int64_t next_request_id_{phase_request_ids_from};
    };
    // Where the numbers of the engine position questions asked for a phase request start.
    static constexpr int64_t phase_request_ids_from = int64_t{1} << 40;
    // Where the numbers of the engine position questions asked to judge whether the engine works start, above those of
    // the phase requests, so that each answer goes back to whichever asked.
    static constexpr int64_t stall_request_ids_from = int64_t{1} << 41;
    // And those asked of an engine barred from leading, to tell whether it applies commands again.
    static constexpr int64_t withdrawal_request_ids_from = int64_t{1} << 42;
    // And those asked of the following engine, to tell whether the venue has a working standby.
    static constexpr int64_t follower_request_ids_from = int64_t{1} << 43;
    PhaseLinks phase_links_{*this};
    // Requests to move the venue from one phase of the trading day to the next, the day's schedule, and the check that
    // follows it (docs/venue/trading_day_plan.md).
    TradingPhaseRequests phase_requests_{phase_links_, get_logger(), config_.end_of_day_publishers,
                                         int64_t{config_.end_of_day_longest_wait_for_copies_seconds} * 1'000'000'000};
    // The matching engine publishers' connections, which the leading sequencer asks at the end of day how far their copies
    // of the WAL go; there are few.
    std::vector<pubsub_itc_fw::ConnectionID> publisher_connections_;

    class CommandLinks : public CommandChecksLinksInterface {
      public:
        explicit CommandLinks(SequencerThread& owner) : owner_(owner) {}
        [[nodiscard]] pubsub_itc_fw::CommandLookup look_up_command(std::string_view identity, int64_t first_sent_no_earlier_than) override;
        bool answer_from_wal(const pubsub_itc_fw_app::WalRecordView& inbound, const pubsub_itc_fw::CommandInWal& command) override;
        void refuse(const pubsub_itc_fw::ConnectionID& came_by, const pubsub_itc_fw_app::WalRecordView& inbound, int64_t first_seq_no) override;
        [[nodiscard]] bool order_has_cancel(std::string_view order_identity) override;
        void refuse_second_cancel(const pubsub_itc_fw::ConnectionID& came_by, const pubsub_itc_fw_app::WalRecordView& inbound) override;
        void refuse_record_full(const pubsub_itc_fw::ConnectionID& came_by, const pubsub_itc_fw_app::WalRecordView& inbound) override;
        int64_t discard_command_search() override;
        [[nodiscard]] pubsub_itc_fw::ReplicatedWal::CommandCheckCounts command_check_counts() const override;

      private:
        SequencerThread& owner_;
    };
    CommandLinks command_links_{*this};
    // The check of each command against those already in the WAL, and what follows from a match (section 6.13 of
    // docs/venue/dividing_the_sequencer_and_matching_engine.md).
    CommandChecks command_checks_{command_links_, get_logger()};

    // How far past a command the WAL is read for the report answering it. An order is normally answered within
    // about 100 microseconds, a few records later; a command not answered within this many records is waiting for
    // its engine, which answers it by the ordinary path.
    static constexpr int64_t reports_read_for_an_answer_at_most = 4096;
    // The first committed report in the WAL answering the command @p command. Read from where the WAL noted it when the
    // command is recent (ReplicatedWal::first_answer_to); otherwise searched for, read forward from the command through
    // the committed records, at most reports_read_for_an_answer_at_most of them, starting at the command's own record
    // when its position is known, and otherwise at the start of the segment that holds it.
    [[nodiscard]] std::optional<ReportInWal> first_report_answering(const pubsub_itc_fw::CommandInWal& command);
    // The report in record @p report_seq_no, which starts at @p position, as the answer to the command in record
    // @p command_seq_no; nothing, with a Warning, if that record is not there or does not answer it.
    [[nodiscard]] std::optional<ReportInWal> report_at(int64_t report_seq_no, const pubsub_itc_fw::WalPosition& position, int64_t command_seq_no);
    // Where report_at() decodes the report, allocated once.
    std::vector<uint8_t> report_arena_buffer_ = std::vector<uint8_t>(64 * 1024);
    // Answers a command sent again that the WAL holds as @p command with the first report of it the WAL holds,
    // forwarded to the member's session marked as a possible repeat; when the WAL holds none, or the session is bound to
    // no gateway, the matching engine answers it (docs/availability/one_check_against_sequencing_twice.md, section 3.3).
    // @return Whether a report was forwarded.
    bool answer_from_wal(const pubsub_itc_fw_app::WalRecordView& inbound, const pubsub_itc_fw::CommandInWal& command);

    // Writes on @p envelope how far this leader has forwarded every report from the engine, for a follower to read
    // (docs/bug_list.md, BUG-0116).
    void stamp_reports_forwarded_through(pubsub_itc_fw_app::WalRecord& envelope) const;

    // Where a report about to be forwarded came from.
    enum class ReportSource : uint8_t {
        // The matching engine has just sent it to this instance, which is leading.
        matching_engine,
        // It was kept while this instance was not leading, and the leader then may or may not have forwarded it.
        kept_while_not_leading
    };
    // Gives a report from the matching engine its own record in the log, replicates and streams it,
    // and forwards it to its member's gateway once the record it depends on is acknowledged.
    // @p bytes is the report's WalRecord envelope as the engine sent it, and @p execution_report_seq_no the
    // sequence number sent with it. The caller keeps @p bytes valid until this returns.
    //
    // A report that must wait for a record to be committed is kept in the slab chunk it arrived in, rather than copied,
    // when @p chunk names that chunk: the chunk is then released once the report is sent or discarded, and this returns
    // true, so that the caller does not release it. Otherwise this returns false, and the caller releases it.
    struct ReportChunk {
        pubsub_itc_fw::SlabHandle slab;
        const uint8_t* base{nullptr};
    };
    bool forward_report_from_engine(const uint8_t* bytes, size_t size, int64_t execution_report_seq_no, ReportSource source,
                                    std::optional<ReportChunk> chunk = std::nullopt);

    // A matching engine publisher asking to follow the WAL (WalFollowRequest): declined unless this instance
    // leads, otherwise caught up from the position it gives, up to the last record committed, and then sent
    // each record as it is committed.
    void handle_publisher_follow_request(const pubsub_itc_fw::ConnectionID& connection_id, const pubsub_itc_fw::EventMessage& message);
    // A matching engine publisher's answer to WalHeldRequest: the last record its copy of the WAL holds.
    void handle_publisher_held_reply(const pubsub_itc_fw::ConnectionID& connection_id, const pubsub_itc_fw::EventMessage& message);
    // Whether @p connection is a matching engine publisher's.
    [[nodiscard]] bool is_publisher_connection(const pubsub_itc_fw::ConnectionID& connection) const {
        return connection.service_name() == wal_subscriber_inbound_service_;
    }

    // ME failover reconciliation (Slice D).
    //

    // Primary is always instance 1 and secondary always 2; the ids are fixed for the life of
    // a deployment and the arbiter's cold-start preference relies on it. Which of them LEADS
    // moves, and is what the announcement reports.
    static constexpr int64_t me_primary_instance_id = 1;
    static constexpr int64_t me_secondary_instance_id = 2;

    /// Answers a matching engine that has made a new connection for reports and asks which report arrived last.
    void handle_reports_received_query(const pubsub_itc_fw::ConnectionID& connection_id, const pubsub_itc_fw::EventMessage& message);

    /// Handles a matching engine stating which role it holds and under which epoch.
    void handle_role_announcement(const pubsub_itc_fw::ConnectionID& connection_id, const pubsub_itc_fw::EventMessage& message);
    // A matching engine asking to be caught up (WalFollowRequest): declined unless this instance leads,
    // otherwise served from the position it gives, up to the last order released.
    void handle_wal_follow_request(const pubsub_itc_fw::ConnectionID& connection_id, const pubsub_itc_fw::EventMessage& message);
    /// Streams one catch-up record to a matching engine, and says whether it sent anything.
    ///
    /// It withholds execution report envelopes, which are outputs rather than inputs, so a record
    /// walked past is not a record sent. The engine is told how many were sent and checks it got
    /// them all (R-0101), so the two counts have to mean the same thing.
    [[nodiscard]] bool stream_wal_record_to_me(const pubsub_itc_fw::ConnectionID& connection_id, int64_t record_id, int16_t pdu_id, const uint8_t* pdu_payload,
                                               size_t pdu_size, int64_t wall_time_ns);

    // How MemberSessions counts and tells the test.
    class SessionLinks : public MemberSessionsLinksInterface {
      public:
        explicit SessionLinks(SequencerThread& owner) : owner_(owner) {}
        [[nodiscard]] bool expects_no_session_for(std::string_view comp_id) const override;
        void reports_dropped_unbound(int64_t total) override;
        void report_dropped(const fix_common::SessionIdentity& identity, int64_t execution_report_seq_no) override;
        void session_announced_again(const fix_common::SessionIdentity& identity, const fix_common::SessionDestination& destination) override;
        void session_unbound(const fix_common::SessionIdentity& identity, int16_t instance, int32_t connection) override;

      private:
        SequencerThread& owner_;
    };
    SessionLinks session_links_{*this};
    // Which gateway connection each member's session is bound to, what the venue remembers about each session between
    // connections, and which session placed each order still open (section 6.12 of
    // docs/venue/dividing_the_sequencer_and_matching_engine.md).
    MemberSessions sessions_{session_links_, get_logger()};
    // The count of reports dropped because their session was connected nowhere, which MemberSessions keeps.
    pubsub_itc_fw::GaugeHandle reports_dropped_unbound_gauge_;

    /**
     * @brief Notes whether a matching engine takes orders, and so when none has since, and says when one does again.
     *
     * Called wherever that can change: on each order held, when an engine connection is lost, on an engine's
     * announcement of its role, when an engine is handed over after a catch-up, and on the engine absence timer, about
     * once a second (EnginePresence::note_whether_an_engine_takes_orders).
     */
    void note_whether_an_engine_takes_orders();

    /// The order connection, or whether the engine on it is known to lead, may have changed: notes whether an engine takes
    /// orders, and releases to it the orders held while none did.
    void engine_routing_changed();

    class PresenceLinks : public EnginePresenceLinksInterface {
      public:
        explicit PresenceLinks(SequencerThread& owner) : owner_(owner) {}
        [[nodiscard]] bool leading() const override;
        [[nodiscard]] bool an_engine_takes_orders() const override;
        [[nodiscard]] bool an_engine_is_routed_to() const override;
        [[nodiscard]] bool wal_holds_records() const override;
        [[nodiscard]] bool trading_halted() const override;
        [[nodiscard]] bool halted_for_a_recovery_too_long() const override;
        void tell_every_gateway() override;
        void engine_takes_orders_again(int64_t without_ms, int64_t orders_held, bool one_had_before) override;
        void write_recovery_halt(int64_t now_ns) override;

      private:
        SequencerThread& owner_;
    };
    PresenceLinks presence_links_{*this};
    // Whether a matching engine takes orders and since when none has, what the gateways are told about taking orders, the
    // limit on the recovery the venue does by itself, and the engine that said it leads (section 6.9 of
    // docs/venue/dividing_the_sequencer_and_matching_engine.md).
    EnginePresence presence_{std::chrono::seconds{config_.orders_held_at_most_seconds}, std::chrono::seconds{config_.automatic_recovery_limit_seconds},
                             presence_links_, get_logger()};

    // Decides when an operator is told that every gateway instance of one protocol is down
    // (docs/availability/gateway_ha.md, "When no instance of a gateway is up, an operator is told").
    GatewayOutageRule gateway_outage_{configured_gateways(config_), std::chrono::seconds{config_.gateway_outage_alarm_after_seconds}};
    pubsub_itc_fw::GaugeHandle gateway_outages_gauge_;
    /// Tells an operator what GatewayOutageRule says there is to tell. Once a second.
    void report_gateway_outages();

    // Whether the engine orders are routed to works: asked for its position once a second while this instance leads and
    // the engine takes orders, and judged by StalledEngineRule
    // (docs/availability/a_matching_engine_that_stops_working.md). An engine judged stopped is counted neither as taking
    // orders nor as routed to, so orders are held, then refused, and trading halts by the limit on automatic recovery,
    // as when no engine is connected, until the engine orders are routed to changes.
    StalledEngineRule stalled_engine_{std::chrono::seconds{config_.engine_stall_limit_seconds}};
    pubsub_itc_fw::TimerID engine_judgement_timer_id_{};
    pubsub_itc_fw::ConnectionID judged_engine_{};
    bool engine_judged_stopped_{false};
    // The highest sequence number of a command sent live to the engine on highest_command_sent_to_.
    pubsub_itc_fw::ConnectionID highest_command_sent_to_{};
    int64_t highest_command_sent_{0};
    int64_t longest_without_progress_reported_ms_{0};
    pubsub_itc_fw::GaugeHandle engine_longest_without_progress_gauge_;

    /// Judges the engine orders are routed to from its last answer, and asks it its position again. Once a second.
    void judge_leading_engine();

    // Whether the engine that follows applies commands, judged as the leading one is, against how far the leading engine has
    // applied. One that stops is a loss of resilience, reported loudly for as long as it lasts, and nothing more: no
    // statement is made, and the leading engine goes on serving (section 6 of the design, decision 7).
    StalledEngineRule stalled_follower_{std::chrono::seconds{config_.engine_stall_limit_seconds}};
    pubsub_itc_fw::ConnectionID judged_follower_{};
    bool follower_judged_stopped_{false};
    std::chrono::steady_clock::time_point follower_stopped_said_at_{};
    int64_t leading_engine_applied_{0};
    pubsub_itc_fw::GaugeHandle following_engine_without_progress_gauge_;
    static constexpr std::chrono::seconds follower_stopped_repeat_interval{60};
    /// Judges the engine that follows from its last answer, and asks it its position again. Once a second.
    void judge_following_engine();
    /// The instance of the engine that follows, as far as the announcements tell, or 0.
    [[nodiscard]] int64_t following_engine_instance() const;

    // The statement this instance, leading, makes that an engine it judged to have stopped working may not lead: sent to
    // both arbiters and the engines, and again every second while it stands, so that the engine's lease runs out and the
    // other engine leads. It lasts only for the leadership that made it
    // (docs/availability/a_matching_engine_that_stops_working.md, section 4.2).
    pubsub_itc_fw::InstancesBarredFromLeading engines_said_may_not_lead_{};
    int32_t statement_about_engine_epoch_{0};
    int64_t statement_about_engine_number_{0};
    // What withdrawing the statement about each engine needs, by instance less one: the engine epoch it led in when it was
    // barred, the highest command sent to the engine orders were routed to when it was barred, and the latest question
    // asked of it, while it follows, and the highest command it must have applied for the answer to withdraw the statement
    // (section 5 of the design).
    // The process an engine was barred in: when it started, as its last EnginePosition before the statement said (0 if it
    // never said), and the connection it was on; and the latest question asked of the engine since.
    struct BarredEngine {
        int64_t process_started_ns{0};
        pubsub_itc_fw::ConnectionID connection{};
        int64_t request_id{0};
    };
    std::array<BarredEngine, 2> barred_engines_{};
    int64_t next_withdrawal_request_id_{0};
    // When each engine's process started, as its latest EnginePosition says; 0 until one has.
    std::array<int64_t, 2> engine_process_started_ns_{};
    /// Asks each barred engine, while it follows, which process answers for it.
    void ask_barred_engines();
    /// An answer to ask_barred_engines: withdraws the statement about that engine once a process other than the one barred
    /// answers for it and the other engine leads (docs/availability/a_matching_engine_that_stops_working.md, section 5).
    void consider_withdrawal(const pubsub_itc_fw_app::EnginePositionView& answer);
    /// Makes the statement that @p engine_instance may not lead, and sends it.
    void say_engine_may_not_lead(int64_t engine_instance);
    /// Sends the statement standing, if this instance still leads in the leadership that made it.
    void send_statement_about_engine();
    /// Sends the test event that describes the round just judged.
    void report_round_without_progress(int64_t now_ns);
    /// Whether this thread has, now, messages from a matching engine's connection for reports that it has not yet taken.
    [[nodiscard]] bool unread_from_engines() const;
    /// Notes a command sent live to the engine on @p connection, if it is one an engine applies.
    void note_command_sent_to_engine(const pubsub_itc_fw::ConnectionID& connection, const pubsub_itc_fw_app::WalRecord& envelope);
    /// Whether the engine orders are routed to has been judged to have stopped working.
    [[nodiscard]] bool routed_engine_judged_stopped() const;
    /// Whether an engine takes orders, as an_engine_takes_orders says, but without the judgement of whether it works.
    [[nodiscard]] bool an_engine_takes_orders_unjudged() const;

    /// Sends the current acceptance state to one gateway connection.
    void send_order_acceptance(const pubsub_itc_fw::ConnectionID& connection_id);

    /// Sends the current acceptance state to every connected gateway.
    void broadcast_order_acceptance();

    void handle_session_bound(const pubsub_itc_fw::ConnectionID& connection_id, const pubsub_itc_fw::EventMessage& message);
    void handle_session_unbound(const pubsub_itc_fw::EventMessage& message);
    void handle_session_replay_request(const pubsub_itc_fw::ConnectionID& connection_id, const pubsub_itc_fw::EventMessage& message);
    // Sends a member, from the log, the execution reports produced for it while its session had no
    // connection (R-0005, docs/bug_list.md BUG-0088).
    void handle_undelivered_reports_request(const pubsub_itc_fw::EventMessage& message);
    void handle_session_sequence_update(const pubsub_itc_fw::EventMessage& message);

    /// Records a single replay may return before it truncates, when the caller names no cap.
    static constexpr int32_t default_replay_max_records = 10'000;

    // ---- Requests the reading thread answers ------------------------------------------------------------------------
    //
    // A member's resend and a returning member's undelivered reports are read from the WAL by the reading thread, never
    // by this one, which sequences orders (docs/availability/member_reports_read_off_the_order_thread.md). This thread
    // decides what is to be read and keeps each request here until the reading thread says it has been answered.

    struct RequestBeingAnswered {
        enum class Kind : int8_t { Resend, Undelivered };
        Kind kind{Kind::Resend};
        fix_common::SessionIdentity identity;
        uint32_t request_id{0};                   ///< Resend: the gateway's number for the request.
        int32_t max_records{0};                   ///< Resend: the most records asked for.
        int64_t after{0};                         ///< The last record not wanted.
        int64_t gateway_request_id{0};            ///< Undelivered: the gateway's number for its request.
        bool first_round{false};                  ///< Undelivered: whether this is the first round of the answer to it.
        int64_t through{0};                       ///< Undelivered: the last record wanted.
        pubsub_itc_fw::ConnectionID connection{}; ///< The gateway's connection the answer is sent on.
        bool possible_repeat{false};              ///< Undelivered: whether the reports are marked as possible repeats.
        int64_t started_ns{0};
    };

    // Keeps @p request and asks the reading thread to answer it on @p connection with what @p answerer chooses, the newest
    // @p keep_newest of them (0 for all) less the newest @p skip_newest.
    void ask_reading_thread_to_answer(const pubsub_itc_fw::ConnectionID& connection, const RequestBeingAnswered& request, int64_t keep_newest,
                                      int64_t skip_newest, std::shared_ptr<pubsub_itc_fw::WalAnswerer> answerer);
    // A member's gateway has asked for the reports the member is behind by.
    struct ReportsAsked {
        int64_t gateway_request_id{0};
        int64_t after{0};
        bool possible_repeat{false};
        fix_common::SessionDestination destination{};
    };
    // Starts sending the member its reports from the WAL, or, when its gateway has no connection for reports, keeps the
    // request until it has.
    void start_sending_from_the_wal(const fix_common::SessionIdentity& identity, const ReportsAsked& asked);
    // The last record the follower holds, or the last written when none is waited for.
    [[nodiscard]] int64_t confirmed_through() const;
    // A round has been sent: starts the next, tells the gateway that the member has caught up, or, when the follower does not
    // yet hold the next report, keeps the request under @p answer_id until it does.
    void after_round(uint64_t answer_id, const RequestBeingAnswered& request);
    // The follower has confirmed more records, which some members' next rounds may have been waiting for.
    void continue_rounds_waiting_for_the_follower();
    // Has the reading thread send one round of the member's reports.
    void send_round_from_the_wal(const pubsub_itc_fw::ConnectionID& connection, RequestBeingAnswered request,
                                 const fix_common::SessionDestination& destination);
    // The member has caught up: its gateway is told, and is sent the reports held during the last round.
    void member_has_caught_up(const pubsub_itc_fw::ConnectionID& connection, const fix_common::SessionIdentity& identity, int64_t gateway_request_id);
    // Starts sending from the WAL to each member whose gateway asked before it had a connection for reports.
    void start_requests_kept_for(int16_t protocol, int16_t instance);
    std::unordered_map<fix_common::SessionIdentity, ReportsAsked, fix_common::SessionIdentityHash> requests_kept_for_a_connection_;

    // A gateway says that a member's connection has taken the last batch of an answer.
    void handle_member_batch_taken(const pubsub_itc_fw::EventMessage& message);
    // Stops what is being answered for the member, which has disconnected or bound afresh. What it was not sent is in the WAL.
    void stop_answering(const fix_common::SessionIdentity& identity);
    // Stops every answer being sent on @p connection, which is lost.
    void stop_answering_on(const pubsub_itc_fw::ConnectionID& connection);
    // Stops every answer: this instance no longer leads.
    void stop_answering_everyone();
    // The reading thread has answered a request.
    void on_request_answered(uint64_t answer_id, int64_t records_sent, int64_t last_seq_no);

    std::unordered_map<uint64_t, RequestBeingAnswered> requests_being_answered_;
    uint64_t next_answer_id_{1};
};

} // namespaces

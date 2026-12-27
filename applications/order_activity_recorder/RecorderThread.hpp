#pragma once

// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <external_messaging/ExternalMessagingProducerInterface.hpp>
#include <external_messaging/ProducerConfiguration.hpp>
#include <external_messaging/ProducerReport.hpp>
#include <external_messaging/ProducerReportSender.hpp>
#include <external_messaging/PublishOutcome.hpp>
#include <pubsub_itc_fw/ConnectionID.hpp>
#include <pubsub_itc_fw/CounterHandle.hpp>
#include <pubsub_itc_fw/EventMessage.hpp>
#include <pubsub_itc_fw/GaugeHandle.hpp>
#include <pubsub_itc_fw/HistogramHandle.hpp>
#include <pubsub_itc_fw/LeaseLinksInterface.hpp>
#include <pubsub_itc_fw/LeaseTiming.hpp>
#include <pubsub_itc_fw/PairLeaseAgent.hpp>
#include <pubsub_itc_fw/QuillLogger.hpp>
#include <pubsub_itc_fw/Reactor.hpp>
#include <pubsub_itc_fw/TestEventChannel.hpp>
#include <pubsub_itc_fw/TestEventsConfiguration.hpp>
#include <pubsub_itc_fw/TimerID.hpp>
#include <pubsub_itc_fw/TopicSubscriberChannel.hpp>
#include <pubsub_itc_fw/TopicSubscriberThread.hpp>

#include <order_activity_recorder_test_events.hpp>
#include <test_events.hpp>
#include <topics.hpp>

#include "CannotStoreAlarm.hpp"
#include "EncodedRecord.hpp"
#include "OrderActivityRecorderConfiguration.hpp"
#include "OrderEventEncoder.hpp"
#include "UnconfirmedEvents.hpp"

namespace order_activity_recorder {

/**
 * @brief Publishes an event outside the venue for each execution report that changes an order, in order and with none left out
 *        (docs/pubsub/oar_external_stream.md).
 *
 * It reads two topics of the matching engine publishers. The first technical event of the day gives the trading day. The
 * execution reports are the records it publishes events for, and it asks for them only when it knows where to start.
 *
 * It finds where to start in the same way every time: it asks the external messaging system for the last event stored, and starts
 * after it if it is of the same trading day, or at the beginning of the day if it is of an earlier one. It does so when it starts,
 * and after every failure, having first replaced the producer and forgotten every event not confirmed. The publisher has every
 * record of the day, so nothing is lost by forgetting them.
 *
 * With high availability on there are two instances, and only the one that leads does any of that. Which one leads is decided by
 * leases, as for the venue's other pairs (section 12). The other reads nothing and keeps a connection to the external messaging
 * system that only reads, so that it can report that it could not take over.
 *
 * It tells the publisher that it has finished with a record only when the record's event, and every event before it, is confirmed.
 */
class RecorderThread : public pubsub_itc_fw::TopicSubscriberThread {
  public:
    /// Makes the producer for the external messaging system in use. The reports go to the sender given.
    using ProducerMaker =
        std::function<std::unique_ptr<external_messaging::ExternalMessagingProducerInterface>(external_messaging::ProducerReportSender sender)>;

    /// The names under which the publishers' execution_reports listeners are registered as services.
    static constexpr const char* publisher_primary_service = "execution_reports_primary";
    static constexpr const char* publisher_secondary_service = "execution_reports_secondary";

    /// The names under which the other instance, and the two arbiters, are registered as services. Only with high availability on.
    static constexpr const char* peer_service = "peer";
    static constexpr const char* arbiter_primary_service = "arbiter_primary";
    static constexpr const char* arbiter_secondary_service = "arbiter_secondary";

    /// The most pages of records that may wait in this thread's queue. With 256 records in a page, it keeps the events that
    /// arrive after reading stops to a number that librdkafka's limit on unconfirmed events has room for (section 13.4).
    static constexpr int64_t most_pages_waiting = 64;

    /**
     * @param[in] config        The recorder's configuration.
     * @param[in] make_producer Called once, on this thread.
     */
    RecorderThread(ConstructorToken token, pubsub_itc_fw::QuillLogger& logger, pubsub_itc_fw::Reactor& reactor,
                   const OrderActivityRecorderConfiguration& config, ProducerMaker make_producer);

  protected:
    void on_initial_event() override;
    void on_app_ready_event() override;
    // Makes the producer and begins to lead, or to seek the lead: at once, or, when a test asked for test events, once the connection to
    // the test's listener is made.
    void start_work();
    void on_termination_event(const std::string& reason) override;
    void on_timer_event(pubsub_itc_fw::TimerID id) override;
    void on_itc_message(const pubsub_itc_fw::EventMessage& message) override;
    void on_connection_established(pubsub_itc_fw::ConnectionID id) override;
    void on_connection_lost(const pubsub_itc_fw::ConnectionID& id, const std::string& reason) override;

    void on_other_connection_established(pubsub_itc_fw::ConnectionID id) override;
    void on_other_framework_pdu_message(const pubsub_itc_fw::EventMessage& message) override;
    void on_topic_record(const pubsub_itc_fw::TopicRecordView& record) override;

  private:
    using Clock = std::chrono::steady_clock;

    enum class State : uint8_t {
        NotLeading,      ///< Nothing is read or published.
        FindingPosition, ///< It is not yet known where to start. Nothing is read.
        Publishing,
        WaitingToStartAgain, ///< A publish failed, and retry_delay has not passed since.
        WrongTradingDay      ///< The last event stored is of a later day than the venue's. Nothing will be published.
    };

    // What became of a record that was to be handed over.
    enum class HandOver : uint8_t {
        Finished,    // The event was accepted, or there was none.
        KeepIt,      // It has to be offered again, or can never be accepted. Nothing after it may be handed over.
        StartedAgain // The producer had to be replaced, and everything held was forgotten.
    };

    // The last event stored. With no event stored, both are 0, which is earlier than any.
    struct StoredEvent {
        int32_t trading_day{0};
        int64_t seq_no{0};
    };

    // How the lease rules reach the other two voters: the other instance, and the arbiters.
    class LeaseLinks : public pubsub_itc_fw::LeaseLinksInterface {
      public:
        explicit LeaseLinks(RecorderThread& owner) : owner_(owner) {}
        void send_request_to_peer(const pubsub_itc_fw::LeaseRequest& request) override;
        void send_request_to_third_voter(const pubsub_itc_fw::LeaseRequest& request) override;
        void send_grant(const pubsub_itc_fw::ConnectionID& connection_id, const pubsub_itc_fw::LeaseGrant& grant) override;
        void send_refusal(const pubsub_itc_fw::ConnectionID& connection_id, const pubsub_itc_fw::LeaseRefusal& refusal) override;

      private:
        RecorderThread& owner_;
    };

    // How test events are sent, when a test started this recorder (docs/availability/test_events.md).
    class TestEventLinks : public pubsub_itc_fw::TestEventLinksInterface {
      public:
        explicit TestEventLinks(RecorderThread& owner) : owner_(owner) {}
        void send_test_event(const pubsub_itc_fw::ConnectionID& connection, int16_t pdu_id, const uint8_t* bytes, size_t size) override;

      private:
        RecorderThread& owner_;
    };

    // Where the number of this thread's connection to a voter is kept, or null if the service is not a voter's.
    [[nodiscard]] pubsub_itc_fw::ConnectionID* voter_connection(std::string_view service);
    [[nodiscard]] std::array<pubsub_itc_fw::ConnectionID*, 4> voter_connections();
    [[nodiscard]] bool is_from_voter(const pubsub_itc_fw::ConnectionID& id);
    void on_message_from_voter(const pubsub_itc_fw::EventMessage& message);
    void act_on(pubsub_itc_fw::PairLeaseAgent::Change change);

    void start_leading();
    void stop_leading();
    [[nodiscard]] bool leading() const;
    [[nodiscard]] bool may_publish(Clock::time_point now) const;

    void change_role(pubsub_itc_fw::LeadershipRole role);
    void report_role_to_test(pubsub_itc_fw::LeadershipRole from);
    void report_storing_to_test();
    // Sends one of the recorder's own test events, when a test asked for test events.
    template <typename Message> void report_to_test(const Message& message) {
        if (test_events_.has_value()) {
            test_events_->send_event(Message::message_pdu_id, message);
        }
    }

    void on_technical_event(const pubsub_itc_fw::TopicRecordView& record);
    // The end-of-day end has arrived: an instance that does not lead stops at once, and the leader goes on until the day is done.
    void on_end_of_day_end(int64_t seq_no);
    // Tells the publisher how far this instance has finished, and remembers it, for knowing when the day is done.
    void record_finished_through(int64_t seq_no);
    // After the end-of-day end: stops once every execution report of the day is finished with, or once end_of_day_wait has passed,
    // reporting the day's external record incomplete at Critical in the second case (docs/pubsub/oar_external_stream.md, 13.6).
    void finish_the_day_if_done(Clock::time_point now);
    // Whether a person was told at Critical that the day's external record is incomplete.
    enum class IncompleteDay : uint8_t { NotReported, Reported };
    // Sends the test event RecorderStoppedForTheEndOfDay, when a test asked for test events.
    void report_stopping_for_the_end_of_day_to_test(IncompleteDay incomplete_day);

    void find_position();
    void on_last_stored_event(const StoredEvent& stored);
    void on_last_stored_event_unknown(const std::string& reason);
    void start_publishing_when_ready();
    void start_publishing_after(int64_t seq_no);

    [[nodiscard]] HandOver hand_over(const EncodedRecord& record);
    [[nodiscard]] HandOver keep_after(external_messaging::PublishOutcome outcome, const EncodedRecord& record, const std::string& reason);
    void hand_over_waiting();
    void stop_or_resume_reading();

    void on_confirmed(const external_messaging::ProducerReport& report);
    // Replaces the producer, saying why in the Quill log and in the test event ProducerReplaced. seq_no is the event concerned, or -1.
    void start_again(pubsub_itc_fw_app::ProducerReplacedBecause because, int64_t seq_no, const std::string& reason);
    void forget_what_is_not_confirmed();

    void try_again_later();
    void on_retry_timer();
    void on_check_timer();

    // Tells the other instance whether this one has a connection to the external messaging system. Sent once a second.
    void send_connection_report_to_peer();
    // Records what the other instance last said about its connection to the external messaging system.
    void on_connection_report_from_peer(const pubsub_itc_fw::EventMessage& message);
    // Gives up the lead if this instance, which leads, has had no connection to the external messaging system for longer than its
    // Critical alarm time, and the other instance said recently that it has one (docs/pubsub/oar_external_stream.md, section 12).
    void give_way_if_the_peer_can_store(Clock::time_point now);

    const external_messaging::ProducerConfiguration producer_config_;
    const std::chrono::milliseconds end_of_day_wait_;
    const bool ha_enabled_;
    // Whether this recorder publishes a day that has ended again, to a replay topic.
    const bool replay_;
    const int64_t instance_id_;
    const pubsub_itc_fw::LeaseTiming lease_timing_;
    const std::string peer_inbound_service_;
    const pubsub_itc_fw::TestEventsConfiguration test_events_config_;
    std::vector<std::string> technical_event_services_;
    ProducerMaker make_producer_;
    OrderEventEncoder encoder_;

    // Unknown until a lease has been granted to either instance.
    pubsub_itc_fw::LeadershipRole role_{pubsub_itc_fw::LeadershipRole::Unknown};
    State state_{State::NotLeading};
    bool connecting_to_publishers_{false};
    std::optional<int32_t> trading_day_;
    std::optional<StoredEvent> last_stored_;
    // The last event of the trading day that the external messaging system is known to have stored, and the last record that had
    // to be stored; 0 for none.
    int64_t known_stored_seq_no_{0};
    int64_t last_wanted_seq_no_{0};
    // How far this instance has finished with the execution reports: every one up to here is stored, or has no event.
    int64_t finished_through_{0};
    // The day's last execution report, as the end-of-day begin names it (R-0242); nothing until the begin has arrived.
    std::optional<int64_t> last_report_of_the_day_;
    // When the end-of-day end arrived at the leading instance; nothing before then, and nothing once it has decided to stop for it.
    std::optional<Clock::time_point> day_ended_at_;
    // Set when the end-of-day end arrives while this instance leads. From then on it goes on leading until it stops, whatever becomes
    // of its lease, which cannot be renewed once the arbiters have stopped for the end of the day.
    bool keeps_the_lead_until_it_stops_{false};
    // Whether it has logged that its lease ran out after the end of the day; said once.
    bool said_the_lease_ran_out_after_the_end_{false};
    // Set when an instance that does not lead stops at the end-of-day end, so that a second copy of the end does nothing.
    bool stopping_for_the_end_of_day_{false};

    std::unique_ptr<external_messaging::ExternalMessagingProducerInterface> producer_;
    int64_t producer_number_{0};

    UnconfirmedEvents unconfirmed_;
    // The record that could not be handed over, and those that arrived behind it, in order. Usually empty.
    std::deque<EncodedRecord> waiting_;
    // Whether the first record waiting can never be handed over.
    bool stuck_{false};
    // What was last logged about a publish being refused, or about the position being unknown, so that a problem that stays the
    // same is logged once and not at every attempt.
    std::optional<external_messaging::PublishOutcome> refusal_logged_;
    std::string position_problem_logged_;
    EncodedRecord encoded_;

    CannotStoreAlarm alarm_;

    // What operators see of the recorder's work (docs/pubsub/oar_external_stream.md, section 13.3). The backlog is set at each check;
    // the rest as it happens. Each records nothing when metrics are off.
    pubsub_itc_fw::GaugeHandle events_unconfirmed_gauge_;
    pubsub_itc_fw::GaugeHandle oldest_unconfirmed_age_gauge_;
    pubsub_itc_fw::HistogramHandle event_confirmation_histogram_;
    pubsub_itc_fw::CounterHandle publishes_failed_counter_;
    pubsub_itc_fw::CounterHandle publishes_timed_out_counter_;
    // Whether the alarm was last raised, and not cleared.
    bool cannot_store_{false};
    // The one-off timer after which an unconfirmed publication is tried again; running while a retry is waited for.
    pubsub_itc_fw::TimerID retry_timer_{};
    pubsub_itc_fw::TimerID check_timer_{};

    // Made at the initial event, if a test started this recorder, and before lease_agent_, which is given it.
    TestEventLinks test_event_links_{*this};
    std::optional<pubsub_itc_fw::TestEventChannel> test_events_;

    // Decides whether this instance leads. Made at the initial event, with high availability on.
    LeaseLinks lease_links_{*this};
    std::optional<pubsub_itc_fw::PairLeaseAgent> lease_agent_;
    std::optional<pubsub_itc_fw::TimerID> lease_tick_timer_;
    // The timer that sends this instance's connection report to the other instance, once a second.
    std::optional<pubsub_itc_fw::TimerID> connection_report_timer_;
    // When the other instance last said that it has a connection to the external messaging system; nothing if it has never said so,
    // or if its latest report said that it has none.
    std::optional<Clock::time_point> peer_said_connected_at_;
    // Each instance connects to the other, so there are two connections between them, and either will do.
    pubsub_itc_fw::ConnectionID peer_connection_;
    pubsub_itc_fw::ConnectionID peer_inbound_connection_;
    pubsub_itc_fw::ConnectionID arbiter_primary_connection_;
    pubsub_itc_fw::ConnectionID arbiter_secondary_connection_;

    pubsub_itc_fw::TopicSubscriberChannel technical_events_;
};

} // namespaces

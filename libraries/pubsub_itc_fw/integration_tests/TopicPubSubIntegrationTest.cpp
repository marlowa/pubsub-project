// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

/**
 * @file TopicPubSubIntegrationTest.cpp
 * @brief Integration tests for the reusable topic pub/sub components.
 *
 * Exercises TopicPublisher and TopicSubscriberChannel end-to-end over loopback
 * TCP, with the publisher and subscriber each running on their own reactor in
 * their own thread -- i.e. the pub/sub functionality on its own, not through the
 * MEP/OAR applications.
 *
 * First test (SingleSubscriberReceivesReplayedRecordsInOrder):
 *   The publisher pre-populates a WAL with three records for topic "orders".
 *   A single subscriber subscribes from the oldest cursor, receives all three
 *   records (one TopicPage each) in seq_no order, and acks each page. The test
 *   verifies the records arrive in order with the correct payloads.
 */

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <functional>
#include <memory>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <gtest/gtest.h>

#include <pubsub_itc_fw/AllocatorConfiguration.hpp>
#include <pubsub_itc_fw/ApplicationThread.hpp>
#include <pubsub_itc_fw/ApplicationThreadConfiguration.hpp>
#include <pubsub_itc_fw/BumpAllocator.hpp>
#include <pubsub_itc_fw/ConnectionID.hpp>
#include <pubsub_itc_fw/EventMessage.hpp>
#include <pubsub_itc_fw/NetworkEndpointConfiguration.hpp>
#include <pubsub_itc_fw/QueueConfiguration.hpp>
#include <pubsub_itc_fw/QuillLogger.hpp>
#include <pubsub_itc_fw/Reactor.hpp>
#include <pubsub_itc_fw/ReactorConfiguration.hpp>
#include <pubsub_itc_fw/ReactorControlCommand.hpp>
#include <pubsub_itc_fw/ServiceRegistry.hpp>
#include <pubsub_itc_fw/ThreadID.hpp>
#include <pubsub_itc_fw/ThreadWithJoinTimeout.hpp>
#include <pubsub_itc_fw/TimerType.hpp>
#include <pubsub_itc_fw/TopicAcknowledgeWhen.hpp>
#include <pubsub_itc_fw/TopicControlChannel.hpp>
#include <pubsub_itc_fw/TopicPublisher.hpp>
#include <pubsub_itc_fw/TopicSubscriberChannel.hpp>
#include <pubsub_itc_fw/TopicSubscriberThread.hpp>
#include <pubsub_itc_fw/Wal.hpp>
#include <pubsub_itc_fw/WalEntryContents.hpp>
#include <pubsub_itc_fw/WalPosition.hpp>
#include <pubsub_itc_fw/WalReader.hpp>
#include <pubsub_itc_fw/WalWriter.hpp>

#include <pubsub_itc_fw/tests_common/LoggerWithSink.hpp>
#include <pubsub_itc_fw/tests_common/TestConfigurations.hpp>

#include <fix_orders.hpp>
#include <topics.hpp>

#include <pubsub_itc_fw/tests_common/ScratchDirectory.hpp>

using pubsub_itc_fw::tests_common::LoggerWithSink;
using pubsub_itc_fw::tests_common::make_allocator_config;
using pubsub_itc_fw::tests_common::make_queue_config;
namespace pubsub_itc_fw {

// Typed flags for the test publisher/subscriber toggles, so call sites read as a named
// state instead of a bare true/false argument (following the UseHugePagesFlag pattern).
class DisconnectWhenDoneFlag {
  public:
    enum DisconnectWhenDoneFlagTag { DoNotDisconnectWhenDone = 0, DoDisconnectWhenDone = 1 };

    explicit DisconnectWhenDoneFlag(DisconnectWhenDoneFlagTag value) : value_{value} {}

    [[nodiscard]] bool is_equal(const DisconnectWhenDoneFlagTag& rhs) const {
        return value_ == rhs;
    }

  private:
    DisconnectWhenDoneFlagTag value_;
};

inline bool operator==(const DisconnectWhenDoneFlag& lhs, const DisconnectWhenDoneFlag::DisconnectWhenDoneFlagTag& rhs) {
    return lhs.is_equal(rhs);
}

class DisconnectDataWhenDoneFlag {
  public:
    enum DisconnectDataWhenDoneFlagTag { DoNotDisconnectDataWhenDone = 0, DoDisconnectDataWhenDone = 1 };

    explicit DisconnectDataWhenDoneFlag(DisconnectDataWhenDoneFlagTag value) : value_{value} {}

    [[nodiscard]] bool is_equal(const DisconnectDataWhenDoneFlagTag& rhs) const {
        return value_ == rhs;
    }

  private:
    DisconnectDataWhenDoneFlagTag value_;
};

inline bool operator==(const DisconnectDataWhenDoneFlag& lhs, const DisconnectDataWhenDoneFlag::DisconnectDataWhenDoneFlagTag& rhs) {
    return lhs.is_equal(rhs);
}

class SuppressAckFlag {
  public:
    enum SuppressAckFlagTag { DoNotSuppressAck = 0, DoSuppressAck = 1 };

    explicit SuppressAckFlag(SuppressAckFlagTag value) : value_{value} {}

    [[nodiscard]] bool is_equal(const SuppressAckFlagTag& rhs) const {
        return value_ == rhs;
    }

  private:
    SuppressAckFlagTag value_;
};

inline bool operator==(const SuppressAckFlag& lhs, const SuppressAckFlag::SuppressAckFlagTag& rhs) {
    return lhs.is_equal(rhs);
}

class LagOnControlSubscribeFlag {
  public:
    enum LagOnControlSubscribeFlagTag { DoNotLagOnControlSubscribe = 0, DoLagOnControlSubscribe = 1 };

    explicit LagOnControlSubscribeFlag(LagOnControlSubscribeFlagTag value) : value_{value} {}

    [[nodiscard]] bool is_equal(const LagOnControlSubscribeFlagTag& rhs) const {
        return value_ == rhs;
    }

  private:
    LagOnControlSubscribeFlagTag value_;
};

inline bool operator==(const LagOnControlSubscribeFlag& lhs, const LagOnControlSubscribeFlag::LagOnControlSubscribeFlagTag& rhs) {
    return lhs.is_equal(rhs);
}

static constexpr size_t wal_segment_size = 4096;
static constexpr size_t large_records_segment_size = 16UL * 1024UL * 1024UL;

// Publisher-side ApplicationThread: owns a TopicPublisher for
// the "orders" topic and forwards the topic protocol to it.
class TopicPublisherThread : public ApplicationThread, public TopicPublisherHost {
  public:
    // publish_after_subscribers > 0 arms a one-shot live publish of live_record_count
    // records (seq_no 1..N, pdu_id NOS) once that many subscribers have subscribed --
    // used to exercise the live fanout path. Left at 0, the thread only replays the WAL.
    TopicPublisherThread(ConstructorToken token, QuillLogger& logger, Reactor& reactor, std::string wal_dir, int publish_after_subscribers = 0,
                         int live_record_count = 0,
                         LagOnControlSubscribeFlag lag_on_control_subscribe = LagOnControlSubscribeFlag{LagOnControlSubscribeFlag::DoNotLagOnControlSubscribe},
                         int64_t max_lag_records = 0, int startup_records = 0, int records_after_both_channels = 0, size_t segment_size = wal_segment_size,
                         size_t max_records_per_page = TopicPublisher::default_max_records_per_page, TopicPublisher::RecordReader read_record = nullptr)
        : ApplicationThread(token, logger, reactor, "TopicPublisherThread", ThreadID{2}, make_queue_config(), make_allocator_config("TopicPubPool"),
                            ApplicationThreadConfiguration{})
        , publish_after_subscribers_(publish_after_subscribers)
        , live_record_count_(live_record_count)
        , lag_on_control_subscribe_(lag_on_control_subscribe)
        , startup_records_(startup_records)
        , records_after_both_channels_(records_after_both_channels)
        , segment_size_(segment_size)
        , wal_directory_(std::move(wal_dir))
        , publisher_(
              *this, "orders",
              [](int16_t pdu_id) {
                  return pdu_id == pubsub_itc_fw_app::NewOrderSingle::message_pdu_id || pdu_id == pubsub_itc_fw_app::OrderCancelRequest::message_pdu_id;
              },
              wal_, max_lag_records, max_records_per_page, std::move(read_record)) {}

    /// The startup records are written to the WAL as a publisher finds them when it starts, already there, and the
    /// publisher is told only of the newest, through note_recovered_head(). Call before the reactor runs.
    void treat_startup_records_as_recovered() {
        startup_records_are_recovered_ = true;
    }

    // How many TopicAck messages this publisher has received from its subscribers.
    std::atomic<int> acks_received{0};

    // The record the last TopicAck named, and how many pages this publisher has sent.
    std::atomic<int64_t> last_acknowledged{0};
    std::atomic<int> pages_sent{0};
    // The record the last subscription asked to start after, and how many subscriptions there have been.
    std::atomic<int64_t> last_requested_after{-1};
    std::atomic<int> subscriptions_received{0};
    // The last record a test wants in the WAL while the publisher runs, set by the test, and the last one this publisher has
    // written for it. The publisher looks every few milliseconds, writes the records after the first value it was given, and
    // serves them.
    std::atomic<int> append_after{0};
    std::atomic<int> append_through{0};
    std::atomic<int> appended_through{0};

    // Makes this publisher a follower, which answers every subscription with TopicNotLeader. Called before its reactor
    // runs, so no other thread is using the publisher yet.
    void start_as_follower() {
        const bool is_leader = false;
        publisher_.set_leader(is_leader);
    }

    // Has this publisher, started as a follower, become the leader @p delay after its thread starts, as a publisher does
    // when the other of its pair stops. Called before its reactor runs.
    void become_leader_after(std::chrono::milliseconds delay) {
        become_leader_after_ = delay;
    }

    // TopicPublisherHost
    void topic_send_subscribe_ack(ConnectionID connection_id, const pubsub_itc_fw::TopicSubscribeAck& ack) override {
        send_pdu(connection_id, pubsub_itc_fw::TopicSubscribeAck::message_pdu_id, 0, ack);
    }
    void topic_send_page(ConnectionID connection_id, int64_t seq_no, const pubsub_itc_fw::TopicPage& page) override {
        send_pdu(connection_id, pubsub_itc_fw::TopicPage::message_pdu_id, seq_no, page);
        pages_sent.fetch_add(1, std::memory_order_acq_rel);
    }
    void topic_send_not_leader(ConnectionID connection_id, const pubsub_itc_fw::TopicNotLeader& not_leader) override {
        send_pdu(connection_id, pubsub_itc_fw::TopicNotLeader::message_pdu_id, 0, not_leader);
    }
    void topic_send_lagged(ConnectionID control_connection_id, const pubsub_itc_fw::TopicLagged& lagged) override {
        send_pdu(control_connection_id, pubsub_itc_fw::TopicLagged::message_pdu_id, 0, lagged);
    }
    void topic_disconnect(ConnectionID connection_id) override {
        ReactorControlCommand command(ReactorControlCommand::CommandTag::Disconnect);
        command.connection_id_ = connection_id;
        get_reactor().enqueue_control_command(command);
    }
    void topic_request_writable_notification(ConnectionID connection_id) override {
        request_writable_notification(connection_id);
    }
    void topic_truncate_wal(int64_t safe_seq_no) override {
        // A WAL the test wrote beforehand is kept whole, because a test may ask for its records again.
        if (publish_after_subscribers_ > 0 || startup_records_ > 0 || records_after_both_channels_ > 0) {
            wal_.truncate_below(safe_seq_no);
        }
    }

  protected:
    void on_initial_event() override {
        if (become_leader_after_.count() > 0) {
            become_leader_timer_ = create_timer(TimerType(TimerType::SingleShot));
            start_timer(become_leader_timer_, become_leader_after_);
        }
        wal_.open(wal_directory_, segment_size_);
        append_timer_ = create_timer(TimerType(TimerType::Recurring));
        start_timer(append_timer_, std::chrono::milliseconds(5));
        // Records appended before any subscriber connects (drives gap-on-resubscribe).
        for (int i = 1; i <= startup_records_; ++i) {
            if (startup_records_are_recovered_) {
                append_without_notifying(i);
            } else {
                append_and_notify(i);
            }
        }
        if (startup_records_are_recovered_ && startup_records_ > 0) {
            publisher_.note_recovered_head(static_cast<int64_t>(startup_records_));
        }
    }

    void on_connection_writable(ConnectionID id) override {
        publisher_.on_connection_writable(id);
    }

    void on_timer_event(TimerID id) override {
        if (id == become_leader_timer_) {
            const bool is_leader = true;
            publisher_.set_leader(is_leader);
        }
        const int wanted = append_through.load(std::memory_order_acquire);
        if (id == append_timer_ && wanted > appended_through.load(std::memory_order_relaxed)) {
            for (int i = append_after.load(std::memory_order_relaxed) + 1; i <= wanted; ++i) {
                append_and_notify(i);
            }
            appended_through.store(wanted, std::memory_order_release);
        }
    }

    void on_connection_lost(const ConnectionID& id, const std::string& /*reason*/) override {
        publisher_.on_connection_lost(id);
    }

    void on_framework_pdu_message(const EventMessage& message) override {
        const ConnectionID connection_id = message.connection_id();
        const uint8_t* payload = message.payload();
        const auto size = static_cast<size_t>(message.payload_size());
        BumpAllocator arena(decode_arena_buffer().data(), decode_arena_buffer().capacity());
        size_t consumed = 0;
        size_t arena_needed = 0;

        if (message.pdu_id() == pubsub_itc_fw::TopicSubscribeRequest::message_pdu_id) {
            pubsub_itc_fw::TopicSubscribeRequestView view{};
            if (!pubsub_itc_fw::decode(view, payload, size, consumed, arena, arena_needed)) {
                return;
            }
            last_requested_after.store(view.from_seq_no, std::memory_order_release);
            subscriptions_received.fetch_add(1, std::memory_order_acq_rel);
            publisher_.on_subscribe_request(connection_id, view);
            maybe_publish_live_batch();
            // Demonstrate the control channel: once the control channel is up, send a
            // TopicLagged on it (step 4 decides *when* from the lag policy; this is a demo).
            if (lag_on_control_subscribe_ == LagOnControlSubscribeFlag::DoLagOnControlSubscribe && view.role == pubsub_itc_fw::TopicChannelRole::Control) {
                publisher_.notify_lagged(std::string(view.subscriber_id), "too far behind", 42);
            }
            // Once BOTH channels are up, append a batch (drives the lag-out policy while
            // the control channel is available to carry the TopicLagged).
            if (view.role == pubsub_itc_fw::TopicChannelRole::Control) {
                control_subscribed_ = true;
            } else {
                data_subscribed_ = true;
            }
            if (data_subscribed_ && control_subscribed_ && !appended_after_both_ && records_after_both_channels_ > 0) {
                appended_after_both_ = true;
                for (int i = 1; i <= records_after_both_channels_; ++i) {
                    append_and_notify(i);
                }
            }
        } else if (message.pdu_id() == pubsub_itc_fw::TopicAck::message_pdu_id) {
            pubsub_itc_fw::TopicAckView view{};
            if (!pubsub_itc_fw::decode(view, payload, size, consumed, arena, arena_needed)) {
                return;
            }
            publisher_.on_ack(connection_id, view);
            last_acknowledged.store(view.last_seq_no, std::memory_order_release);
            acks_received.fetch_add(1, std::memory_order_acq_rel);
        }
    }

    void on_itc_message(const EventMessage& /*message*/) override {}

  private:
    // Once publish_after_subscribers_ subscribers are connected, append the live
    // batch to the WAL (exactly once) and wake subscribers to stream it. Records must
    // be in the WAL before notify_record_appended() -- delivery is cursor-based.
    void maybe_publish_live_batch() {
        if (publish_after_subscribers_ <= 0 || published_live_) {
            return;
        }
        if (static_cast<int>(publisher_.subscriber_count()) < publish_after_subscribers_) {
            return;
        }
        published_live_ = true;
        for (int i = 1; i <= live_record_count_; ++i) {
            append_and_notify(i);
        }
    }

    // Append a record (seq_no i, pdu_id NOS) to the WAL and tell the publisher.
    void append_and_notify(int i) {
        append_without_notifying(i);
        publisher_.notify_record_appended(static_cast<int64_t>(i), pubsub_itc_fw_app::NewOrderSingle::message_pdu_id);
    }

    void append_without_notifying(int i) {
        const auto value = static_cast<uint32_t>(i * 100);
        uint8_t payload[sizeof(uint32_t)];
        std::memcpy(payload, &value, sizeof(value));
        wal_.append(static_cast<int64_t>(i), pubsub_itc_fw_app::NewOrderSingle::message_pdu_id, payload, static_cast<int>(sizeof(payload)),
                    static_cast<int64_t>(i) * 1000, 0);
    }

    bool startup_records_are_recovered_ = false;

    int publish_after_subscribers_;
    std::chrono::milliseconds become_leader_after_{0};
    TimerID become_leader_timer_{};
    TimerID append_timer_{};
    int live_record_count_;
    LagOnControlSubscribeFlag lag_on_control_subscribe_;
    int startup_records_;
    int records_after_both_channels_;
    size_t segment_size_;
    bool published_live_ = false;
    bool data_subscribed_ = false;
    bool control_subscribed_ = false;
    bool appended_after_both_ = false;
    std::string wal_directory_;
    Wal wal_;
    TopicPublisher publisher_;
};

// Subscriber-side ApplicationThread: owns a TopicSubscriberChannel
// and delivers received records into a vector for the test to check.
class ChannelSubscriberThread : public ApplicationThread, public TopicSubscriberChannelHost {
  public:
    struct ReceivedRecord {
        int64_t seq_no;
        int16_t pdu_id;
        std::vector<uint8_t> payload;
    };

    std::atomic<bool> all_records_received{false};
    std::atomic<int> records_received{0};
    std::atomic<int> pages_received{0}; // number of TopicPage PDUs seen (batching observable)
    // The newest record number of the publisher's WAL that the pages have said, as the channel keeps it.
    std::atomic<int64_t> publisher_newest_seq_no{0};
    std::atomic<int> not_leader_received{0};
    std::atomic<bool> not_leader_named_a_follower{false};
    std::atomic<bool> connection_lost{false};
    std::vector<ReceivedRecord> received_records;

    // disconnect_when_done: tear the data connection down as soon as the expected count
    // arrives. Left true for tests that just want a clean end. A test that needs the
    // subscriber's final TopicAck to reach the publisher (e.g. F2 WAL truncation) must
    // pass false: with page batching the last records and the completion can land in one
    // reactor turn, and a self-disconnect there would race ahead of the ack send.
    ChannelSubscriberThread(ConstructorToken token, QuillLogger& logger, Reactor& reactor, int expected_record_count,
                            std::string subscriber_id = "test_subscriber", int64_t from_seq_no = 0,
                            DisconnectWhenDoneFlag disconnect_when_done = DisconnectWhenDoneFlag{DisconnectWhenDoneFlag::DoDisconnectWhenDone})
        : ApplicationThread(token, logger, reactor, "ChannelSubscriberThread", ThreadID{1}, make_queue_config(), make_allocator_config("TopicSubPool"),
                            ApplicationThreadConfiguration{})
        , expected_record_count_(expected_record_count)
        , disconnect_when_done_(disconnect_when_done)
        , channel_(*this, std::move(subscriber_id), "orders", from_seq_no, [this](const pubsub_itc_fw::TopicRecordView& record) {
            received_records.push_back({record.seq_no, record.pdu_id, {record.payload.data, record.payload.data + record.payload.size}});
            const int count = records_received.fetch_add(1, std::memory_order_acq_rel) + 1;
            if (count == expected_record_count_) {
                all_records_received.store(true, std::memory_order_release);
                if (disconnect_when_done_ == DisconnectWhenDoneFlag::DoDisconnectWhenDone) {
                    ReactorControlCommand command(ReactorControlCommand::CommandTag::Disconnect);
                    command.connection_id_ = connection_id_;
                    get_reactor().enqueue_control_command(command);
                }
            }
        }) {}

    // TopicSubscriberChannelHost
    void topic_send_subscribe_request(ConnectionID connection_id, const pubsub_itc_fw::TopicSubscribeRequest& request) override {
        send_pdu(connection_id, pubsub_itc_fw::TopicSubscribeRequest::message_pdu_id, 0, request);
    }
    void topic_send_ack(ConnectionID connection_id, const pubsub_itc_fw::TopicAck& ack) override {
        send_pdu(connection_id, pubsub_itc_fw::TopicAck::message_pdu_id, 0, ack);
    }

  protected:
    void on_initial_event() override {
        connect_to_service("publisher");
    }

    void on_connection_established(ConnectionID id) override {
        connection_id_ = id;
        channel_.on_connected(id);
    }

    void on_connection_failed(const std::string& reason) override {
        shutdown("connection failed: " + reason);
    }

    void on_connection_lost(const ConnectionID& /*id*/, const std::string& /*reason*/) override {
        connection_lost.store(true, std::memory_order_release);
        shutdown("connection lost");
    }

    void on_framework_pdu_message(const EventMessage& message) override {
        const uint8_t* payload = message.payload();
        const auto size = static_cast<size_t>(message.payload_size());
        BumpAllocator arena(decode_arena_buffer().data(), decode_arena_buffer().capacity());
        size_t consumed = 0;
        size_t arena_needed = 0;

        if (message.pdu_id() == pubsub_itc_fw::TopicSubscribeAck::message_pdu_id) {
            pubsub_itc_fw::TopicSubscribeAckView view{};
            if (!pubsub_itc_fw::decode(view, payload, size, consumed, arena, arena_needed)) {
                return;
            }
            channel_.on_subscribe_ack(view);
        } else if (message.pdu_id() == pubsub_itc_fw::TopicPage::message_pdu_id) {
            pages_received.fetch_add(1, std::memory_order_acq_rel);
            channel_.on_page(payload, size, arena);
            publisher_newest_seq_no.store(channel_.publisher_newest_seq_no(), std::memory_order_release);
        } else if (message.pdu_id() == pubsub_itc_fw::TopicNotLeader::message_pdu_id) {
            pubsub_itc_fw::TopicNotLeaderView view{};
            if (pubsub_itc_fw::decode(view, payload, size, consumed, arena, arena_needed)) {
                not_leader_named_a_follower.store(view.publisher_role == pubsub_itc_fw::TopicPublisherRole::Follower, std::memory_order_release);
            }
            not_leader_received.fetch_add(1, std::memory_order_acq_rel);
        }
    }

    void on_itc_message(const EventMessage& /*message*/) override {}

  private:
    int expected_record_count_;
    DisconnectWhenDoneFlag disconnect_when_done_;
    ConnectionID connection_id_;
    TopicSubscriberChannel channel_;
};

// A subscriber that opens BOTH the data and control channels --
// two connections to the publisher's single port, distinguished
// by role -- and records data records + control (TopicLagged) signals.
class DualChannelSubscriberThread : public ApplicationThread, public TopicSubscriberChannelHost, public TopicControlChannelHost {
  public:
    struct ReceivedRecord {
        int64_t seq_no;
        int16_t pdu_id;
    };
    struct ReceivedLagged {
        std::string reason;
        int64_t oldest_retained_seq_no;
    };

    std::atomic<bool> all_records_received{false};
    std::atomic<bool> lagged_received{false};
    std::atomic<bool> control_channel_lost{false};
    std::atomic<bool> data_channel_lost{false};
    std::vector<ReceivedRecord> received_records;
    std::vector<ReceivedLagged> received_lagged;

    // subscriber_from_seq_no is the cursor requested on the data channel. suppress_ack
    // makes the subscriber receive records but never ack (a slow/stalled consumer, for
    // the lag policy).
    DualChannelSubscriberThread(
        ConstructorToken token, QuillLogger& logger, Reactor& reactor, const std::string& subscriber_id, int expected_record_count,
        DisconnectDataWhenDoneFlag disconnect_data_when_done = DisconnectDataWhenDoneFlag{DisconnectDataWhenDoneFlag::DoNotDisconnectDataWhenDone},
        SuppressAckFlag suppress_ack = SuppressAckFlag{SuppressAckFlag::DoNotSuppressAck}, int64_t subscriber_from_seq_no = 0)
        : ApplicationThread(token, logger, reactor, "DualChannelSubscriberThread", ThreadID{1}, make_queue_config(), make_allocator_config("DualSubPool"),
                            ApplicationThreadConfiguration{})
        , expected_record_count_(expected_record_count)
        , disconnect_data_when_done_(disconnect_data_when_done)
        , suppress_ack_(suppress_ack)
        , data_channel_(*this, subscriber_id, "orders", subscriber_from_seq_no,
                        [this](const pubsub_itc_fw::TopicRecordView& record) {
                            received_records.push_back({record.seq_no, record.pdu_id});
                            if (static_cast<int>(received_records.size()) == expected_record_count_) {
                                all_records_received.store(true, std::memory_order_release);
                                if (disconnect_data_when_done_ == DisconnectDataWhenDoneFlag::DoDisconnectDataWhenDone) {
                                    ReactorControlCommand command(ReactorControlCommand::CommandTag::Disconnect);
                                    command.connection_id_ = data_connection_id_;
                                    get_reactor().enqueue_control_command(command);
                                }
                            }
                        })
        , control_channel_(*this, subscriber_id, "orders", [this](const std::string& reason, int64_t oldest_retained_seq_no) {
            received_lagged.push_back({reason, oldest_retained_seq_no});
            lagged_received.store(true, std::memory_order_release);
        }) {}

    // TopicSubscriberChannelHost (data)
    void topic_send_subscribe_request(ConnectionID connection_id, const pubsub_itc_fw::TopicSubscribeRequest& request) override {
        send_pdu(connection_id, pubsub_itc_fw::TopicSubscribeRequest::message_pdu_id, 0, request);
    }
    void topic_send_ack(ConnectionID connection_id, const pubsub_itc_fw::TopicAck& ack) override {
        if (suppress_ack_ == SuppressAckFlag::DoSuppressAck) {
            return; // simulate a stalled consumer that never advances its ack cursor
        }
        send_pdu(connection_id, pubsub_itc_fw::TopicAck::message_pdu_id, 0, ack);
    }
    // TopicControlChannelHost (control)
    void topic_control_send_subscribe_request(ConnectionID connection_id, const pubsub_itc_fw::TopicSubscribeRequest& request) override {
        send_pdu(connection_id, pubsub_itc_fw::TopicSubscribeRequest::message_pdu_id, 0, request);
    }

    /// The accepted_from_seq_no the data channel received (for gap-on-resubscribe assertions).
    [[nodiscard]] int64_t data_accepted_from_seq_no() const {
        return data_channel_.accepted_from_seq_no();
    }

    /// The newest record number the publisher's acknowledgement of the data channel's subscription gave; -1 before it.
    std::atomic<int64_t> ack_newest_seq_no{-1};

  protected:
    void on_initial_event() override {
        connect_to_service("publisher_data");
        connect_to_service("publisher_control");
    }

    void on_connection_established(ConnectionID id) override {
        if (id.service_name() == "publisher_control") {
            control_connection_id_ = id;
            control_channel_.on_connected(id);
        } else {
            data_connection_id_ = id;
            data_channel_.on_connected(id);
        }
    }

    void on_connection_failed(const std::string& reason) override {
        shutdown("connection failed: " + reason);
    }

    void on_connection_lost(const ConnectionID& id, const std::string& /*reason*/) override {
        if (id == control_connection_id_) {
            control_channel_lost.store(true, std::memory_order_release);
        } else if (id == data_connection_id_) {
            data_channel_lost.store(true, std::memory_order_release);
        }
    }

    void on_framework_pdu_message(const EventMessage& message) override {
        const ConnectionID connection_id = message.connection_id();
        const uint8_t* payload = message.payload();
        const auto size = static_cast<size_t>(message.payload_size());
        BumpAllocator arena(decode_arena_buffer().data(), decode_arena_buffer().capacity());
        size_t consumed = 0;
        size_t arena_needed = 0;

        if (connection_id == control_connection_id_) {
            if (message.pdu_id() == pubsub_itc_fw::TopicLagged::message_pdu_id) {
                pubsub_itc_fw::TopicLaggedView view{};
                if (pubsub_itc_fw::decode(view, payload, size, consumed, arena, arena_needed)) {
                    control_channel_.on_lagged(view);
                }
            }
            return;
        }

        if (message.pdu_id() == pubsub_itc_fw::TopicSubscribeAck::message_pdu_id) {
            pubsub_itc_fw::TopicSubscribeAckView view{};
            if (pubsub_itc_fw::decode(view, payload, size, consumed, arena, arena_needed)) {
                data_channel_.on_subscribe_ack(view);
                ack_newest_seq_no.store(view.newest_seq_no, std::memory_order_release);
            }
        } else if (message.pdu_id() == pubsub_itc_fw::TopicPage::message_pdu_id) {
            data_channel_.on_page(payload, size, arena);
        }
    }

    void on_itc_message(const EventMessage& /*message*/) override {}

  private:
    int expected_record_count_;
    DisconnectDataWhenDoneFlag disconnect_data_when_done_;
    SuppressAckFlag suppress_ack_;
    ConnectionID data_connection_id_;
    ConnectionID control_connection_id_;
    TopicSubscriberChannel data_channel_;
    TopicControlChannel control_channel_;
};

// Subscriber built on the framework's TopicSubscriberThread base. It overrides only
// on_pubsub_message and captures each delivered record, proving records reach the
// application through on_pubsub_message rather than a hand-written PDU handler.
class CapturingSubscriberThread : public TopicSubscriberThread {
  public:
    struct ReceivedRecord {
        int64_t seq_no;
        int16_t pdu_id;
        std::vector<uint8_t> payload;
    };

    std::atomic<bool> all_records_received{false};
    std::atomic<int> records_received{0};
    std::vector<ReceivedRecord> received_records;

    CapturingSubscriberThread(ConstructorToken token, QuillLogger& logger, Reactor& reactor, int expected_record_count, std::string subscriber_id = "capturing",
                              int64_t from_seq_no = 0, std::vector<std::string> publisher_services = {"publisher"},
                              int ack_interval = TopicSubscriberChannel::default_ack_interval)
        : TopicSubscriberThread(token, logger, reactor, "CapturingSubscriberThread", ThreadID{1}, make_queue_config(), make_allocator_config("CapSubPool"),
                                ApplicationThreadConfiguration{}, std::move(publisher_services), std::move(subscriber_id), "orders", from_seq_no, ack_interval)
        , expected_record_count_(expected_record_count) {}

    // The sequence number of the last record delivered, read once the thread has stopped or every record has arrived.
    [[nodiscard]] int64_t applied_through() const {
        return last_applied_seq_no();
    }

  protected:
    void on_pubsub_message(const EventMessage& message) override {
        received_records.push_back({message.seq_no(), message.pdu_id(), {message.payload(), message.payload() + message.payload_size()}});
        const int count = records_received.fetch_add(1, std::memory_order_acq_rel) + 1;
        if (count == expected_record_count_) {
            all_records_received.store(true, std::memory_order_release);
        }
    }

  private:
    int expected_record_count_;
};

// A subscriber that also connects to a service that is not one of its topic's publishers, "other", and asks it for the
// same topic itself. What arrives on that connection is the derived thread's, through the on_other_ functions, and is
// never delivered as the topic's records.
class SubscriberWithAnotherConnection : public CapturingSubscriberThread {
  public:
    std::atomic<int> other_connections_established{0};
    std::atomic<int> other_messages{0};
    std::atomic<int> other_connections_lost{0};

    SubscriberWithAnotherConnection(ConstructorToken token, QuillLogger& logger, Reactor& reactor, int expected_record_count)
        : CapturingSubscriberThread(token, logger, reactor, expected_record_count) {}

  protected:
    void on_started() override {
        connect_to_service("other");
    }

    void on_other_connection_established(ConnectionID id) override {
        other_connections_established.fetch_add(1, std::memory_order_acq_rel);
        pubsub_itc_fw::TopicSubscribeRequest request{};
        request.subscriber_id = "other_subscriber";
        request.topic_name = "orders";
        request.from_seq_no = 0;
        request.role = pubsub_itc_fw::TopicChannelRole::Data;
        send_pdu(id, pubsub_itc_fw::TopicSubscribeRequest::message_pdu_id, 0, request);
    }

    void on_other_framework_pdu_message(const EventMessage& message) override {
        other_messages.fetch_add(1, std::memory_order_acq_rel);
        release_pdu_payload(message);
    }

    void on_other_connection_lost([[maybe_unused]] const ConnectionID& id, [[maybe_unused]] const std::string& reason) override {
        other_connections_lost.fetch_add(1, std::memory_order_acq_rel);
    }
};

// Subscriber built on TopicSubscriberThread that overrides on_topic_record, to capture who each record concerns as well
// as its message.
class IdentityCapturingSubscriberThread : public TopicSubscriberThread {
  public:
    struct ReceivedRecord {
        int64_t seq_no;
        std::vector<uint8_t> payload;
        bool has_sender_comp_id;
        std::string sender_comp_id;
        bool has_origin_gateway_id;
        int16_t origin_gateway_id;
        bool poss_resend;
    };

    std::atomic<bool> all_records_received{false};
    std::vector<ReceivedRecord> received_records;

    IdentityCapturingSubscriberThread(ConstructorToken token, QuillLogger& logger, Reactor& reactor, int expected_record_count)
        : TopicSubscriberThread(token, logger, reactor, "IdentityCapturingSubscriberThread", ThreadID{1}, make_queue_config(),
                                make_allocator_config("IdentitySubPool"), ApplicationThreadConfiguration{}, {"publisher"}, "identity_capturing", "orders", 0)
        , expected_record_count_(expected_record_count) {}

  protected:
    void on_topic_record(const pubsub_itc_fw::TopicRecordView& record) override {
        received_records.push_back({record.seq_no,
                                    {record.payload.data, record.payload.data + record.payload.size},
                                    record.has_sender_comp_id,
                                    std::string(record.sender_comp_id),
                                    record.has_origin_gateway_id,
                                    record.origin_gateway_id,
                                    record.poss_resend});
        if (static_cast<int>(received_records.size()) == expected_record_count_) {
            all_records_received.store(true, std::memory_order_release);
        }
    }

  private:
    int expected_record_count_;
};

// A subscriber that does what the order activity recorder has to do: it says itself what it has finished with, stops and
// restarts reading, and asks for records again. The test thread tells it what to do through the atomics, which it looks at
// every millisecond, so that every call is made on the subscriber's own thread. Each publisher connection is limited to 64
// messages waiting, as the order activity recorder's are.
class RecorderLikeSubscriberThread : public TopicSubscriberThread {
  public:
    static constexpr int64_t no_request = -1;

    std::atomic<int64_t> finish_request{no_request};
    std::atomic<int64_t> ask_again_request{no_request};
    std::atomic<bool> pause_wanted{false};
    std::atomic<bool> paused{false};
    std::atomic<int> connections_made{0};
    std::atomic<int64_t> last_delivered{0};
    // How many pages were waiting in this thread's queue when ask_again_at() took effect.
    std::atomic<int64_t> pages_waiting_when_asked_again{0};

    RecorderLikeSubscriberThread(ConstructorToken token, QuillLogger& logger, Reactor& reactor, std::vector<std::string> publisher_services)
        : TopicSubscriberThread(token, logger, reactor, "RecorderLikeSubscriberThread", ThreadID{1}, make_queue_config(),
                                make_allocator_config("RecorderLikePool"), ApplicationThreadConfiguration{}, std::move(publisher_services), "recorder_like",
                                "orders", 0, TopicSubscriberChannel::default_ack_interval, TopicAcknowledgeWhen::Finished) {}

    // While the record @p at is being delivered for the first time, waits until pages are in the thread's queue behind it,
    // then asks for the records after @p after again. Called before the reactor runs.
    void ask_again_at(int64_t at, int64_t after) {
        ask_again_at_ = at;
        ask_again_after_record_ = after;
    }

    // Every record delivered, in order. Read once the thread has stopped.
    std::vector<int64_t> delivered;

  protected:
    void on_started() override {
        if (pause_wanted.load(std::memory_order_acquire)) {
            pause_topic();
            paused.store(topic_is_paused(), std::memory_order_release);
        }
        timer_ = create_timer(TimerType(TimerType::Recurring));
        start_timer(timer_, std::chrono::milliseconds{1});
    }

    void on_connection_established(ConnectionID id) override {
        TopicSubscriberThread::on_connection_established(id);
        limit_messages_waiting(id, 64);
        connections_made.fetch_add(1, std::memory_order_acq_rel);
    }

    void on_timer_event(TimerID id) override {
        if (id != timer_) {
            return;
        }
        const bool wanted = pause_wanted.load(std::memory_order_acquire);
        if (wanted != topic_is_paused()) {
            if (wanted) {
                pause_topic();
            } else {
                resume_topic();
            }
            paused.store(wanted, std::memory_order_release);
        }
        const int64_t finish = finish_request.exchange(no_request, std::memory_order_acq_rel);
        if (finish != no_request) {
            finish_through(finish);
        }
        const int64_t ask_again = ask_again_request.exchange(no_request, std::memory_order_acq_rel);
        if (ask_again != no_request) {
            ask_again_after(ask_again);
        }
    }

    void on_framework_pdu_message(const EventMessage& message) override {
        serving_ = message.connection_id();
        TopicSubscriberThread::on_framework_pdu_message(message);
    }

    void on_topic_record(const pubsub_itc_fw::TopicRecordView& record) override {
        delivered.push_back(record.seq_no);
        last_delivered.store(record.seq_no, std::memory_order_release);
        if (record.seq_no == ask_again_at_) {
            ask_again_at_ = no_request;
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
            while (messages_waiting(serving_) < 8 && std::chrono::steady_clock::now() < deadline) {
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
            pages_waiting_when_asked_again.store(messages_waiting(serving_), std::memory_order_release);
            ask_again_after(ask_again_after_record_);
        }
    }

  private:
    int64_t ask_again_at_ = no_request;
    int64_t ask_again_after_record_ = 0;
    TimerID timer_{};
    ConnectionID serving_;
};

// The numbers first to last, in order.
std::vector<int64_t> numbers(int64_t first, int64_t last) {
    std::vector<int64_t> result;
    for (int64_t number = first; number <= last; ++number) {
        result.push_back(number);
    }
    return result;
}

// Test fixture
class TopicPubSubTest : public ::testing::Test {
  protected:
    void SetUp() override {
        logger_ = std::make_unique<LoggerWithSink>();
        wal_dir_ = pubsub_itc_fw::tests_common::make_scratch_directory("topic_pubsub_test");
    }

    void TearDown() override {
        std::filesystem::remove_all(wal_dir_);
        logger_.reset();
    }

    static bool wait_for(const std::function<bool()>& pred, int timeout_ms = 5000) {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
        while (!pred()) {
            if (std::chrono::steady_clock::now() > deadline) {
                return false;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        return true;
    }

    static ReactorConfiguration make_reactor_config() {
        ReactorConfiguration configuration{};
        configuration.inactivity_check_interval_ = std::chrono::milliseconds(100);
        configuration.init_phase_timeout_ = std::chrono::milliseconds(5000);
        configuration.shutdown_timeout_ = std::chrono::milliseconds(1000);
        configuration.connect_timeout = std::chrono::milliseconds(2000);
        return configuration;
    }

    // One WAL record for the "orders" topic, as Wal::append stores it (WalEntryContents.hpp),
    // holding a four-byte payload.
    static std::vector<uint8_t> encode_wal_record(int i) {
        std::vector<uint8_t> buffer(wal_entry_header_size + sizeof(uint32_t));
        const int64_t wall_time_ns = static_cast<int64_t>(i) * 1000;
        const int16_t pdu_id = pubsub_itc_fw_app::NewOrderSingle::message_pdu_id;
        const auto payload = static_cast<uint32_t>(i * 100);
        write_wal_entry_header(buffer.data(), wall_time_ns, 0, pdu_id);
        std::memcpy(buffer.data() + wal_entry_header_size, &payload, sizeof(payload));
        return buffer;
    }

    // Create/overwrite the WAL with records seq_no 1..count.
    void write_topic_wal_records(int count) {
        WalWriter writer;
        writer.open(wal_dir_, wal_segment_size, {0, 0});
        for (int i = 1; i <= count; ++i) {
            const std::vector<uint8_t> buffer = encode_wal_record(i);
            writer.append(static_cast<int64_t>(i), buffer.data(), buffer.size());
        }
    }

    // A test publisher on its own reactor and thread, listening on a port the system chooses.
    struct RunningPublisher {
        std::unique_ptr<Reactor> reactor;
        std::shared_ptr<TopicPublisherThread> thread;
        std::unique_ptr<ThreadWithJoinTimeout> runner;

        [[nodiscard]] uint16_t port() const {
            return reactor->get_inbound_listener_port(0);
        }

        void stop() {
            if (runner == nullptr) {
                return;
            }
            reactor->shutdown("test complete");
            if (runner->joinable()) {
                runner->join();
            }
            runner.reset();
            // A stopped reactor closes its connections only when it is destroyed, so the peers learn of the loss then.
            reactor.reset();
        }
    };

    // Starts a publisher of the WAL in @p wal_directory. A follower answers subscriptions with TopicNotLeader, and, given
    // @p leads_after, becomes the leader that long after it starts.
    RunningPublisher start_publisher(const std::string& wal_directory, bool follower = false, std::chrono::milliseconds leads_after = {},
                                     size_t segment_size = wal_segment_size) {
        RunningPublisher publisher;
        publisher.reactor = std::make_unique<Reactor>(make_reactor_config(), publisher_registry_, logger_->logger);
        publisher.reactor->register_inbound_listener(NetworkEndpointConfiguration{"127.0.0.1", 0}, ThreadID{2});
        publisher.thread = ApplicationThread::create<TopicPublisherThread>(logger_->logger, *publisher.reactor, wal_directory, 0, 0,
                                                                           LagOnControlSubscribeFlag{LagOnControlSubscribeFlag::DoNotLagOnControlSubscribe}, 0,
                                                                           0, 0, segment_size);
        if (follower) {
            publisher.thread->start_as_follower();
        }
        if (leads_after.count() > 0) {
            publisher.thread->become_leader_after(leads_after);
        }
        publisher.reactor->register_thread(publisher.thread);
        Reactor& reactor = *publisher.reactor;
        publisher.runner = std::make_unique<ThreadWithJoinTimeout>([&reactor]() { reactor.run(); });
        EXPECT_TRUE(wait_for([&reactor]() { return reactor.is_initialized(); })) << "a publisher's reactor did not initialize";
        return publisher;
    }

    // Writes records 1 to @p count for the "orders" topic into the WAL in @p directory.
    static void write_records_into(const std::string& directory, int count) {
        WalWriter writer;
        writer.open(directory, wal_segment_size, {0, 0});
        for (int i = 1; i <= count; ++i) {
            const std::vector<uint8_t> buffer = encode_wal_record(i);
            writer.append(static_cast<int64_t>(i), buffer.data(), buffer.size());
        }
    }

    // Writes records 1 to @p count, each with a message of 1,000 bytes, so that a few tens of thousands of them are more than
    // the sockets between a publisher and a subscriber can hold.
    static void write_large_records_into(const std::string& directory, int count) {
        std::vector<uint8_t> buffer(wal_entry_header_size + 1000);
        WalWriter writer;
        writer.open(directory, large_records_segment_size, {0, 0});
        for (int i = 1; i <= count; ++i) {
            write_wal_entry_header(buffer.data(), static_cast<int64_t>(i) * 1000, 0, pubsub_itc_fw_app::NewOrderSingle::message_pdu_id);
            writer.append(static_cast<int64_t>(i), buffer.data(), buffer.size());
        }
    }

    // A RecorderLikeSubscriberThread on a reactor of its own, connected to the publishers on the ports given.
    struct RunningRecorder {
        std::unique_ptr<ServiceRegistry> registry;
        std::unique_ptr<Reactor> reactor;
        std::shared_ptr<RecorderLikeSubscriberThread> thread;
        std::unique_ptr<ThreadWithJoinTimeout> runner;

        void start() {
            Reactor& running = *reactor;
            runner = std::make_unique<ThreadWithJoinTimeout>([&running]() { running.run(); });
        }

        void stop() {
            reactor->shutdown("test complete");
            if (runner->joinable()) {
                runner->join();
            }
        }
    };

    RunningRecorder make_recorder(const std::vector<uint16_t>& ports) {
        RunningRecorder recorder;
        recorder.registry = std::make_unique<ServiceRegistry>();
        std::vector<std::string> services;
        for (size_t i = 0; i < ports.size(); ++i) {
            services.push_back("publisher" + std::to_string(i));
            recorder.registry->add(services.back(), NetworkEndpointConfiguration{"127.0.0.1", ports[i]}, NetworkEndpointConfiguration{});
        }
        recorder.reactor = std::make_unique<Reactor>(make_reactor_config(), *recorder.registry, logger_->logger);
        recorder.thread = ApplicationThread::create<RecorderLikeSubscriberThread>(logger_->logger, *recorder.reactor, services);
        recorder.reactor->register_thread(recorder.thread);
        return recorder;
    }

    // Waits until @p value has not changed for half a second, and returns it.
    template <typename Number> static Number wait_until_steady(const std::atomic<Number>& value) {
        Number last = value.load(std::memory_order_acquire);
        auto changed_at = std::chrono::steady_clock::now();
        while (std::chrono::steady_clock::now() - changed_at < std::chrono::milliseconds(500)) {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
            const Number now = value.load(std::memory_order_acquire);
            if (now != last) {
                last = now;
                changed_at = std::chrono::steady_clock::now();
            }
        }
        return last;
    }

    std::unique_ptr<LoggerWithSink> logger_;
    std::string wal_dir_;
    const ServiceRegistry publisher_registry_;
};

// Test 1: one publisher, one subscriber, three replayed records
// received in seq_no order with correct payloads.
TEST_F(TopicPubSubTest, SingleSubscriberReceivesReplayedRecordsInOrder) {
    static constexpr int record_count = 3;
    write_topic_wal_records(record_count);

    // --- Publisher side ---
    const ServiceRegistry publisher_registry;
    auto publisher_reactor = std::make_unique<Reactor>(make_reactor_config(), publisher_registry, logger_->logger);
    publisher_reactor->register_inbound_listener(NetworkEndpointConfiguration{"127.0.0.1", 0}, ThreadID{2});

    auto publisher_thread = ApplicationThread::create<TopicPublisherThread>(logger_->logger, *publisher_reactor, wal_dir_);
    publisher_reactor->register_thread(publisher_thread);

    ThreadWithJoinTimeout publisher_reactor_thread([&]() { publisher_reactor->run(); });

    ASSERT_TRUE(wait_for([&]() { return publisher_reactor->is_initialized(); })) << "Publisher reactor did not initialize";

    const uint16_t listen_port = publisher_reactor->get_inbound_listener_port(0);
    ASSERT_NE(listen_port, 0U);

    // --- Subscriber side ---
    ServiceRegistry subscriber_registry;
    subscriber_registry.add("publisher", NetworkEndpointConfiguration{"127.0.0.1", listen_port}, NetworkEndpointConfiguration{});

    auto subscriber_reactor = std::make_unique<Reactor>(make_reactor_config(), subscriber_registry, logger_->logger);
    auto subscriber_thread = ApplicationThread::create<ChannelSubscriberThread>(logger_->logger, *subscriber_reactor, record_count);
    subscriber_reactor->register_thread(subscriber_thread);

    ThreadWithJoinTimeout subscriber_reactor_thread([&]() { subscriber_reactor->run(); });

    // --- Wait for all records to arrive ---
    EXPECT_TRUE(wait_for([&]() { return subscriber_thread->all_records_received.load(std::memory_order_acquire); }))
        << "Subscriber did not receive all TopicPage records";

    // --- Verify records received in order with correct field values ---
    ASSERT_EQ(static_cast<int>(subscriber_thread->received_records.size()), record_count);
    for (int i = 0; i < record_count; ++i) {
        const auto& rec = subscriber_thread->received_records[static_cast<size_t>(i)];
        EXPECT_EQ(rec.seq_no, i + 1) << "Wrong seq_no at index " << i;
        EXPECT_EQ(rec.pdu_id, pubsub_itc_fw_app::NewOrderSingle::message_pdu_id) << "Wrong pdu_id at index " << i;
        ASSERT_EQ(rec.payload.size(), sizeof(uint32_t));
        uint32_t value{};
        std::memcpy(&value, rec.payload.data(), sizeof(value));
        EXPECT_EQ(value, static_cast<uint32_t>((i + 1) * 100)) << "Wrong payload at index " << i;
    }

    // --- Shutdown ---
    subscriber_reactor->shutdown("test complete");
    publisher_reactor->shutdown("test complete");

    if (subscriber_reactor_thread.joinable()) {
        subscriber_reactor_thread.join();
    }
    if (publisher_reactor_thread.joinable()) {
        publisher_reactor_thread.join();
    }
}

// A publisher that is not the leader answers a subscription with TopicNotLeader, naming itself a follower, and the
// subscriber receives it rather than having its connection closed by its own reader.
TEST_F(TopicPubSubTest, AFollowerPublisherAnswersASubscriptionWithTopicNotLeader) {
    write_topic_wal_records(3);

    const ServiceRegistry publisher_registry;
    auto publisher_reactor = std::make_unique<Reactor>(make_reactor_config(), publisher_registry, logger_->logger);
    publisher_reactor->register_inbound_listener(NetworkEndpointConfiguration{"127.0.0.1", 0}, ThreadID{2});
    auto publisher_thread = ApplicationThread::create<TopicPublisherThread>(logger_->logger, *publisher_reactor, wal_dir_);
    publisher_thread->start_as_follower();
    publisher_reactor->register_thread(publisher_thread);
    ThreadWithJoinTimeout publisher_reactor_thread([&]() { publisher_reactor->run(); });
    ASSERT_TRUE(wait_for([&]() { return publisher_reactor->is_initialized(); })) << "Publisher reactor did not initialize";

    ServiceRegistry subscriber_registry;
    subscriber_registry.add("publisher", NetworkEndpointConfiguration{"127.0.0.1", publisher_reactor->get_inbound_listener_port(0)},
                            NetworkEndpointConfiguration{});
    auto subscriber_reactor = std::make_unique<Reactor>(make_reactor_config(), subscriber_registry, logger_->logger);
    auto subscriber_thread = ApplicationThread::create<ChannelSubscriberThread>(logger_->logger, *subscriber_reactor, 3);
    subscriber_reactor->register_thread(subscriber_thread);
    ThreadWithJoinTimeout subscriber_reactor_thread([&]() { subscriber_reactor->run(); });

    EXPECT_TRUE(wait_for([&]() { return subscriber_thread->not_leader_received.load(std::memory_order_acquire) > 0; }))
        << "the subscriber never received TopicNotLeader";
    EXPECT_TRUE(subscriber_thread->not_leader_named_a_follower.load(std::memory_order_acquire));
    // The follower keeps the connection and the request, so the subscriber is neither disconnected nor refused again: no
    // connection is opened or closed while the publishers keep their roles (docs/bug_list.md, BUG-0268). The wait is longer
    // than the reactor's retry interval, so a closed connection would have been made again and refused a second time.
    std::this_thread::sleep_for(std::chrono::milliseconds(2500));
    EXPECT_FALSE(subscriber_thread->connection_lost.load(std::memory_order_acquire)) << "the follower closed the connection";
    EXPECT_EQ(subscriber_thread->not_leader_received.load(std::memory_order_acquire), 1);
    EXPECT_EQ(subscriber_thread->records_received.load(std::memory_order_acquire), 0) << "a follower sent records";

    subscriber_reactor->shutdown("test complete");
    publisher_reactor->shutdown("test complete");
    if (subscriber_reactor_thread.joinable()) {
        subscriber_reactor_thread.join();
    }
    if (publisher_reactor_thread.joinable()) {
        publisher_reactor_thread.join();
    }
}

// A subscriber refused by a follower is served by that publisher, on the same connection, as soon as it becomes the leader:
// the publisher kept the request (docs/bug_list.md, BUG-0268).
TEST_F(TopicPubSubTest, ASubscriberWaitingOnAFollowerIsServedWhenItBecomesTheLeader) {
    write_topic_wal_records(3);

    const ServiceRegistry publisher_registry;
    auto publisher_reactor = std::make_unique<Reactor>(make_reactor_config(), publisher_registry, logger_->logger);
    publisher_reactor->register_inbound_listener(NetworkEndpointConfiguration{"127.0.0.1", 0}, ThreadID{2});
    auto publisher_thread = ApplicationThread::create<TopicPublisherThread>(logger_->logger, *publisher_reactor, wal_dir_);
    publisher_thread->start_as_follower();
    publisher_thread->become_leader_after(std::chrono::milliseconds(500));
    publisher_reactor->register_thread(publisher_thread);
    ThreadWithJoinTimeout publisher_reactor_thread([&]() { publisher_reactor->run(); });
    ASSERT_TRUE(wait_for([&]() { return publisher_reactor->is_initialized(); })) << "Publisher reactor did not initialize";

    ServiceRegistry subscriber_registry;
    subscriber_registry.add("publisher", NetworkEndpointConfiguration{"127.0.0.1", publisher_reactor->get_inbound_listener_port(0)},
                            NetworkEndpointConfiguration{});
    auto subscriber_reactor = std::make_unique<Reactor>(make_reactor_config(), subscriber_registry, logger_->logger);
    auto subscriber_thread = ApplicationThread::create<ChannelSubscriberThread>(logger_->logger, *subscriber_reactor, 3);
    subscriber_reactor->register_thread(subscriber_thread);
    ThreadWithJoinTimeout subscriber_reactor_thread([&]() { subscriber_reactor->run(); });

    EXPECT_TRUE(wait_for([&]() { return subscriber_thread->records_received.load(std::memory_order_acquire) == 3; }))
        << "the waiting subscriber was not served when the publisher became the leader";
    EXPECT_EQ(subscriber_thread->not_leader_received.load(std::memory_order_acquire), 1);
    EXPECT_FALSE(subscriber_thread->connection_lost.load(std::memory_order_acquire) && subscriber_thread->records_received.load(std::memory_order_acquire) < 3)
        << "the connection was lost before the records arrived";

    subscriber_reactor->shutdown("test complete");
    publisher_reactor->shutdown("test complete");
    if (subscriber_reactor_thread.joinable()) {
        subscriber_reactor_thread.join();
    }
    if (publisher_reactor_thread.joinable()) {
        publisher_reactor_thread.join();
    }
}

// Test 2: two subscribers both receive every live-published
// record (fanout via TopicPublisher::publish()).
TEST_F(TopicPubSubTest, TwoSubscribersReceiveLiveFanout) {
    static constexpr int record_count = 3;
    // No pre-populated WAL: the publisher opens its own Wal and appends the records
    // live once both subscribers are connected.

    // --- Publisher: publish the batch once both subscribers have subscribed ---
    const ServiceRegistry publisher_registry;
    auto publisher_reactor = std::make_unique<Reactor>(make_reactor_config(), publisher_registry, logger_->logger);
    publisher_reactor->register_inbound_listener(NetworkEndpointConfiguration{"127.0.0.1", 0}, ThreadID{2});
    auto publisher_thread = ApplicationThread::create<TopicPublisherThread>(logger_->logger, *publisher_reactor, wal_dir_, 2, record_count);
    publisher_reactor->register_thread(publisher_thread);
    ThreadWithJoinTimeout publisher_reactor_thread([&]() { publisher_reactor->run(); });
    ASSERT_TRUE(wait_for([&]() { return publisher_reactor->is_initialized(); })) << "Publisher reactor did not initialize";
    const uint16_t listen_port = publisher_reactor->get_inbound_listener_port(0);
    ASSERT_NE(listen_port, 0U);

    // --- Two subscribers with distinct ids. Distinct ids matter: the registry's
    //     orphan pre-emption would otherwise make one displace the other. ---
    ServiceRegistry registry_a;
    registry_a.add("publisher", NetworkEndpointConfiguration{"127.0.0.1", listen_port}, NetworkEndpointConfiguration{});
    auto reactor_a = std::make_unique<Reactor>(make_reactor_config(), registry_a, logger_->logger);
    auto sub_a = ApplicationThread::create<ChannelSubscriberThread>(logger_->logger, *reactor_a, record_count, "sub_a", 0);
    reactor_a->register_thread(sub_a);
    ThreadWithJoinTimeout reactor_a_thread([&]() { reactor_a->run(); });

    ServiceRegistry registry_b;
    registry_b.add("publisher", NetworkEndpointConfiguration{"127.0.0.1", listen_port}, NetworkEndpointConfiguration{});
    auto reactor_b = std::make_unique<Reactor>(make_reactor_config(), registry_b, logger_->logger);
    auto sub_b = ApplicationThread::create<ChannelSubscriberThread>(logger_->logger, *reactor_b, record_count, "sub_b", 0);
    reactor_b->register_thread(sub_b);
    ThreadWithJoinTimeout reactor_b_thread([&]() { reactor_b->run(); });

    EXPECT_TRUE(wait_for([&]() { return sub_a->all_records_received.load(std::memory_order_acquire); })) << "sub_a incomplete";
    EXPECT_TRUE(wait_for([&]() { return sub_b->all_records_received.load(std::memory_order_acquire); })) << "sub_b incomplete";

    // --- Both subscribers saw every live record, in order ---
    for (auto* subscriber : {sub_a.get(), sub_b.get()}) {
        ASSERT_EQ(static_cast<int>(subscriber->received_records.size()), record_count);
        // The publisher appended the records itself, so its pages say the newest it appended.
        EXPECT_EQ(subscriber->publisher_newest_seq_no.load(), record_count) << "the pages did not say the publisher's newest record";
        for (int i = 0; i < record_count; ++i) {
            const auto& rec = subscriber->received_records[static_cast<size_t>(i)];
            EXPECT_EQ(rec.seq_no, i + 1);
            EXPECT_EQ(rec.pdu_id, pubsub_itc_fw_app::NewOrderSingle::message_pdu_id);
            ASSERT_EQ(rec.payload.size(), sizeof(uint32_t));
            uint32_t value{};
            std::memcpy(&value, rec.payload.data(), sizeof(value));
            EXPECT_EQ(value, static_cast<uint32_t>((i + 1) * 100));
        }
    }

    reactor_a->shutdown("test complete");
    reactor_b->shutdown("test complete");
    publisher_reactor->shutdown("test complete");
    if (reactor_a_thread.joinable()) {
        reactor_a_thread.join();
    }
    if (reactor_b_thread.joinable()) {
        reactor_b_thread.join();
    }
    if (publisher_reactor_thread.joinable()) {
        publisher_reactor_thread.join();
    }
}

// Test 3: two subscribers subscribing from different cursors get
// different replay sets -- each subscriber's cursor is independent.
TEST_F(TopicPubSubTest, TwoSubscribersHaveIndependentCursors) {
    write_topic_wal_records(3); // records with seq_no 1, 2, 3

    // --- Publisher (replay only; no live publish) ---
    const ServiceRegistry publisher_registry;
    auto publisher_reactor = std::make_unique<Reactor>(make_reactor_config(), publisher_registry, logger_->logger);
    publisher_reactor->register_inbound_listener(NetworkEndpointConfiguration{"127.0.0.1", 0}, ThreadID{2});
    auto publisher_thread = ApplicationThread::create<TopicPublisherThread>(logger_->logger, *publisher_reactor, wal_dir_);
    publisher_reactor->register_thread(publisher_thread);
    ThreadWithJoinTimeout publisher_reactor_thread([&]() { publisher_reactor->run(); });
    ASSERT_TRUE(wait_for([&]() { return publisher_reactor->is_initialized(); })) << "Publisher reactor did not initialize";
    const uint16_t listen_port = publisher_reactor->get_inbound_listener_port(0);
    ASSERT_NE(listen_port, 0U);

    // --- sub_a subscribes from 0 (expects 1,2,3); sub_b from 1 (expects 2,3) ---
    ServiceRegistry registry_a;
    registry_a.add("publisher", NetworkEndpointConfiguration{"127.0.0.1", listen_port}, NetworkEndpointConfiguration{});
    auto reactor_a = std::make_unique<Reactor>(make_reactor_config(), registry_a, logger_->logger);
    auto sub_a = ApplicationThread::create<ChannelSubscriberThread>(logger_->logger, *reactor_a, 3, "sub_a", 0);
    reactor_a->register_thread(sub_a);
    ThreadWithJoinTimeout reactor_a_thread([&]() { reactor_a->run(); });

    ServiceRegistry registry_b;
    registry_b.add("publisher", NetworkEndpointConfiguration{"127.0.0.1", listen_port}, NetworkEndpointConfiguration{});
    auto reactor_b = std::make_unique<Reactor>(make_reactor_config(), registry_b, logger_->logger);
    auto sub_b = ApplicationThread::create<ChannelSubscriberThread>(logger_->logger, *reactor_b, 2, "sub_b", 1);
    reactor_b->register_thread(sub_b);
    ThreadWithJoinTimeout reactor_b_thread([&]() { reactor_b->run(); });

    EXPECT_TRUE(wait_for([&]() { return sub_a->all_records_received.load(std::memory_order_acquire); })) << "sub_a incomplete";
    EXPECT_TRUE(wait_for([&]() { return sub_b->all_records_received.load(std::memory_order_acquire); })) << "sub_b incomplete";

    // sub_a from cursor 0 -> seq_nos 1, 2, 3
    ASSERT_EQ(static_cast<int>(sub_a->received_records.size()), 3);
    EXPECT_EQ(sub_a->received_records[0].seq_no, 1);
    EXPECT_EQ(sub_a->received_records[1].seq_no, 2);
    EXPECT_EQ(sub_a->received_records[2].seq_no, 3);

    // sub_b from cursor 1 -> seq_nos 2, 3 only
    ASSERT_EQ(static_cast<int>(sub_b->received_records.size()), 2);
    EXPECT_EQ(sub_b->received_records[0].seq_no, 2);
    EXPECT_EQ(sub_b->received_records[1].seq_no, 3);

    reactor_a->shutdown("test complete");
    reactor_b->shutdown("test complete");
    publisher_reactor->shutdown("test complete");
    if (reactor_a_thread.joinable()) {
        reactor_a_thread.join();
    }
    if (reactor_b_thread.joinable()) {
        reactor_b_thread.join();
    }
    if (publisher_reactor_thread.joinable()) {
        publisher_reactor_thread.join();
    }
}

// Test 4: a subscriber that disconnects mid-stream and reconnects
// resumes exactly at its cursor -- no gap and no duplicate at the seam.
// Same subscriber_id across both sessions (one logical subscriber).
TEST_F(TopicPubSubTest, SubscriberReconnectResumesFromCursorWithoutGap) {
    // Two records exist when session 1 runs; three more are appended before the
    // reconnect. (Replay currently bursts all matching records, so each session
    // must consume exactly what its cursor makes available -- hence appending the
    // new records only after session 1 has finished.)
    write_topic_wal_records(2); // records with seq_no 1, 2

    // --- Publisher stays up across both subscriber sessions ---
    const ServiceRegistry publisher_registry;
    auto publisher_reactor = std::make_unique<Reactor>(make_reactor_config(), publisher_registry, logger_->logger);
    publisher_reactor->register_inbound_listener(NetworkEndpointConfiguration{"127.0.0.1", 0}, ThreadID{2});
    auto publisher_thread = ApplicationThread::create<TopicPublisherThread>(logger_->logger, *publisher_reactor, wal_dir_);
    publisher_reactor->register_thread(publisher_thread);
    ThreadWithJoinTimeout publisher_reactor_thread([&]() { publisher_reactor->run(); });
    ASSERT_TRUE(wait_for([&]() { return publisher_reactor->is_initialized(); })) << "Publisher reactor did not initialize";
    const uint16_t listen_port = publisher_reactor->get_inbound_listener_port(0);
    ASSERT_NE(listen_port, 0U);

    ServiceRegistry subscriber_registry;
    subscriber_registry.add("publisher", NetworkEndpointConfiguration{"127.0.0.1", listen_port}, NetworkEndpointConfiguration{});

    // --- Session 1: subscribe from 0, take 2 records, then disconnect ---
    auto reactor_1 = std::make_unique<Reactor>(make_reactor_config(), subscriber_registry, logger_->logger);
    auto session_1 = ApplicationThread::create<ChannelSubscriberThread>(logger_->logger, *reactor_1, 2, "sub", 0);
    reactor_1->register_thread(session_1);
    ThreadWithJoinTimeout reactor_1_thread([&]() { reactor_1->run(); });
    EXPECT_TRUE(wait_for([&]() { return session_1->all_records_received.load(std::memory_order_acquire); })) << "session 1 incomplete";
    reactor_1->shutdown("session 1 complete");
    if (reactor_1_thread.joinable()) {
        reactor_1_thread.join();
    }

    ASSERT_EQ(static_cast<int>(session_1->received_records.size()), 2);
    const int64_t resume_cursor = session_1->received_records.back().seq_no; // the cursor a real client would persist (== 2)

    // --- New records arrive while the subscriber is away ---
    publisher_thread->append_after.store(2, std::memory_order_relaxed);
    publisher_thread->append_through.store(5, std::memory_order_release);
    ASSERT_TRUE(wait_for([&]() { return publisher_thread->appended_through.load(std::memory_order_acquire) == 5; })) << "the new records were not written";

    // --- Session 2: same subscriber id, resume from the cursor, take the rest ---
    auto reactor_2 = std::make_unique<Reactor>(make_reactor_config(), subscriber_registry, logger_->logger);
    auto session_2 = ApplicationThread::create<ChannelSubscriberThread>(logger_->logger, *reactor_2, 3, "sub", resume_cursor);
    reactor_2->register_thread(session_2);
    ThreadWithJoinTimeout reactor_2_thread([&]() { reactor_2->run(); });
    EXPECT_TRUE(wait_for([&]() { return session_2->all_records_received.load(std::memory_order_acquire); })) << "session 2 incomplete";
    reactor_2->shutdown("session 2 complete");
    if (reactor_2_thread.joinable()) {
        reactor_2_thread.join();
    }

    // Session 1 saw 1,2; session 2 resumes at 3 -- no gap, and record 2 is not re-delivered.
    EXPECT_EQ(session_1->received_records[0].seq_no, 1);
    EXPECT_EQ(session_1->received_records[1].seq_no, 2);
    ASSERT_EQ(static_cast<int>(session_2->received_records.size()), 3);
    EXPECT_EQ(session_2->received_records[0].seq_no, 3);
    EXPECT_EQ(session_2->received_records[1].seq_no, 4);
    EXPECT_EQ(session_2->received_records[2].seq_no, 5);

    publisher_reactor->shutdown("test complete");
    if (publisher_reactor_thread.joinable()) {
        publisher_reactor_thread.join();
    }
}

// Test 5: a subscriber's data channel streams records while its
// control channel receives an out-of-band TopicLagged signal.
TEST_F(TopicPubSubTest, DualChannelStreamsDataAndDeliversControlSignal) {
    static constexpr int record_count = 3;
    write_topic_wal_records(record_count);

    // --- Publisher: send a TopicLagged on the control channel once it is up ---
    const ServiceRegistry publisher_registry;
    auto publisher_reactor = std::make_unique<Reactor>(make_reactor_config(), publisher_registry, logger_->logger);
    publisher_reactor->register_inbound_listener(NetworkEndpointConfiguration{"127.0.0.1", 0}, ThreadID{2});
    auto publisher_thread = ApplicationThread::create<TopicPublisherThread>(logger_->logger, *publisher_reactor, wal_dir_, 0, 0,
                                                                            LagOnControlSubscribeFlag{LagOnControlSubscribeFlag::DoLagOnControlSubscribe});
    publisher_reactor->register_thread(publisher_thread);
    ThreadWithJoinTimeout publisher_reactor_thread([&]() { publisher_reactor->run(); });
    ASSERT_TRUE(wait_for([&]() { return publisher_reactor->is_initialized(); })) << "Publisher reactor did not initialize";
    const uint16_t listen_port = publisher_reactor->get_inbound_listener_port(0);
    ASSERT_NE(listen_port, 0U);

    // --- Subscriber: both channels point at the publisher's single port ---
    ServiceRegistry subscriber_registry;
    subscriber_registry.add("publisher_data", NetworkEndpointConfiguration{"127.0.0.1", listen_port}, NetworkEndpointConfiguration{});
    subscriber_registry.add("publisher_control", NetworkEndpointConfiguration{"127.0.0.1", listen_port}, NetworkEndpointConfiguration{});
    auto subscriber_reactor = std::make_unique<Reactor>(make_reactor_config(), subscriber_registry, logger_->logger);
    auto subscriber_thread = ApplicationThread::create<DualChannelSubscriberThread>(logger_->logger, *subscriber_reactor, "dual", record_count);
    subscriber_reactor->register_thread(subscriber_thread);
    ThreadWithJoinTimeout subscriber_reactor_thread([&]() { subscriber_reactor->run(); });

    EXPECT_TRUE(wait_for([&]() { return subscriber_thread->all_records_received.load(std::memory_order_acquire); })) << "data records not received";
    EXPECT_TRUE(wait_for([&]() { return subscriber_thread->lagged_received.load(std::memory_order_acquire); }))
        << "TopicLagged not received on the control channel";

    // Data arrived on the data channel, in order.
    ASSERT_EQ(static_cast<int>(subscriber_thread->received_records.size()), record_count);
    for (int i = 0; i < record_count; ++i) {
        EXPECT_EQ(subscriber_thread->received_records[static_cast<size_t>(i)].seq_no, i + 1);
    }
    // The control signal arrived on the control channel with the right fields.
    ASSERT_EQ(subscriber_thread->received_lagged.size(), 1U);
    EXPECT_EQ(subscriber_thread->received_lagged[0].reason, "too far behind");
    EXPECT_EQ(subscriber_thread->received_lagged[0].oldest_retained_seq_no, 42);

    subscriber_reactor->shutdown("test complete");
    publisher_reactor->shutdown("test complete");
    if (subscriber_reactor_thread.joinable()) {
        subscriber_reactor_thread.join();
    }
    if (publisher_reactor_thread.joinable()) {
        publisher_reactor_thread.join();
    }
}

// Test 6: the two connections are one logical subscription --
// dropping the data channel tears down the control channel.
TEST_F(TopicPubSubTest, DroppingDataChannelTearsDownControlChannel) {
    static constexpr int record_count = 3;
    write_topic_wal_records(record_count);

    const ServiceRegistry publisher_registry;
    auto publisher_reactor = std::make_unique<Reactor>(make_reactor_config(), publisher_registry, logger_->logger);
    publisher_reactor->register_inbound_listener(NetworkEndpointConfiguration{"127.0.0.1", 0}, ThreadID{2});
    auto publisher_thread = ApplicationThread::create<TopicPublisherThread>(logger_->logger, *publisher_reactor, wal_dir_);
    publisher_reactor->register_thread(publisher_thread);
    ThreadWithJoinTimeout publisher_reactor_thread([&]() { publisher_reactor->run(); });
    ASSERT_TRUE(wait_for([&]() { return publisher_reactor->is_initialized(); })) << "Publisher reactor did not initialize";
    const uint16_t listen_port = publisher_reactor->get_inbound_listener_port(0);
    ASSERT_NE(listen_port, 0U);

    ServiceRegistry subscriber_registry;
    subscriber_registry.add("publisher_data", NetworkEndpointConfiguration{"127.0.0.1", listen_port}, NetworkEndpointConfiguration{});
    subscriber_registry.add("publisher_control", NetworkEndpointConfiguration{"127.0.0.1", listen_port}, NetworkEndpointConfiguration{});
    auto subscriber_reactor = std::make_unique<Reactor>(make_reactor_config(), subscriber_registry, logger_->logger);
    // Disconnect the data channel once all records are in.
    auto subscriber_thread = ApplicationThread::create<DualChannelSubscriberThread>(
        logger_->logger, *subscriber_reactor, "dual", record_count, DisconnectDataWhenDoneFlag{DisconnectDataWhenDoneFlag::DoDisconnectDataWhenDone});
    subscriber_reactor->register_thread(subscriber_thread);
    ThreadWithJoinTimeout subscriber_reactor_thread([&]() { subscriber_reactor->run(); });

    // The publisher tears down the pair, so the subscriber's control connection is closed.
    EXPECT_TRUE(wait_for([&]() { return subscriber_thread->control_channel_lost.load(std::memory_order_acquire); }))
        << "control channel was not torn down when the data channel dropped";

    subscriber_reactor->shutdown("test complete");
    publisher_reactor->shutdown("test complete");
    if (subscriber_reactor_thread.joinable()) {
        subscriber_reactor_thread.join();
    }
    if (publisher_reactor_thread.joinable()) {
        publisher_reactor_thread.join();
    }
}

// Test 7: gap-on-resubscribe -- a request for a cursor older than
// the retention window is clamped forward, and accepted_from_seq_no
// tells the subscriber where the stream now starts.
TEST_F(TopicPubSubTest, GapOnResubscribeClampsTooOldCursor) {
    static constexpr int64_t max_lag = 3;

    // --- Publisher appends 10 records at startup; retention window keeps the last 3 ---
    const ServiceRegistry publisher_registry;
    auto publisher_reactor = std::make_unique<Reactor>(make_reactor_config(), publisher_registry, logger_->logger);
    publisher_reactor->register_inbound_listener(NetworkEndpointConfiguration{"127.0.0.1", 0}, ThreadID{2});
    auto publisher_thread = ApplicationThread::create<TopicPublisherThread>(
        logger_->logger, *publisher_reactor, wal_dir_, 0, 0, LagOnControlSubscribeFlag{LagOnControlSubscribeFlag::DoNotLagOnControlSubscribe}, max_lag,
        /*startup_records=*/10);
    publisher_reactor->register_thread(publisher_thread);
    ThreadWithJoinTimeout publisher_reactor_thread([&]() { publisher_reactor->run(); });
    ASSERT_TRUE(wait_for([&]() { return publisher_reactor->is_initialized(); })) << "Publisher reactor did not initialize";
    const uint16_t listen_port = publisher_reactor->get_inbound_listener_port(0);
    ASSERT_NE(listen_port, 0U);

    // --- Subscriber asks for cursor 0 (everything) but the oldest retained is 7 ---
    ServiceRegistry subscriber_registry;
    subscriber_registry.add("publisher_data", NetworkEndpointConfiguration{"127.0.0.1", listen_port}, NetworkEndpointConfiguration{});
    subscriber_registry.add("publisher_control", NetworkEndpointConfiguration{"127.0.0.1", listen_port}, NetworkEndpointConfiguration{});
    auto subscriber_reactor = std::make_unique<Reactor>(make_reactor_config(), subscriber_registry, logger_->logger);
    auto subscriber_thread = ApplicationThread::create<DualChannelSubscriberThread>(logger_->logger, *subscriber_reactor, "gapper", /*expected=*/3);
    subscriber_reactor->register_thread(subscriber_thread);
    ThreadWithJoinTimeout subscriber_reactor_thread([&]() { subscriber_reactor->run(); });

    EXPECT_TRUE(wait_for([&]() { return subscriber_thread->all_records_received.load(std::memory_order_acquire); })) << "records not received";

    // The subscriber was told it has a gap: accepted = 7 (not the requested 0), and it
    // received records 8, 9, 10 -- the window, not the full history.
    EXPECT_EQ(subscriber_thread->data_accepted_from_seq_no(), 7);
    // The acknowledgement also said the newest record the publisher held when it accepted the subscription, before
    // any page was sent.
    EXPECT_EQ(subscriber_thread->ack_newest_seq_no.load(std::memory_order_acquire), 10);
    ASSERT_EQ(static_cast<int>(subscriber_thread->received_records.size()), 3);
    EXPECT_EQ(subscriber_thread->received_records[0].seq_no, 8);
    EXPECT_EQ(subscriber_thread->received_records[1].seq_no, 9);
    EXPECT_EQ(subscriber_thread->received_records[2].seq_no, 10);

    subscriber_reactor->shutdown("test complete");
    publisher_reactor->shutdown("test complete");
    if (subscriber_reactor_thread.joinable()) {
        subscriber_reactor_thread.join();
    }
    if (publisher_reactor_thread.joinable()) {
        publisher_reactor_thread.join();
    }
}

// Test 7b: a publisher that starts with records already in its WAL, told only of the newest through
// note_recovered_head(), says so in its acknowledgement of a subscription, as the matching engine publisher does after a
// restart. The drop copy gateway marks the copies of every record up to that number PossResend
// (docs/venue/drop_copy.md, section 4.3), so a publisher that said 0 here would let reports go out unmarked.
TEST_F(TopicPubSubTest, AcknowledgementGivesTheNewestRecoveredRecord) {
    const ServiceRegistry publisher_registry;
    auto publisher_reactor = std::make_unique<Reactor>(make_reactor_config(), publisher_registry, logger_->logger);
    publisher_reactor->register_inbound_listener(NetworkEndpointConfiguration{"127.0.0.1", 0}, ThreadID{2});
    auto publisher_thread = ApplicationThread::create<TopicPublisherThread>(logger_->logger, *publisher_reactor, wal_dir_, 0, 0,
                                                                            LagOnControlSubscribeFlag{LagOnControlSubscribeFlag::DoNotLagOnControlSubscribe}, 0,
                                                                            /*startup_records=*/4);
    publisher_thread->treat_startup_records_as_recovered();
    publisher_reactor->register_thread(publisher_thread);
    ThreadWithJoinTimeout publisher_reactor_thread([&]() { publisher_reactor->run(); });
    ASSERT_TRUE(wait_for([&]() { return publisher_reactor->is_initialized(); })) << "Publisher reactor did not initialize";
    const uint16_t listen_port = publisher_reactor->get_inbound_listener_port(0);
    ASSERT_NE(listen_port, 0U);

    ServiceRegistry subscriber_registry;
    subscriber_registry.add("publisher_data", NetworkEndpointConfiguration{"127.0.0.1", listen_port}, NetworkEndpointConfiguration{});
    subscriber_registry.add("publisher_control", NetworkEndpointConfiguration{"127.0.0.1", listen_port}, NetworkEndpointConfiguration{});
    auto subscriber_reactor = std::make_unique<Reactor>(make_reactor_config(), subscriber_registry, logger_->logger);
    auto subscriber_thread = ApplicationThread::create<DualChannelSubscriberThread>(logger_->logger, *subscriber_reactor, "recovered", /*expected=*/4);
    subscriber_reactor->register_thread(subscriber_thread);
    ThreadWithJoinTimeout subscriber_reactor_thread([&]() { subscriber_reactor->run(); });

    EXPECT_TRUE(wait_for([&]() { return subscriber_thread->all_records_received.load(std::memory_order_acquire); })) << "records not received";
    EXPECT_EQ(subscriber_thread->ack_newest_seq_no.load(std::memory_order_acquire), 4);

    subscriber_reactor->shutdown("test complete");
    publisher_reactor->shutdown("test complete");
    if (subscriber_reactor_thread.joinable()) {
        subscriber_reactor_thread.join();
    }
    if (publisher_reactor_thread.joinable()) {
        publisher_reactor_thread.join();
    }
}

// Test 8: a subscriber whose ack cursor falls out of the retention
// window is dropped with a best-effort TopicLagged, and its pair
// (data + control) is torn down.
TEST_F(TopicPubSubTest, SlowSubscriberIsLaggedOutAndDropped) {
    static constexpr int64_t max_lag = 3;

    // --- Publisher: once both channels are up, append 6 records without the subscriber
    //     ever acking -- so it falls out of the 3-record window and is dropped. ---
    const ServiceRegistry publisher_registry;
    auto publisher_reactor = std::make_unique<Reactor>(make_reactor_config(), publisher_registry, logger_->logger);
    publisher_reactor->register_inbound_listener(NetworkEndpointConfiguration{"127.0.0.1", 0}, ThreadID{2});
    auto publisher_thread = ApplicationThread::create<TopicPublisherThread>(
        logger_->logger, *publisher_reactor, wal_dir_, 0, 0, LagOnControlSubscribeFlag{LagOnControlSubscribeFlag::DoNotLagOnControlSubscribe}, max_lag,
        /*startup_records=*/0, /*records_after_both_channels=*/6);
    publisher_reactor->register_thread(publisher_thread);
    ThreadWithJoinTimeout publisher_reactor_thread([&]() { publisher_reactor->run(); });
    ASSERT_TRUE(wait_for([&]() { return publisher_reactor->is_initialized(); })) << "Publisher reactor did not initialize";
    const uint16_t listen_port = publisher_reactor->get_inbound_listener_port(0);
    ASSERT_NE(listen_port, 0U);

    ServiceRegistry subscriber_registry;
    subscriber_registry.add("publisher_data", NetworkEndpointConfiguration{"127.0.0.1", listen_port}, NetworkEndpointConfiguration{});
    subscriber_registry.add("publisher_control", NetworkEndpointConfiguration{"127.0.0.1", listen_port}, NetworkEndpointConfiguration{});
    auto subscriber_reactor = std::make_unique<Reactor>(make_reactor_config(), subscriber_registry, logger_->logger);
    // expected count is high (never reached); suppress_ack = true -> a stalled consumer.
    auto subscriber_thread = ApplicationThread::create<DualChannelSubscriberThread>(
        logger_->logger, *subscriber_reactor, "slowpoke", /*expected=*/1000,
        DisconnectDataWhenDoneFlag{DisconnectDataWhenDoneFlag::DoNotDisconnectDataWhenDone}, SuppressAckFlag{SuppressAckFlag::DoSuppressAck});
    subscriber_reactor->register_thread(subscriber_thread);
    ThreadWithJoinTimeout subscriber_reactor_thread([&]() { subscriber_reactor->run(); });

    // The lagging subscriber receives a TopicLagged on its control channel and is dropped.
    EXPECT_TRUE(wait_for([&]() { return subscriber_thread->lagged_received.load(std::memory_order_acquire); })) << "TopicLagged not received";
    EXPECT_TRUE(wait_for([&]() {
        return subscriber_thread->control_channel_lost.load(std::memory_order_acquire) && subscriber_thread->data_channel_lost.load(std::memory_order_acquire);
    })) << "the lagging subscriber's connections were not torn down";

    ASSERT_FALSE(subscriber_thread->received_lagged.empty());
    EXPECT_EQ(subscriber_thread->received_lagged[0].reason, "subscriber too far behind the retention window");
    EXPECT_EQ(subscriber_thread->received_lagged[0].oldest_retained_seq_no, 1); // head 4 - window 3

    subscriber_reactor->shutdown("test complete");
    publisher_reactor->shutdown("test complete");
    if (subscriber_reactor_thread.joinable()) {
        subscriber_reactor_thread.join();
    }
    if (publisher_reactor_thread.joinable()) {
        publisher_reactor_thread.join();
    }
}

// Test 9 (F2): a subscriber's periodic TopicAck is a truncation
// cursor -- once it has consumed past a segment, the publisher
// reclaims that segment from disk.
TEST_F(TopicPubSubTest, SubscriberAcksReclaimConsumedWalSegments) {
    static constexpr int record_count = 12;
    static constexpr size_t small_segment = 128; // ~3 records/segment -> several segments

    // --- Publisher appends 12 records to its own (small-segment) WAL at startup ---
    const ServiceRegistry publisher_registry;
    auto publisher_reactor = std::make_unique<Reactor>(make_reactor_config(), publisher_registry, logger_->logger);
    publisher_reactor->register_inbound_listener(NetworkEndpointConfiguration{"127.0.0.1", 0}, ThreadID{2});
    auto publisher_thread = ApplicationThread::create<TopicPublisherThread>(logger_->logger, *publisher_reactor, wal_dir_, 0, 0,
                                                                            LagOnControlSubscribeFlag{LagOnControlSubscribeFlag::DoNotLagOnControlSubscribe}, 0,
                                                                            /*startup_records=*/record_count, /*records_after_both_channels=*/0,
                                                                            /*segment_size=*/small_segment);
    publisher_reactor->register_thread(publisher_thread);
    ThreadWithJoinTimeout publisher_reactor_thread([&]() { publisher_reactor->run(); });
    ASSERT_TRUE(wait_for([&]() { return publisher_reactor->is_initialized(); })) << "Publisher reactor did not initialize";
    const uint16_t listen_port = publisher_reactor->get_inbound_listener_port(0);
    ASSERT_NE(listen_port, 0U);
    // The oldest segment exists before the subscriber consumes.
    ASSERT_TRUE(std::filesystem::exists(wal_dir_ + "/wal_000000.log"));

    ServiceRegistry subscriber_registry;
    subscriber_registry.add("publisher", NetworkEndpointConfiguration{"127.0.0.1", listen_port}, NetworkEndpointConfiguration{});
    auto subscriber_reactor = std::make_unique<Reactor>(make_reactor_config(), subscriber_registry, logger_->logger);
    // disconnect_when_done = false: keep the connection open so the final TopicAck reaches
    // the publisher and drives truncation (with batching, all records + completion can land
    // in one reactor turn, so a self-disconnect would race ahead of the ack).
    auto subscriber_thread = ApplicationThread::create<ChannelSubscriberThread>(logger_->logger, *subscriber_reactor, record_count, "test_subscriber", 0,
                                                                                DisconnectWhenDoneFlag{DisconnectWhenDoneFlag::DoNotDisconnectWhenDone});
    subscriber_reactor->register_thread(subscriber_thread);
    ThreadWithJoinTimeout subscriber_reactor_thread([&]() { subscriber_reactor->run(); });

    // The subscriber receives everything...
    EXPECT_TRUE(wait_for([&]() { return subscriber_thread->all_records_received.load(std::memory_order_acquire); })) << "records not received";
    // ...and its ack lets the publisher reclaim the oldest (consumed) segment from disk.
    EXPECT_TRUE(wait_for([&]() { return !std::filesystem::exists(wal_dir_ + "/wal_000000.log"); })) << "consumed WAL segment was not reclaimed";

    // The small backlog (default page cap 256 > record_count) arrives as ONE batched page;
    // its single mid/end-of-stream ack is what drives the truncation checked above. The
    // multi-page counterpart is MultiplePagesDeliverInOrderAndTruncateProgressively.
    EXPECT_EQ(subscriber_thread->pages_received.load(), 1) << "small backlog should arrive as one batched page";
    ASSERT_EQ(static_cast<int>(subscriber_thread->received_records.size()), record_count);
    for (int i = 0; i < record_count; ++i) {
        EXPECT_EQ(subscriber_thread->received_records[static_cast<size_t>(i)].seq_no, i + 1) << "wrong record at " << i;
    }

    subscriber_reactor->shutdown("test complete");
    publisher_reactor->shutdown("test complete");
    if (subscriber_reactor_thread.joinable()) {
        subscriber_reactor_thread.join();
    }
    if (publisher_reactor_thread.joinable()) {
        publisher_reactor_thread.join();
    }
}

// Test 10 (batching): when many records are already in the WAL, the
// publisher packs them into a SINGLE TopicPage (one page per writable),
// so the subscriber sees exactly one page carrying every record.
TEST_F(TopicPubSubTest, AllAvailableRecordsArriveInOneBatchedPage) {
    static constexpr int record_count = 20;
    write_topic_wal_records(record_count);

    const ServiceRegistry publisher_registry;
    auto publisher_reactor = std::make_unique<Reactor>(make_reactor_config(), publisher_registry, logger_->logger);
    publisher_reactor->register_inbound_listener(NetworkEndpointConfiguration{"127.0.0.1", 0}, ThreadID{2});
    auto publisher_thread = ApplicationThread::create<TopicPublisherThread>(logger_->logger, *publisher_reactor, wal_dir_);
    publisher_reactor->register_thread(publisher_thread);
    ThreadWithJoinTimeout publisher_reactor_thread([&]() { publisher_reactor->run(); });
    ASSERT_TRUE(wait_for([&]() { return publisher_reactor->is_initialized(); })) << "Publisher reactor did not initialize";
    const uint16_t listen_port = publisher_reactor->get_inbound_listener_port(0);
    ASSERT_NE(listen_port, 0U);

    ServiceRegistry subscriber_registry;
    subscriber_registry.add("publisher", NetworkEndpointConfiguration{"127.0.0.1", listen_port}, NetworkEndpointConfiguration{});
    auto subscriber_reactor = std::make_unique<Reactor>(make_reactor_config(), subscriber_registry, logger_->logger);
    auto subscriber_thread = ApplicationThread::create<ChannelSubscriberThread>(logger_->logger, *subscriber_reactor, record_count);
    subscriber_reactor->register_thread(subscriber_thread);
    ThreadWithJoinTimeout subscriber_reactor_thread([&]() { subscriber_reactor->run(); });

    EXPECT_TRUE(wait_for([&]() { return subscriber_thread->all_records_received.load(std::memory_order_acquire); })) << "records not received";

    // Default page cap (256) exceeds record_count, so all 20 records arrive in ONE page.
    EXPECT_EQ(subscriber_thread->pages_received.load(), 1) << "records were not batched into a single page";
    // The records were in the WAL before the publisher started, so it has appended none and knows its newest record only
    // from the page it read: the page says the last of them.
    EXPECT_EQ(subscriber_thread->publisher_newest_seq_no.load(), record_count) << "the page did not say the publisher's newest record";
    ASSERT_EQ(static_cast<int>(subscriber_thread->received_records.size()), record_count);
    for (int i = 0; i < record_count; ++i) {
        EXPECT_EQ(subscriber_thread->received_records[static_cast<size_t>(i)].seq_no, i + 1) << "wrong/out-of-order record at " << i;
    }

    subscriber_reactor->shutdown("test complete");
    publisher_reactor->shutdown("test complete");
    if (subscriber_reactor_thread.joinable()) {
        subscriber_reactor_thread.join();
    }
    if (publisher_reactor_thread.joinable()) {
        publisher_reactor_thread.join();
    }
}

// Test 11 (batching + F2): with a small per-page cap the records span
// MANY pages. The subscriber acks part-way through the stream (every
// ack_interval records -- well before the last page, so the ack does
// not race any self-disconnect), which reclaims already-consumed WAL
// segments while later pages are still arriving. Exercises both cursor
// resume across page boundaries and progressive mid-stream truncation.
TEST_F(TopicPubSubTest, MultiplePagesDeliverInOrderAndTruncateProgressively) {
    static constexpr int record_count = 12;
    static constexpr size_t small_segment = 128;      // ~3 records/segment -> several segments
    static constexpr size_t max_records_per_page = 3; // force the 12 records across several pages

    const ServiceRegistry publisher_registry;
    auto publisher_reactor = std::make_unique<Reactor>(make_reactor_config(), publisher_registry, logger_->logger);
    publisher_reactor->register_inbound_listener(NetworkEndpointConfiguration{"127.0.0.1", 0}, ThreadID{2});
    auto publisher_thread = ApplicationThread::create<TopicPublisherThread>(logger_->logger, *publisher_reactor, wal_dir_, 0, 0,
                                                                            LagOnControlSubscribeFlag{LagOnControlSubscribeFlag::DoNotLagOnControlSubscribe}, 0,
                                                                            /*startup_records=*/record_count, /*records_after_both_channels=*/0,
                                                                            /*segment_size=*/small_segment, /*max_records_per_page=*/max_records_per_page);
    publisher_reactor->register_thread(publisher_thread);
    ThreadWithJoinTimeout publisher_reactor_thread([&]() { publisher_reactor->run(); });
    ASSERT_TRUE(wait_for([&]() { return publisher_reactor->is_initialized(); })) << "Publisher reactor did not initialize";
    const uint16_t listen_port = publisher_reactor->get_inbound_listener_port(0);
    ASSERT_NE(listen_port, 0U);
    ASSERT_TRUE(std::filesystem::exists(wal_dir_ + "/wal_000000.log"));

    ServiceRegistry subscriber_registry;
    subscriber_registry.add("publisher", NetworkEndpointConfiguration{"127.0.0.1", listen_port}, NetworkEndpointConfiguration{});
    auto subscriber_reactor = std::make_unique<Reactor>(make_reactor_config(), subscriber_registry, logger_->logger);
    auto subscriber_thread = ApplicationThread::create<ChannelSubscriberThread>(logger_->logger, *subscriber_reactor, record_count);
    subscriber_reactor->register_thread(subscriber_thread);
    ThreadWithJoinTimeout subscriber_reactor_thread([&]() { subscriber_reactor->run(); });

    EXPECT_TRUE(wait_for([&]() { return subscriber_thread->all_records_received.load(std::memory_order_acquire); })) << "records not received";
    // A mid-stream ack reclaims the oldest consumed segment even though delivery continues.
    EXPECT_TRUE(wait_for([&]() { return !std::filesystem::exists(wal_dir_ + "/wal_000000.log"); })) << "consumed WAL segment was not reclaimed";

    // The records genuinely spanned multiple pages (ceil(record_count / max_records_per_page)).
    EXPECT_GT(subscriber_thread->pages_received.load(), 1) << "records did not span multiple pages";
    ASSERT_EQ(static_cast<int>(subscriber_thread->received_records.size()), record_count);
    for (int i = 0; i < record_count; ++i) {
        EXPECT_EQ(subscriber_thread->received_records[static_cast<size_t>(i)].seq_no, i + 1) << "wrong/out-of-order record at " << i;
    }

    subscriber_reactor->shutdown("test complete");
    publisher_reactor->shutdown("test complete");
    if (subscriber_reactor_thread.joinable()) {
        subscriber_reactor_thread.join();
    }
    if (publisher_reactor_thread.joinable()) {
        publisher_reactor_thread.join();
    }
}

// Test 12: a subscriber built on the framework TopicSubscriberThread base receives
// replayed records through on_pubsub_message() -- the intended delivery path, with the
// application overriding on_pubsub_message only and handling no PDUs or connections.
TEST_F(TopicPubSubTest, FrameworkSubscriberThreadDeliversRecordsViaOnPubsubMessage) {
    static constexpr int record_count = 3;
    write_topic_wal_records(record_count);

    const ServiceRegistry publisher_registry;
    auto publisher_reactor = std::make_unique<Reactor>(make_reactor_config(), publisher_registry, logger_->logger);
    publisher_reactor->register_inbound_listener(NetworkEndpointConfiguration{"127.0.0.1", 0}, ThreadID{2});
    auto publisher_thread = ApplicationThread::create<TopicPublisherThread>(logger_->logger, *publisher_reactor, wal_dir_);
    publisher_reactor->register_thread(publisher_thread);
    ThreadWithJoinTimeout publisher_reactor_thread([&]() { publisher_reactor->run(); });
    ASSERT_TRUE(wait_for([&]() { return publisher_reactor->is_initialized(); })) << "Publisher reactor did not initialize";
    const uint16_t listen_port = publisher_reactor->get_inbound_listener_port(0);
    ASSERT_NE(listen_port, 0U);

    ServiceRegistry subscriber_registry;
    subscriber_registry.add("publisher", NetworkEndpointConfiguration{"127.0.0.1", listen_port}, NetworkEndpointConfiguration{});
    auto subscriber_reactor = std::make_unique<Reactor>(make_reactor_config(), subscriber_registry, logger_->logger);
    auto subscriber_thread = ApplicationThread::create<CapturingSubscriberThread>(logger_->logger, *subscriber_reactor, record_count);
    subscriber_reactor->register_thread(subscriber_thread);
    ThreadWithJoinTimeout subscriber_reactor_thread([&]() { subscriber_reactor->run(); });

    EXPECT_TRUE(wait_for([&]() { return subscriber_thread->all_records_received.load(std::memory_order_acquire); }))
        << "records were not delivered via on_pubsub_message";

    ASSERT_EQ(static_cast<int>(subscriber_thread->received_records.size()), record_count);
    for (int i = 0; i < record_count; ++i) {
        const auto& rec = subscriber_thread->received_records[static_cast<size_t>(i)];
        EXPECT_EQ(rec.seq_no, i + 1) << "wrong seq_no at " << i;
        EXPECT_EQ(rec.pdu_id, pubsub_itc_fw_app::NewOrderSingle::message_pdu_id) << "wrong pdu_id at " << i;
        ASSERT_EQ(rec.payload.size(), sizeof(uint32_t));
        uint32_t value{};
        std::memcpy(&value, rec.payload.data(), sizeof(value));
        EXPECT_EQ(value, static_cast<uint32_t>((i + 1) * 100)) << "wrong payload at " << i;
    }

    subscriber_reactor->shutdown("test complete");
    publisher_reactor->shutdown("test complete");
    if (subscriber_reactor_thread.joinable()) {
        subscriber_reactor_thread.join();
    }
    if (publisher_reactor_thread.joinable()) {
        publisher_reactor_thread.join();
    }
}

// A publisher given a RecordReader sends, with each record, who it concerns: the comp id of the member's session, its
// gateway protocol and whether the record may repeat one already sent; a subscriber overriding on_topic_record receives
// them. Here the reader makes them up from each record's four-byte payload, so that each record differs: the matching
// engine publisher's reader, which reads them from the sequencer's envelope, is tested in PublishedRecordFromEnvelopeTest.
// A record for which the reader gives no comp id arrives with none.
TEST_F(TopicPubSubTest, ASubscriberReceivesWhoEachRecordConcernsFromThePublishersRecordReader) {
    static constexpr int record_count = 3;
    write_topic_wal_records(record_count);

    // Record 1 concerns FIRM-100 through gateway protocol 1; record 2 concerns FIRM-200 through gateway protocol 2, and
    // may repeat one already sent; record 3 concerns no member's session.
    std::vector<std::string> comp_ids(record_count + 1);
    const TopicPublisher::RecordReader read_record = [&comp_ids](const WalEntryContents& entry, PublishedRecordContents& contents) {
        uint32_t value{};
        std::memcpy(&value, entry.bytes, sizeof(value));
        const size_t record = value / 100;
        contents = PublishedRecordContents{};
        contents.payload = entry.bytes;
        contents.payload_size = entry.size;
        if (record < 3) {
            comp_ids[record] = "FIRM-" + std::to_string(value);
            contents.sender_comp_id = comp_ids[record];
            contents.has_origin_gateway_id = true;
            contents.origin_gateway_id = static_cast<int16_t>(record);
        }
        contents.poss_resend = (record == 2);
        return true;
    };

    const ServiceRegistry publisher_registry;
    auto publisher_reactor = std::make_unique<Reactor>(make_reactor_config(), publisher_registry, logger_->logger);
    publisher_reactor->register_inbound_listener(NetworkEndpointConfiguration{"127.0.0.1", 0}, ThreadID{2});
    auto publisher_thread = ApplicationThread::create<TopicPublisherThread>(logger_->logger, *publisher_reactor, wal_dir_, 0, 0,
                                                                            LagOnControlSubscribeFlag{LagOnControlSubscribeFlag::DoNotLagOnControlSubscribe}, 0,
                                                                            0, 0, wal_segment_size, TopicPublisher::default_max_records_per_page, read_record);
    publisher_reactor->register_thread(publisher_thread);
    ThreadWithJoinTimeout publisher_reactor_thread([&]() { publisher_reactor->run(); });
    ASSERT_TRUE(wait_for([&]() { return publisher_reactor->is_initialized(); })) << "Publisher reactor did not initialize";
    const uint16_t listen_port = publisher_reactor->get_inbound_listener_port(0);
    ASSERT_NE(listen_port, 0U);

    ServiceRegistry subscriber_registry;
    subscriber_registry.add("publisher", NetworkEndpointConfiguration{"127.0.0.1", listen_port}, NetworkEndpointConfiguration{});
    auto subscriber_reactor = std::make_unique<Reactor>(make_reactor_config(), subscriber_registry, logger_->logger);
    auto subscriber_thread = ApplicationThread::create<IdentityCapturingSubscriberThread>(logger_->logger, *subscriber_reactor, record_count);
    subscriber_reactor->register_thread(subscriber_thread);
    ThreadWithJoinTimeout subscriber_reactor_thread([&]() { subscriber_reactor->run(); });

    EXPECT_TRUE(wait_for([&]() { return subscriber_thread->all_records_received.load(std::memory_order_acquire); }))
        << "records were not delivered through on_topic_record";

    ASSERT_EQ(static_cast<int>(subscriber_thread->received_records.size()), record_count);
    const auto& first = subscriber_thread->received_records[0];
    EXPECT_EQ(first.seq_no, 1);
    EXPECT_TRUE(first.has_sender_comp_id);
    EXPECT_EQ(first.sender_comp_id, "FIRM-100");
    EXPECT_TRUE(first.has_origin_gateway_id);
    EXPECT_EQ(first.origin_gateway_id, 1);
    EXPECT_FALSE(first.poss_resend);
    const auto& second = subscriber_thread->received_records[1];
    EXPECT_EQ(second.seq_no, 2);
    EXPECT_TRUE(second.has_sender_comp_id);
    EXPECT_EQ(second.sender_comp_id, "FIRM-200");
    EXPECT_TRUE(second.has_origin_gateway_id);
    EXPECT_EQ(second.origin_gateway_id, 2);
    EXPECT_TRUE(second.poss_resend);
    const auto& third = subscriber_thread->received_records[2];
    EXPECT_EQ(third.seq_no, 3);
    EXPECT_FALSE(third.has_sender_comp_id);
    EXPECT_FALSE(third.has_origin_gateway_id);
    EXPECT_FALSE(third.poss_resend);
    for (int i = 0; i < record_count; ++i) {
        const auto& received = subscriber_thread->received_records[static_cast<size_t>(i)];
        ASSERT_EQ(received.payload.size(), sizeof(uint32_t));
        uint32_t value{};
        std::memcpy(&value, received.payload.data(), sizeof(value));
        EXPECT_EQ(value, static_cast<uint32_t>((i + 1) * 100)) << "wrong payload at " << i;
    }

    subscriber_reactor->shutdown("test complete");
    publisher_reactor->shutdown("test complete");
    if (subscriber_reactor_thread.joinable()) {
        subscriber_reactor_thread.join();
    }
    if (publisher_reactor_thread.joinable()) {
        publisher_reactor_thread.join();
    }
}

// A publisher given no RecordReader sends each record naming no member's session.
TEST_F(TopicPubSubTest, ARecordFromAPublisherWithNoRecordReaderConcernsNoMembersSession) {
    static constexpr int record_count = 2;
    write_topic_wal_records(record_count);

    const ServiceRegistry publisher_registry;
    auto publisher_reactor = std::make_unique<Reactor>(make_reactor_config(), publisher_registry, logger_->logger);
    publisher_reactor->register_inbound_listener(NetworkEndpointConfiguration{"127.0.0.1", 0}, ThreadID{2});
    auto publisher_thread = ApplicationThread::create<TopicPublisherThread>(logger_->logger, *publisher_reactor, wal_dir_);
    publisher_reactor->register_thread(publisher_thread);
    ThreadWithJoinTimeout publisher_reactor_thread([&]() { publisher_reactor->run(); });
    ASSERT_TRUE(wait_for([&]() { return publisher_reactor->is_initialized(); })) << "Publisher reactor did not initialize";
    const uint16_t listen_port = publisher_reactor->get_inbound_listener_port(0);
    ASSERT_NE(listen_port, 0U);

    ServiceRegistry subscriber_registry;
    subscriber_registry.add("publisher", NetworkEndpointConfiguration{"127.0.0.1", listen_port}, NetworkEndpointConfiguration{});
    auto subscriber_reactor = std::make_unique<Reactor>(make_reactor_config(), subscriber_registry, logger_->logger);
    auto subscriber_thread = ApplicationThread::create<IdentityCapturingSubscriberThread>(logger_->logger, *subscriber_reactor, record_count);
    subscriber_reactor->register_thread(subscriber_thread);
    ThreadWithJoinTimeout subscriber_reactor_thread([&]() { subscriber_reactor->run(); });

    EXPECT_TRUE(wait_for([&]() { return subscriber_thread->all_records_received.load(std::memory_order_acquire); }))
        << "records were not delivered through on_topic_record";

    ASSERT_EQ(static_cast<int>(subscriber_thread->received_records.size()), record_count);
    for (const auto& received : subscriber_thread->received_records) {
        EXPECT_FALSE(received.has_sender_comp_id) << "record " << received.seq_no;
        EXPECT_TRUE(received.sender_comp_id.empty()) << "record " << received.seq_no;
        EXPECT_FALSE(received.has_origin_gateway_id) << "record " << received.seq_no;
        EXPECT_FALSE(received.poss_resend) << "record " << received.seq_no;
    }

    subscriber_reactor->shutdown("test complete");
    publisher_reactor->shutdown("test complete");
    if (subscriber_reactor_thread.joinable()) {
        subscriber_reactor_thread.join();
    }
    if (publisher_reactor_thread.joinable()) {
        publisher_reactor_thread.join();
    }
}

// A TopicSubscriberThread whose publisher does not lead is told so, waits on the same connection, and is served when the
// publisher becomes the leader. With an acknowledgement after every record, the publisher hears from it.
TEST_F(TopicPubSubTest, ASubscriberThreadIsToldItsPublisherDoesNotLeadAndIsServedWhenItDoes) {
    write_topic_wal_records(3);
    RunningPublisher publisher = start_publisher(wal_dir_, true, std::chrono::milliseconds(500));

    ServiceRegistry subscriber_registry;
    subscriber_registry.add("publisher", NetworkEndpointConfiguration{"127.0.0.1", publisher.port()}, NetworkEndpointConfiguration{});
    auto subscriber_reactor = std::make_unique<Reactor>(make_reactor_config(), subscriber_registry, logger_->logger);
    const int ack_every_record = 1;
    auto subscriber_thread = ApplicationThread::create<CapturingSubscriberThread>(logger_->logger, *subscriber_reactor, 3, "capturing", 0,
                                                                                  std::vector<std::string>{"publisher"}, ack_every_record);
    subscriber_reactor->register_thread(subscriber_thread);
    ThreadWithJoinTimeout subscriber_reactor_thread([&]() { subscriber_reactor->run(); });

    EXPECT_TRUE(wait_for([&]() { return logger_->contains_message("'publisher' does not lead, for topic 'orders'"); }))
        << "the subscriber thread did not take the publisher's TopicNotLeader";
    EXPECT_TRUE(wait_for([&]() { return subscriber_thread->all_records_received.load(std::memory_order_acquire); }))
        << "the subscriber thread was not served when its publisher became the leader";
    EXPECT_TRUE(wait_for([&]() { return publisher.thread->acks_received.load(std::memory_order_acquire) > 0; }))
        << "the subscriber thread acknowledged nothing";

    subscriber_reactor->shutdown("test complete");
    if (subscriber_reactor_thread.joinable()) {
        subscriber_reactor_thread.join();
    }
    publisher.stop();
}

// A TopicSubscriberThread connected to two publishers: losing the one that does not lead is routine, and losing the one
// that was sending it records is said at Info. Neither costs it its place in the topic.
TEST_F(TopicPubSubTest, ASubscriberThreadLosingEachPublisherKeepsItsPlaceAndSaysWhenItLosesTheOneServingIt) {
    write_topic_wal_records(3);
    RunningPublisher leader = start_publisher(wal_dir_);
    const std::string follower_directory = pubsub_itc_fw::tests_common::make_scratch_directory("topic_pubsub_test_follower");
    write_records_into(follower_directory, 3);
    RunningPublisher follower = start_publisher(follower_directory, true);

    ServiceRegistry subscriber_registry;
    subscriber_registry.add("publisher", NetworkEndpointConfiguration{"127.0.0.1", leader.port()}, NetworkEndpointConfiguration{});
    subscriber_registry.add("publisher_follower", NetworkEndpointConfiguration{"127.0.0.1", follower.port()}, NetworkEndpointConfiguration{});
    auto subscriber_reactor = std::make_unique<Reactor>(make_reactor_config(), subscriber_registry, logger_->logger);
    auto subscriber_thread = ApplicationThread::create<CapturingSubscriberThread>(logger_->logger, *subscriber_reactor, 3, "capturing", 0,
                                                                                  std::vector<std::string>{"publisher", "publisher_follower"});
    subscriber_reactor->register_thread(subscriber_thread);
    ThreadWithJoinTimeout subscriber_reactor_thread([&]() { subscriber_reactor->run(); });

    ASSERT_TRUE(wait_for([&]() { return subscriber_thread->all_records_received.load(std::memory_order_acquire); }));
    ASSERT_TRUE(wait_for([&]() { return logger_->contains_message("'publisher_follower' does not lead, for topic 'orders'"); }));

    follower.stop();
    EXPECT_TRUE(wait_for([&]() { return logger_->contains_message("connection to 'publisher_follower' for topic 'orders' closed"); }))
        << "the loss of the publisher that does not lead was not taken as routine";
    EXPECT_FALSE(logger_->contains_message("lost the connection to 'publisher_follower'"));

    leader.stop();
    EXPECT_TRUE(wait_for([&]() { return logger_->contains_message("lost the connection to 'publisher', which was sending topic 'orders'"); }))
        << "the loss of the publisher serving the subscriber was not said";

    subscriber_reactor->shutdown("test complete");
    if (subscriber_reactor_thread.joinable()) {
        subscriber_reactor_thread.join();
    }
    EXPECT_EQ(subscriber_thread->records_received.load(std::memory_order_acquire), 3);
    EXPECT_EQ(subscriber_thread->applied_through(), 3) << "losing the publishers cost the subscriber its place";
    std::filesystem::remove_all(follower_directory);
}

// A TopicSubscriberThread's derived thread can have connections of its own. What happens on them reaches the derived
// thread through the on_other_ functions, even when it is the same topic's messages, and is never delivered as the topic.
TEST_F(TopicPubSubTest, ASubscriberThreadPassesAConnectionThatIsNotToAPublisherToTheDerivedThread) {
    write_topic_wal_records(3);
    RunningPublisher publisher = start_publisher(wal_dir_);
    const std::string other_directory = pubsub_itc_fw::tests_common::make_scratch_directory("topic_pubsub_test_other");
    write_records_into(other_directory, 2);
    RunningPublisher other = start_publisher(other_directory);

    ServiceRegistry subscriber_registry;
    subscriber_registry.add("publisher", NetworkEndpointConfiguration{"127.0.0.1", publisher.port()}, NetworkEndpointConfiguration{});
    subscriber_registry.add("other", NetworkEndpointConfiguration{"127.0.0.1", other.port()}, NetworkEndpointConfiguration{});
    auto subscriber_reactor = std::make_unique<Reactor>(make_reactor_config(), subscriber_registry, logger_->logger);
    auto subscriber_thread = ApplicationThread::create<SubscriberWithAnotherConnection>(logger_->logger, *subscriber_reactor, 3);
    subscriber_reactor->register_thread(subscriber_thread);
    ThreadWithJoinTimeout subscriber_reactor_thread([&]() { subscriber_reactor->run(); });

    ASSERT_TRUE(wait_for([&]() { return subscriber_thread->all_records_received.load(std::memory_order_acquire); }));
    EXPECT_TRUE(wait_for([&]() { return subscriber_thread->other_connections_established.load(std::memory_order_acquire) == 1; }));
    // The other publisher answers the subscription the derived thread sent it: an acknowledgement, then a page.
    EXPECT_TRUE(wait_for([&]() { return subscriber_thread->other_messages.load(std::memory_order_acquire) >= 2; }))
        << "the other connection's messages did not reach the derived thread";

    other.stop();
    EXPECT_TRUE(wait_for([&]() { return subscriber_thread->other_connections_lost.load(std::memory_order_acquire) == 1; }))
        << "the loss of the other connection did not reach the derived thread";

    subscriber_reactor->shutdown("test complete");
    if (subscriber_reactor_thread.joinable()) {
        subscriber_reactor_thread.join();
    }
    publisher.stop();
    EXPECT_EQ(subscriber_thread->records_received.load(std::memory_order_acquire), 3) << "records from the other connection were delivered as the topic's";
    std::filesystem::remove_all(other_directory);
}

// The publisher is told only of what the subscriber has said it has finished with, however much it has been sent.
TEST_F(TopicPubSubTest, ThePublisherIsToldOnlyWhatTheSubscriberHasFinishedWith) {
    const int record_count = 1000;
    write_topic_wal_records(record_count);
    RunningPublisher publisher = start_publisher(wal_dir_);
    RunningRecorder recorder = make_recorder({publisher.port()});
    recorder.start();

    ASSERT_TRUE(wait_for([&]() { return recorder.thread->last_delivered.load(std::memory_order_acquire) == record_count; }));
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    EXPECT_EQ(publisher.thread->acks_received.load(std::memory_order_acquire), 0) << "records were acknowledged before they were finished with";

    recorder.thread->finish_request.store(400, std::memory_order_release);
    EXPECT_TRUE(wait_for([&]() { return publisher.thread->last_acknowledged.load(std::memory_order_acquire) == 400; }));
    recorder.thread->finish_request.store(record_count, std::memory_order_release);
    EXPECT_TRUE(wait_for([&]() { return publisher.thread->last_acknowledged.load(std::memory_order_acquire) == record_count; }));

    recorder.stop();
    publisher.stop();
}

// The subscriber stops reading for long enough that the publisher's sends are held up: the publisher sends no more pages
// while most of the topic is still to send, and keeps the connection. When reading starts again every record arrives once.
TEST_F(TopicPubSubTest, APausedSubscriberHoldsUpThePublisherAndMissesNothing) {
    const int record_count = 60'000;
    write_large_records_into(wal_dir_, record_count);
    RunningPublisher publisher = start_publisher(wal_dir_, false, std::chrono::milliseconds(0), large_records_segment_size);
    RunningRecorder recorder = make_recorder({publisher.port()});
    recorder.start();

    ASSERT_TRUE(wait_for([&]() { return recorder.thread->last_delivered.load(std::memory_order_acquire) > 0; }));
    recorder.thread->pause_wanted.store(true, std::memory_order_release);
    ASSERT_TRUE(wait_for([&]() { return recorder.thread->paused.load(std::memory_order_acquire); }));
    const int pages_when_held_up = wait_until_steady(publisher.thread->pages_sent);
    const int64_t delivered_when_held_up = wait_until_steady(recorder.thread->last_delivered);
    std::this_thread::sleep_for(std::chrono::milliseconds(1000));
    EXPECT_EQ(publisher.thread->pages_sent.load(std::memory_order_acquire), pages_when_held_up) << "the publisher's sends were not held up";
    EXPECT_EQ(recorder.thread->last_delivered.load(std::memory_order_acquire), delivered_when_held_up) << "records were delivered during the pause";
    EXPECT_LT(delivered_when_held_up, record_count / 2) << "most of the topic arrived before the pause took effect, so this shows nothing";

    recorder.thread->pause_wanted.store(false, std::memory_order_release);
    ASSERT_TRUE(wait_for([&]() { return recorder.thread->last_delivered.load(std::memory_order_acquire) == record_count; }, 30'000));
    EXPECT_EQ(recorder.thread->connections_made.load(std::memory_order_acquire), 1) << "the publisher closed the paused connection";

    recorder.stop();
    publisher.stop();
    EXPECT_EQ(recorder.thread->delivered, numbers(1, record_count));
}

// A connection made while the topic is paused is paused too, so nothing arrives on it until reading starts.
TEST_F(TopicPubSubTest, AConnectionMadeWhileTheTopicIsPausedIsPausedToo) {
    write_topic_wal_records(1000);
    RunningPublisher publisher = start_publisher(wal_dir_);
    RunningRecorder recorder = make_recorder({publisher.port()});
    recorder.thread->pause_wanted.store(true, std::memory_order_release);
    recorder.start();

    // The publisher has accepted the subscription and sent pages, so there is something for the pause to hold back.
    ASSERT_TRUE(wait_for([&]() { return publisher.thread->pages_sent.load(std::memory_order_acquire) > 0; }));
    std::this_thread::sleep_for(std::chrono::milliseconds(500));
    EXPECT_EQ(recorder.thread->last_delivered.load(std::memory_order_acquire), 0) << "records arrived on a connection made while the topic was paused";

    recorder.thread->pause_wanted.store(false, std::memory_order_release);
    EXPECT_TRUE(wait_for([&]() { return recorder.thread->last_delivered.load(std::memory_order_acquire) == 1000; }));

    recorder.stop();
    publisher.stop();
    EXPECT_EQ(recorder.thread->delivered, numbers(1, 1000));
}

// The publisher serving the subscriber stops while the topic is paused, and the other becomes the leader. When reading
// starts again the rest comes from the other publisher, with none missing and none delivered twice, and the other publisher
// learns how far the subscriber has finished.
TEST_F(TopicPubSubTest, ASubscriberThatLosesItsPublisherWhilePausedIsServedByTheOther) {
    const int record_count = 60'000;
    write_large_records_into(wal_dir_, record_count);
    RunningPublisher leader = start_publisher(wal_dir_, false, std::chrono::milliseconds(0), large_records_segment_size);
    const std::string other_directory = pubsub_itc_fw::tests_common::make_scratch_directory("topic_pubsub_test_paused_other");
    write_large_records_into(other_directory, record_count);
    // Leads only after the pause and the loss below, which take about two seconds.
    RunningPublisher other = start_publisher(other_directory, true, std::chrono::milliseconds(4000), large_records_segment_size);

    RunningRecorder recorder = make_recorder({leader.port(), other.port()});
    recorder.start();
    ASSERT_TRUE(wait_for([&]() { return recorder.thread->last_delivered.load(std::memory_order_acquire) > 0; }));
    recorder.thread->pause_wanted.store(true, std::memory_order_release);
    ASSERT_TRUE(wait_for([&]() { return recorder.thread->paused.load(std::memory_order_acquire); }));
    const int64_t delivered_when_paused = wait_until_steady(recorder.thread->last_delivered);
    EXPECT_LT(delivered_when_paused, record_count / 2);
    recorder.thread->finish_request.store(delivered_when_paused, std::memory_order_release);
    EXPECT_TRUE(wait_for([&]() { return leader.thread->last_acknowledged.load(std::memory_order_acquire) == delivered_when_paused; }))
        << "what was finished with during the pause was not acknowledged";
    leader.stop();
    ASSERT_TRUE(wait_for([&]() { return other.thread->pages_sent.load(std::memory_order_acquire) > 0; }, 10'000)) << "the other publisher never led";
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    EXPECT_EQ(recorder.thread->last_delivered.load(std::memory_order_acquire), delivered_when_paused) << "records were delivered during the pause";

    recorder.thread->pause_wanted.store(false, std::memory_order_release);
    ASSERT_TRUE(wait_for([&]() { return recorder.thread->last_delivered.load(std::memory_order_acquire) == record_count; }, 30'000));
    EXPECT_TRUE(wait_for([&]() { return other.thread->last_acknowledged.load(std::memory_order_acquire) == delivered_when_paused; }))
        << "the publisher that took over was not told how far the subscriber had finished";

    recorder.stop();
    other.stop();
    EXPECT_EQ(recorder.thread->delivered, numbers(1, record_count));
    std::filesystem::remove_all(other_directory);
}

// The subscriber asks for records again while it is handling one, with pages of the earlier subscription already waiting in
// its queue. None of those pages may be applied: the next record delivered is the one after the record it named.
TEST_F(TopicPubSubTest, AskingAgainIgnoresThePagesAlreadyWaiting) {
    const int record_count = 60'000;
    write_large_records_into(wal_dir_, record_count);
    RunningPublisher publisher = start_publisher(wal_dir_, false, std::chrono::milliseconds(0), large_records_segment_size);
    RunningRecorder recorder = make_recorder({publisher.port()});
    recorder.thread->ask_again_at(500, 100);
    recorder.start();

    EXPECT_TRUE(wait_for([&]() { return recorder.thread->last_delivered.load(std::memory_order_acquire) == record_count; }, 30'000));
    EXPECT_GE(recorder.thread->pages_waiting_when_asked_again.load(std::memory_order_acquire), 8)
        << "no pages of the earlier subscription were waiting, so this shows nothing";
    EXPECT_EQ(publisher.thread->last_requested_after.load(std::memory_order_acquire), 100);
    EXPECT_EQ(publisher.thread->subscriptions_received.load(std::memory_order_acquire), 2);

    recorder.stop();
    publisher.stop();
    std::vector<int64_t> expected = numbers(1, 500);
    const std::vector<int64_t> again = numbers(101, record_count);
    expected.insert(expected.end(), again.begin(), again.end());
    EXPECT_EQ(recorder.thread->delivered, expected);
}

// A subscriber whose topic is paused asks for records again: the new connection is paused, and the records it named come once
// reading starts.
TEST_F(TopicPubSubTest, AskingAgainWhilePausedDeliversTheRecordsOnceReadingStarts) {
    write_topic_wal_records(1000);
    RunningPublisher publisher = start_publisher(wal_dir_);
    RunningRecorder recorder = make_recorder({publisher.port()});
    recorder.start();
    ASSERT_TRUE(wait_for([&]() { return recorder.thread->last_delivered.load(std::memory_order_acquire) == 1000; }));

    recorder.thread->pause_wanted.store(true, std::memory_order_release);
    ASSERT_TRUE(wait_for([&]() { return recorder.thread->paused.load(std::memory_order_acquire); }));
    recorder.thread->ask_again_request.store(600, std::memory_order_release);
    ASSERT_TRUE(wait_for([&]() { return publisher.thread->subscriptions_received.load(std::memory_order_acquire) == 2; }));
    std::this_thread::sleep_for(std::chrono::milliseconds(500));
    EXPECT_EQ(recorder.thread->last_delivered.load(std::memory_order_acquire), 1000);

    recorder.thread->pause_wanted.store(false, std::memory_order_release);
    // A record can be finished with again after asking, and only once it has been delivered again.
    EXPECT_TRUE(wait_for([&]() { return recorder.thread->connections_made.load(std::memory_order_acquire) == 2; }));
    std::this_thread::sleep_for(std::chrono::milliseconds(500));
    recorder.thread->finish_request.store(1000, std::memory_order_release);
    EXPECT_TRUE(wait_for([&]() { return publisher.thread->last_acknowledged.load(std::memory_order_acquire) == 1000; }));

    recorder.stop();
    publisher.stop();
    std::vector<int64_t> expected = numbers(1, 1000);
    const std::vector<int64_t> again = numbers(601, 1000);
    expected.insert(expected.end(), again.begin(), again.end());
    EXPECT_EQ(recorder.thread->delivered, expected);
}

} // namespaces
